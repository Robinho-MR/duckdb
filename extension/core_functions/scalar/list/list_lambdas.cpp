#include "core_functions_v2.hpp"

#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// list_transform, list_filter and list_reduce, written against the stable C++ API. The engine binds the lambda and
// runs it: these functions only type its parameters and drive it over the elements of the lists, one vector of
// elements at a time.

namespace duckdb {
namespace core_functions_v2 {

namespace {

using cxx::BinderException;
using cxx::BoundExpression;
using cxx::BoundExpressionExecutor;
using cxx::Context;
using cxx::DataChunk;
using cxx::Factory;
using cxx::list_entry_t;
using cxx::LogicalType;
using cxx::LogicalTypeId;
using cxx::ScalarFunction;
using cxx::Value;
using cxx::Vector;
using cxx::VectorType;

constexpr idx_t LIST_ARGUMENT = 0;
constexpr idx_t LAMBDA_ARGUMENT = 1;
constexpr idx_t INITIAL_ARGUMENT = 2;

//! The type of the elements of a list or array argument; a NULL argument stands for its elements as well
LogicalType ElementType(const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::LIST:
		return type.GetListChildType();
	case LogicalTypeId::ARRAY:
		return type.GetArrayChildType();
	default:
		return type.Copy();
	}
}

LogicalType ListOf(Factory &factory, const LogicalType &element) {
	std::vector<cxx::TypeParam> params;
	params.emplace_back(Value::Create(factory, element));
	return factory.CreateType(LogicalTypeId::LIST, params);
}

std::vector<LogicalType> TypeList(LogicalType first) {
	std::vector<LogicalType> types;
	types.push_back(std::move(first));
	return types;
}

std::vector<LogicalType> TypeList(LogicalType first, LogicalType second) {
	auto types = TypeList(std::move(first));
	types.push_back(std::move(second));
	return types;
}

bool IsNullList(const LogicalType &type) {
	return type.GetTypeId() == LogicalTypeId::SQLNULL;
}

//! The list argument, read as a FLAT or CONSTANT LIST vector. The LIST(ANY) parameter casts an array to a list.
class ListArgument {
public:
	explicit ListArgument(Vector list) : vector(std::move(list)) {
		if (vector.GetVectorType() != VectorType::FLAT && vector.GetVectorType() != VectorType::CONSTANT) {
			vector.Flatten();
		}
		view = vector.GetView();
		elements.emplace(vector.GetChild(0));
	}

	bool IsValid(idx_t row) const {
		return view.IsValid(row);
	}
	const list_entry_t &Entry(idx_t row) const {
		return view.Data<list_entry_t>()[view.SelAt(row)];
	}
	const Vector &Elements() const {
		return *elements;
	}

private:
	Vector vector;
	cxx::VectorView view {};
	std::optional<Vector> elements;
};

//! Writes every row of the result as NULL
void WriteNullRows(Vector &result, idx_t count) {
	result.SetSize(count);
	for (idx_t row = 0; row < count; row++) {
		result.SetNull(row);
	}
}

//! The lambda of a call, per thread
struct LambdaState {
	LambdaState(const BoundExpression &lambda, Context &context)
	    : executor(lambda, context), parameter_count(lambda.GetParameterCount()) {
	}

	BoundExpressionExecutor executor;
	idx_t parameter_count;
};

//===--------------------------------------------------------------------===//
// list_transform and list_filter
//===--------------------------------------------------------------------===//

//! The element, and optionally its position in the list
void ElementLambda(ScalarFunction::LambdaInput &input) {
	const auto parameter_count = input.GetParameterCount();
	if (parameter_count > 2) {
		throw BinderException("This lambda function only supports up to two lambda parameters!");
	}
	input.SetParameterType(0, ElementType(input.GetArgType(LIST_ARGUMENT)));
	if (parameter_count == 2) {
		input.SetParameterType(1, input.GetContext().GetFactory().CreateType(LogicalTypeId::BIGINT));
	}
}

//! Runs the lambda over the elements of the lists, one vector of elements at a time
struct ElementLambdaState : public LambdaState {
	ElementLambdaState(const BoundExpression &lambda, Context &context)
	    : LambdaState(lambda, context),
	      scratch(context.GetFactory(),
	              TypeList(context.GetFactory().CreateType(LogicalTypeId::BIGINT), lambda.GetReturnType())),
	      capacity(scratch.GetCapacity()) {
		// the Spark dialect counts the position of an element from 0
		auto dialect = context.GetConfig().TryGetOption("dialect_compatibility_mode");
		if (dialect && !dialect->value.IsNull()) {
			auto text = dialect->value.ToText();
			for (auto &c : text) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			if (text == "spark") {
				index_offset = 0;
			}
		}
		element_rows.resize(capacity);
		capture_rows.resize(capacity);
		parameter_rows.resize(capacity * parameter_count);
	}

	//! BIGINT positions, then the results of the lambda
	DataChunk scratch;
	idx_t capacity;
	int64_t index_offset = 1;
	std::vector<idx_t> element_rows;
	std::vector<idx_t> capture_rows;
	std::vector<idx_t> parameter_rows;
	std::vector<int64_t> positions;
};

void ElementLambdaInit(ScalarFunction::InitInput &input) {
	if (!input.HasContext()) {
		throw cxx::InvalidInputException("A lambda function runs only within a query");
	}
	input.SetInitData<ElementLambdaState>(input.GetLambda(LAMBDA_ARGUMENT), input.GetContext());
}

//! Calls `on_batch(count, lambda_results)` for every vector of elements, in the order of the rows
template <class ON_BATCH>
void RunElementLambda(ScalarFunction::ExecInput &input, ElementLambdaState &state, const ListArgument &lists,
                      ON_BATCH &&on_batch) {
	auto &context = input.GetContext();
	const auto row_count = input.GetRowCount();
	const auto captures = input.GetArg(LAMBDA_ARGUMENT);
	const bool has_index = state.parameter_count == 2;
	state.scratch.Clear();
	auto positions = state.scratch.GetVector(0);
	auto lambda_results = state.scratch.GetVector(1);
	int64_t *position_data = nullptr;
	if (has_index) {
		positions.SetSize(state.capacity);
		position_data = positions.GetDataMutable<int64_t>();
	}
	const std::vector<const Vector *> parameters = has_index
	                                                   ? std::vector<const Vector *> {&lists.Elements(), &positions}
	                                                   : std::vector<const Vector *> {&lists.Elements()};

	idx_t batch_count = 0;
	auto flush = [&]() {
		if (batch_count == 0) {
			return;
		}
		context.InterruptCheck();
		const idx_t *rows = state.element_rows.data();
		if (has_index) {
			std::copy(state.element_rows.begin(), state.element_rows.begin() + static_cast<int64_t>(batch_count),
			          state.parameter_rows.begin());
			for (idx_t i = 0; i < batch_count; i++) {
				state.parameter_rows[batch_count + i] = i;
			}
			rows = state.parameter_rows.data();
		}
		state.executor.ExecuteLambda(batch_count, parameters, rows, &captures, state.capture_rows.data(),
		                             lambda_results);
		on_batch(batch_count, static_cast<const Vector &>(lambda_results));
		batch_count = 0;
	};

	for (idx_t row = 0; row < row_count; row++) {
		if (!lists.IsValid(row)) {
			continue;
		}
		const auto &entry = lists.Entry(row);
		for (idx_t i = 0; i < entry.length; i++) {
			if (batch_count == state.capacity) {
				flush();
			}
			state.element_rows[batch_count] = entry.offset + i;
			state.capture_rows[batch_count] = row;
			if (has_index) {
				position_data[batch_count] = static_cast<int64_t>(i) + state.index_offset;
			}
			batch_count++;
		}
	}
	flush();
}

//! Writes the list entries of the result from the number of elements each row keeps
void WriteListEntries(Vector &result, const ListArgument &lists, idx_t row_count, const std::vector<idx_t> &lengths) {
	auto entries = result.GetDataMutable<list_entry_t>();
	auto validity = result.GetValidityMutable();
	idx_t offset = 0;
	for (idx_t row = 0; row < row_count; row++) {
		entries[row].offset = offset;
		entries[row].length = 0;
		if (!lists.IsValid(row)) {
			validity.SetInvalid(row);
			continue;
		}
		entries[row].length = lengths[row];
		offset += lengths[row];
	}
}

void TransformResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	auto list_type = input.GetArgType(LIST_ARGUMENT);
	if (IsNullList(list_type)) {
		input.SetReturnType(list_type);
		return;
	}
	auto lambda = input.GetLambda(LAMBDA_ARGUMENT);
	input.SetReturnType(ListOf(input.GetContext().GetFactory(), lambda.GetReturnType()));
}

//! A field of a STRUCT value, if it has one of that name
std::optional<Value> StructField(const Value &value, const std::string &name) {
	if (value.IsNull()) {
		return std::nullopt;
	}
	auto type = value.GetLogicalType();
	if (type.GetTypeId() != LogicalTypeId::STRUCT) {
		return std::nullopt;
	}
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		if (type.GetStructChildName(i) == name) {
			return value.GetChild(i);
		}
	}
	return std::nullopt;
}

//! The elements of the result have the statistics of the body for those of the elements of the list, where the
//! engine can derive them: a lambda without an index that reads only the element
void TransformStats(ScalarFunction::StatsInput &input) {
	auto list_stats = input.GetArgStats(LIST_ARGUMENT);
	auto element_stats = StructField(list_stats.GetValue(), "child_stats");
	if (!element_stats) {
		return;
	}
	std::vector<Value> parameter_stats;
	parameter_stats.push_back(std::move(*element_stats));
	auto body_stats = input.GetLambdaStats(LAMBDA_ARGUMENT, parameter_stats);
	if (!body_stats) {
		return;
	}
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("child_stats", std::move(*body_stats));
	auto result = input.GetResultStats();
	result.SetValue(Value::CreateStruct(input.GetContext().GetFactory(), fields));
	result.SetCanHaveNull(list_stats.CanHaveNull());
	result.SetCanHaveValid(list_stats.CanHaveValid());
}

void TransformExec(ScalarFunction::ExecInput &input) {
	const auto row_count = input.GetRowCount();
	auto result = input.GetResult();
	auto list = input.GetArg(LIST_ARGUMENT);
	if (IsNullList(list.GetLogicalType())) {
		WriteNullRows(result, row_count);
		return;
	}
	auto &state = input.GetInitData<ElementLambdaState>();
	ListArgument lists(std::move(list));
	result.SetSize(row_count);

	std::vector<idx_t> lengths(row_count, 0);
	for (idx_t row = 0; row < row_count; row++) {
		if (lists.IsValid(row)) {
			lengths[row] = lists.Entry(row).length;
		}
	}
	auto result_elements = result.GetChild(0);
	idx_t element_count = 0;
	RunElementLambda(input, state, lists, [&](idx_t count, const Vector &lambda_results) {
		result_elements.CopyFrom(lambda_results, nullptr, count, element_count);
		element_count += count;
	});
	result_elements.SetSize(element_count);
	WriteListEntries(result, lists, row_count, lengths);
}

void FilterResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	auto list_type = input.GetArgType(LIST_ARGUMENT);
	if (list_type.GetTypeId() == LogicalTypeId::ARRAY) {
		input.SetReturnType(ListOf(input.GetContext().GetFactory(), list_type.GetArrayChildType()));
		return;
	}
	input.SetReturnType(list_type);
}

void FilterBind(ScalarFunction::BindInput &input) {
	auto boolean = input.GetContext().GetFactory().CreateType(LogicalTypeId::BOOLEAN);
	if (input.GetLambda(LAMBDA_ARGUMENT).GetReturnType() != boolean) {
		input.SetLambdaReturnType(LAMBDA_ARGUMENT, boolean);
	}
}

void FilterExec(ScalarFunction::ExecInput &input) {
	const auto row_count = input.GetRowCount();
	auto result = input.GetResult();
	auto list = input.GetArg(LIST_ARGUMENT);
	if (IsNullList(list.GetLogicalType())) {
		WriteNullRows(result, row_count);
		return;
	}
	auto &state = input.GetInitData<ElementLambdaState>();
	ListArgument lists(std::move(list));
	result.SetSize(row_count);

	std::vector<idx_t> lengths(row_count, 0);
	std::vector<idx_t> kept_rows(state.capacity);
	auto result_elements = result.GetChild(0);
	idx_t element_count = 0;
	RunElementLambda(input, state, lists, [&](idx_t count, const Vector &lambda_results) {
		const auto keep = lambda_results.GetView();
		const auto keep_data = keep.Data<bool>();
		idx_t kept = 0;
		for (idx_t i = 0; i < count; i++) {
			if (keep.IsValid(i) && keep_data[keep.SelAt(i)]) {
				kept_rows[kept++] = state.element_rows[i];
				lengths[state.capture_rows[i]]++;
			}
		}
		result_elements.CopyFrom(lists.Elements(), kept_rows.data(), kept, element_count);
		element_count += kept;
	});
	result_elements.SetSize(element_count);
	WriteListEntries(result, lists, row_count, lengths);
}

//===--------------------------------------------------------------------===//
// list_reduce
//===--------------------------------------------------------------------===//

std::string CommonTypeError(bool has_initial, const LogicalType &base, const LogicalType &body) {
	return std::string("No common super type between ") + (has_initial ? "initial value type " : "list element type ") +
	       base.ToText() + " and lambda return type " + body.ToText();
}

//! The accumulator, the element, and optionally the position of the element. The accumulator widens to the type of
//! the body, which the engine then binds again with it.
void ReduceLambda(ScalarFunction::LambdaInput &input) {
	const auto parameter_count = input.GetParameterCount();
	if (parameter_count > 3) {
		throw BinderException("This lambda function only supports up to three lambda parameters!");
	}
	auto element = ElementType(input.GetArgType(LIST_ARGUMENT));
	if (parameter_count < 2) {
		// the body binds first, so its errors come first; ResolveTypes refuses the lambda
		input.SetParameterType(0, element);
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	const bool has_initial = input.GetArgCount() == 3;
	auto accumulator = has_initial ? input.GetArgType(INITIAL_ARGUMENT) : element.Copy();
	auto body = input.GetBodyReturnType();
	if (body) {
		try {
			accumulator = factory.CreateCommonType(TypeList(accumulator.Copy(), body->Copy()));
		} catch (const cxx::Exception &) {
			throw BinderException(CommonTypeError(has_initial, accumulator, *body));
		}
	}
	input.SetParameterType(0, accumulator);
	input.SetParameterType(1, element);
	if (parameter_count == 3) {
		input.SetParameterType(2, factory.CreateType(LogicalTypeId::BIGINT));
	}
}

void ReduceResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	if (input.GetLambda(LAMBDA_ARGUMENT).GetParameterCount() < 2) {
		throw BinderException("list_reduce expects a function with 2 or 3 arguments");
	}
	auto list_type = input.GetArgType(LIST_ARGUMENT);
	if (IsNullList(list_type)) {
		input.SetReturnType(list_type);
		return;
	}
	input.SetReturnType(input.GetLambda(LAMBDA_ARGUMENT).GetParameterType(0));
}

void ReduceBind(ScalarFunction::BindInput &input) {
	if (IsNullList(input.GetArgType(LIST_ARGUMENT))) {
		return;
	}
	auto lambda = input.GetLambda(LAMBDA_ARGUMENT);
	auto accumulator = lambda.GetParameterType(0);
	if (lambda.GetReturnType() != accumulator) {
		input.SetLambdaReturnType(LAMBDA_ARGUMENT, accumulator);
	}
}

struct ReduceState : public LambdaState {
	ReduceState(const BoundExpression &lambda, Context &context)
	    : LambdaState(lambda, context), accumulator_type(lambda.GetParameterType(0)),
	      element_type(lambda.GetParameterType(1)), scratch(context.GetFactory(), ScratchTypes(context)) {
	}

	std::vector<LogicalType> ScratchTypes(Context &context) const {
		std::vector<LogicalType> types;
		for (idx_t i = 0; i < 4; i++) {
			types.push_back(accumulator_type.Copy());
		}
		types.push_back(context.GetFactory().CreateType(LogicalTypeId::BIGINT));
		return types;
	}

	LogicalType accumulator_type;
	LogicalType element_type;
	//! Two accumulators the lambda writes in turn, the finished accumulators, the cast initial values or first
	//! elements, and the position of the element
	DataChunk scratch;
	//! The elements gathered to be cast to the accumulator, when its type differs
	std::optional<DataChunk> element_chunk;
};

void ReduceInit(ScalarFunction::InitInput &input) {
	if (!input.HasContext()) {
		throw cxx::InvalidInputException("A lambda function runs only within a query");
	}
	input.SetInitData<ReduceState>(input.GetLambda(LAMBDA_ARGUMENT), input.GetContext());
}

void ReduceExec(ScalarFunction::ExecInput &input) {
	const auto row_count = input.GetRowCount();
	auto result = input.GetResult();
	auto list = input.GetArg(LIST_ARGUMENT);
	if (IsNullList(list.GetLogicalType())) {
		WriteNullRows(result, row_count);
		return;
	}
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto &state = input.GetInitData<ReduceState>();
	ListArgument lists(std::move(list));
	const auto captures = input.GetArg(LAMBDA_ARGUMENT);
	const bool has_initial = input.GetArgCount() == 3;
	const bool has_index = state.parameter_count == 3;
	result.SetSize(row_count);

	state.scratch.Clear();
	Vector accumulators[2] = {state.scratch.GetVector(0), state.scratch.GetVector(1)};
	auto finished = state.scratch.GetVector(2);
	auto first = state.scratch.GetVector(3);
	auto positions = state.scratch.GetVector(4);
	idx_t finished_count = 0;
	//! The row of `finished` each row of the result takes, unless its list is NULL
	std::vector<idx_t> finished_row(row_count, 0);
	std::vector<bool> is_null(row_count, false);

	// the initial values, as accumulators
	std::optional<Vector> initial;
	if (has_initial) {
		initial.emplace(input.GetArg(INITIAL_ARGUMENT));
		if (initial->GetLogicalType() != state.accumulator_type) {
			initial->Cast(factory, first);
			initial.emplace(state.scratch.GetVector(3));
		}
	}

	// the rows still reducing: the row, and where its accumulator is
	std::vector<idx_t> active;
	std::vector<idx_t> accumulator_rows;
	std::vector<idx_t> done_rows;
	std::vector<idx_t> done_accumulators;
	for (idx_t row = 0; row < row_count; row++) {
		if (!lists.IsValid(row)) {
			is_null[row] = true;
			continue;
		}
		if (lists.Entry(row).length == 0) {
			if (!has_initial) {
				throw cxx::Exception(DUCKDB_V2_ERROR_QUERY_PARAMETER_NOT_ALLOWED,
				                     "Cannot perform list_reduce on an empty input list");
			}
			done_rows.push_back(row);
			done_accumulators.push_back(row);
			continue;
		}
		active.push_back(row);
		accumulator_rows.push_back(has_initial ? row : lists.Entry(row).offset);
	}
	auto finish = [&](const Vector &source) {
		if (done_rows.empty()) {
			return;
		}
		finished.CopyFrom(source, done_accumulators.data(), done_accumulators.size(), finished_count);
		for (auto row : done_rows) {
			finished_row[row] = finished_count++;
		}
		done_rows.clear();
		done_accumulators.clear();
	};
	if (has_initial) {
		finish(*initial);
	}

	// without an initial value the first element is the accumulator
	const Vector *accumulator = has_initial ? &*initial : &lists.Elements();
	idx_t position = has_initial ? 0 : 1;
	if (!has_initial && state.element_type != state.accumulator_type && !active.empty()) {
		if (!state.element_chunk) {
			state.element_chunk.emplace(factory, TypeList(state.element_type.Copy()));
		}
		state.element_chunk->Clear();
		auto elements = state.element_chunk->GetVector(0);
		elements.CopyFrom(lists.Elements(), accumulator_rows.data(), accumulator_rows.size(), 0);
		elements.Cast(factory, first);
		for (idx_t i = 0; i < accumulator_rows.size(); i++) {
			accumulator_rows[i] = i;
		}
		accumulator = &first;
	}

	std::vector<idx_t> parameter_rows;
	std::vector<idx_t> capture_rows;
	std::vector<idx_t> next_active;
	std::vector<idx_t> element_rows;
	std::vector<const Vector *> parameters {nullptr, &lists.Elements()};
	if (has_index) {
		parameters.push_back(&positions);
	}
	idx_t turn = 0;
	while (!active.empty()) {
		context.InterruptCheck();
		next_active.clear();
		parameter_rows.clear();
		capture_rows.clear();
		element_rows.clear();
		for (idx_t i = 0; i < active.size(); i++) {
			const auto row = active[i];
			const auto &entry = lists.Entry(row);
			if (position >= entry.length) {
				done_rows.push_back(row);
				done_accumulators.push_back(accumulator_rows[i]);
				continue;
			}
			next_active.push_back(row);
			parameter_rows.push_back(accumulator_rows[i]);
			element_rows.push_back(entry.offset + position);
			capture_rows.push_back(row);
		}
		finish(*accumulator);
		const auto count = next_active.size();
		if (count == 0) {
			break;
		}
		parameter_rows.insert(parameter_rows.end(), element_rows.begin(), element_rows.end());
		parameters[0] = accumulator;
		if (has_index) {
			positions.MakeConstant(Value::Create(factory, static_cast<int64_t>(position + 1)), count);
			for (idx_t i = 0; i < count; i++) {
				parameter_rows.push_back(i);
			}
		}
		auto &next = accumulators[turn];
		state.executor.ExecuteLambda(count, parameters, parameter_rows.data(), &captures, capture_rows.data(), next);
		accumulator = &next;
		turn = 1 - turn;
		accumulator_rows.resize(count);
		for (idx_t i = 0; i < count; i++) {
			accumulator_rows[i] = i;
		}
		active.swap(next_active);
		position++;
	}

	if (finished_count > 0) {
		result.CopyFrom(finished, finished_row.data(), row_count, 0);
	}
	// a NULL row of a STRUCT result also needs its children NULL
	for (idx_t row = 0; row < row_count; row++) {
		if (is_null[row]) {
			result.SetNull(row);
		}
	}
}

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

struct LambdaFunctionInfo {
	const char *name;
	std::vector<const char *> aliases;
	const char *description;
	const char *example;
};

void Register(cxx::Extension &extension, Factory &factory, const LambdaFunctionInfo &info,
              const std::function<void(ScalarFunction &)> &configure, bool has_initial_overload) {
	std::vector<const char *> names {info.name};
	names.insert(names.end(), info.aliases.begin(), info.aliases.end());
	for (auto name : names) {
		for (int has_initial = 0; has_initial <= (has_initial_overload ? 1 : 0); has_initial++) {
			auto function = ScalarFunction::Create(factory);
			function.SetName(name);
			if (name != info.name) {
				function.SetAliasOf(info.name);
			}
			function.SetNullHandling(cxx::FunctionNullHandling::SPECIAL);
			auto signature = function.GetSignature();
			signature.AddParameter("list", ListOf(factory, factory.CreateType(LogicalTypeId::ANY)))
			    .AddParameter("lambda", factory.CreateType(LogicalTypeId::LAMBDA));
			if (has_initial) {
				signature.AddParameter("initial_value", factory.CreateType(LogicalTypeId::ANY));
			}
			signature.SetReturnType(factory.CreateType(LogicalTypeId::ANY));
			function.GetDocs()
			    .SetDescription(info.description)
			    .AddExample("", info.example)
			    .AddCategory("list")
			    .AddCategory("lambda");
			configure(function);
			extension.Register(function);
		}
	}
}

} // namespace

void RegisterListLambdaFunctions(cxx::Extension &extension, cxx::Factory &factory) {
	Register(
	    extension, factory,
	    {"list_transform",
	     {"array_transform", "list_apply", "array_apply", "apply"},
	     "Returns a list that is the result of applying the `lambda` function to each element of the input "
	     "`list`. The return type is defined by the return type of the `lambda` function.",
	     "list_transform([1, 2, 3], lambda x : x + 1)"},
	    [](ScalarFunction &function) {
		    function.SetLambdaCallback(ElementLambda)
		        .SetResolveTypesCallback(TransformResolveTypes)
		        .SetInitCallback(ElementLambdaInit)
		        .SetExecCallback(TransformExec)
		        .SetStatsCallback(TransformStats);
	    },
	    false);
	Register(
	    extension, factory,
	    {"list_filter",
	     {"array_filter", "filter"},
	     "Constructs a list from those elements of the input `list` for which the `lambda` function returns "
	     "`true`. DuckDB must be able to cast the `lambda` function's return type to `BOOL`. The return type of "
	     "`list_filter` is the same as the input list's.",
	     "list_filter([3, 4, 5], lambda x : x > 4)"},
	    [](ScalarFunction &function) {
		    function.SetLambdaCallback(ElementLambda)
		        .SetResolveTypesCallback(FilterResolveTypes)
		        .SetBindCallback(FilterBind)
		        .SetInitCallback(ElementLambdaInit)
		        .SetExecCallback(FilterExec);
	    },
	    false);
	Register(
	    extension, factory,
	    {"list_reduce",
	     {"array_reduce", "reduce"},
	     "Reduces all elements of the input `list` into a single scalar value by executing the `lambda` function "
	     "on a running result and the next list element. The `lambda` function has an optional `initial_value` "
	     "argument.",
	     "list_reduce([1, 2, 3], lambda x, y : x + y)"},
	    [](ScalarFunction &function) {
		    function.SetLambdaCallback(ReduceLambda)
		        .SetResolveTypesCallback(ReduceResolveTypes)
		        .SetBindCallback(ReduceBind)
		        .SetInitCallback(ReduceInit)
		        .SetExecCallback(ReduceExec);
	    },
	    true);
}

} // namespace core_functions_v2
} // namespace duckdb
