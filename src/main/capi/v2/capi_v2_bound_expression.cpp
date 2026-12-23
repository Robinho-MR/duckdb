#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/aggregate_state.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/storage/buffer_manager.hpp"

namespace duckdb::capiv2 {

//! Runs an aggregate over groups of the rows of its inputs: one state per group, updated in batches of at most a
//! vector's rows, finalized into the result and destroyed
class CV2AggregateRunner {
public:
	//! Without a client context, e.g. for the keys of an index, only database-wide services are used
	CV2AggregateRunner(DatabaseInstance &db, optional_ptr<ClientContext> context,
	                   const BoundAggregateExpression &aggr_p, const vector<LogicalType> &input_types)
	    : aggr(aggr_p), arena(BufferAllocator::Get(db)), update_states(LogicalType::POINTER),
	      rows(STANDARD_VECTOR_SIZE) {
		// children that are neither an input nor a constant, e.g. a cast of an input to the parameter type, or a
		// collation the bind of the aggregate added, are evaluated over the inputs
		vector<LogicalType> derived_types;
		for (auto &child : aggr.GetChildren()) {
			auto expression_class = child->GetExpressionClass();
			if (expression_class == ExpressionClass::BOUND_REF || expression_class == ExpressionClass::BOUND_CONSTANT) {
				continue;
			}
			if (!derived) {
				derived = context ? make_uniq<ExpressionExecutor>(*context) : make_uniq<ExpressionExecutor>(db);
			}
			derived->AddExpression(*child);
			derived_types.push_back(child->GetReturnType());
		}
		if (derived) {
			input_chunk.InitializeEmpty(input_types);
			derived_result.Initialize(Allocator::DefaultAllocator(), derived_types);
		}
	}

	void Run(const Vector *const *inputs, idx_t input_count, const duckdb_v2_list_entry *groups, idx_t group_count,
	         Vector &result) {
		arena.Reset();
		auto &function = aggr.Function();
		AggregateFinalizeInputData input_data(aggr, arena);
		AggregateStateInput state_input(function, aggr.BindInfo().get());
		const auto state_size = function.GetStateSizeCallback()(state_input);
		auto state_buffer = make_unsafe_uniq_array_uninitialized<data_t>(state_size * group_count);

		StateGuard states(aggr, group_count);
		auto state_data = FlatVector::GetDataMutable<data_ptr_t>(states.states);
		auto update_data = FlatVector::GetDataMutable<data_ptr_t>(update_states);
		idx_t pending = 0;
		for (idx_t g = 0; g < group_count; g++) {
			state_data[g] = state_buffer.get() + state_size * g;
			function.GetStateInitCallback()(state_input, &state_data[g], 1);
			states.initialized = g + 1;
			const auto &group = groups[g];
			for (idx_t row = group.offset; row < group.offset + group.length; row++) {
				if (pending == STANDARD_VECTOR_SIZE) {
					Update(inputs, input_count, input_data, pending);
					pending = 0;
				}
				rows.set_index(pending, row);
				update_data[pending] = state_data[g];
				pending++;
			}
		}
		if (pending != 0) {
			Update(inputs, input_count, input_data, pending);
		}

		// a fresh vector per call, so that a result handed out earlier is never overwritten
		Vector output(aggr.GetReturnType());
		FlatVector::SetSize(output, group_count);
		function.GetStateFinalizeCallback()(states.states, input_data, output, group_count, 0);
		if (output.size() != group_count) {
			FlatVector::SetSize(output, group_count);
		}
		result.Reference(output);
	}

private:
	//! The states of one run, destroyed with the run, also when the aggregate fails
	struct StateGuard {
		StateGuard(const BoundAggregateExpression &aggr, idx_t count)
		    : aggr(aggr), states(LogicalType::POINTER, count) {
		}
		~StateGuard() { // NOLINT
			if (initialized == 0 || !aggr.Function().HasStateDestructorCallback()) {
				return;
			}
			ArenaAllocator allocator(Allocator::DefaultAllocator());
			AggregateInputData input_data(aggr, allocator);
			aggr.Function().GetStateDestructorCallback()(states, input_data, initialized);
		}

		const BoundAggregateExpression &aggr;
		Vector states;
		//! The states initialized so far: the others hold uninitialized memory
		idx_t initialized = 0;
	};

	void Update(const Vector *const *inputs, idx_t input_count, AggregateInputData &input_data, idx_t count) {
		vector<Vector> slices;
		slices.reserve(input_count);
		for (idx_t i = 0; i < input_count; i++) {
			slices.emplace_back(*inputs[i], rows, count);
		}
		if (derived) {
			for (idx_t i = 0; i < input_count; i++) {
				input_chunk.data[i].Reference(slices[i]);
			}
			input_chunk.SetChildCardinality(count);
			derived_result.Reset();
			derived->Execute(input_chunk, derived_result);
		}
		auto &children = aggr.GetChildren();
		vector<Vector> arguments;
		arguments.reserve(children.size());
		idx_t derived_idx = 0;
		for (auto &child : children) {
			switch (child->GetExpressionClass()) {
			case ExpressionClass::BOUND_REF:
				arguments.emplace_back(Vector::Ref(slices[child->Cast<BoundReferenceExpression>().Index()]));
				break;
			case ExpressionClass::BOUND_CONSTANT:
				arguments.emplace_back(child->Cast<BoundConstantExpression>().GetValue(), count_t(count));
				break;
			default:
				arguments.emplace_back(Vector::Ref(derived_result.data[derived_idx++]));
				break;
			}
		}
		aggr.Function().GetStateUpdateCallback()(arguments.data(), input_data, arguments.size(), update_states, count);
	}

private:
	const BoundAggregateExpression &aggr;
	//! The memory the aggregate allocates for its states, reset by each run
	ArenaAllocator arena;
	//! Per row of a batch: the state it updates
	Vector update_states;
	//! Per row of a batch: the row of the inputs it reads
	SelectionVector rows;
	unique_ptr<ExpressionExecutor> derived;
	DataChunk input_chunk;
	DataChunk derived_result;
};

class CV2BoundExpressionExecutor {
public:
	//! An aggregate runs without a client context; other expressions need one
	CV2BoundExpressionExecutor(optional_ptr<ClientContext> context, const CV2BoundExpression &source)
	    : source(source.Copy()), input_types(this->source->GetInputTypes()),
	      capture_type(LogicalType::TUPLE(this->source->capture_types)) {
		if (this->source->IsAggregate()) {
			auto db = context ? context->db : this->source->db.lock();
			if (!db) {
				throw InvalidInputException("The database the aggregate was bound in is closed");
			}
			aggregate =
			    make_uniq<CV2AggregateRunner>(*db, context, this->source->expression->Cast<BoundAggregateExpression>(),
			                                  this->source->parameter_types);
			return;
		}
		if (!context) {
			throw InvalidInputException("context is null: only an aggregate executor runs without a client context");
		}
		executor = make_uniq<ExpressionExecutor>(*context, *this->source->expression);
		lambda_chunk.InitializeEmpty(input_types);
		parameter_in_order.resize(this->source->parameter_types.size());
	}

	void ExecuteAggregate(const Vector *const *inputs, idx_t input_count, const duckdb_v2_list_entry *groups,
	                      idx_t group_count, Vector &result) {
		if (!aggregate) {
			throw InvalidInputException("The expression is not an aggregate: run it with "
			                            "duckdb_v2_bound_expression_executor_execute or "
			                            "duckdb_v2_bound_expression_executor_execute_lambda");
		}
		auto &parameter_types = source->parameter_types;
		if (input_count != parameter_types.size()) {
			throw InvalidInputException("The aggregate has %llu inputs, but %llu input vectors were passed",
			                            parameter_types.size(), input_count);
		}
		for (idx_t i = 0; i < input_count; i++) {
			if (!inputs[i]) {
				throw InvalidInputException("Input vector %llu is null", i);
			}
			if (inputs[i]->GetType() != parameter_types[i]) {
				throw InvalidInputException("Input vector %llu is of type %s, the aggregate reads %s", i,
				                            inputs[i]->GetType().ToString(), parameter_types[i].ToString());
			}
		}
		CheckResult(result);
		if (group_count > STANDARD_VECTOR_SIZE) {
			throw InvalidInputException("A batch of %llu groups exceeds the vector size of %llu groups", group_count,
			                            idx_t(STANDARD_VECTOR_SIZE));
		}
		for (idx_t g = 0; g < group_count; g++) {
			for (idx_t i = 0; i < input_count; i++) {
				auto size = inputs[i]->size();
				if (groups[g].length > size || groups[g].offset > size - groups[g].length) {
					throw InvalidInputException(
					    "Group %llu of %llu rows at row %llu exceeds the %llu rows of input %llu", g, groups[g].length,
					    groups[g].offset, size, i);
				}
			}
		}
		if (group_count == 0) {
			return;
		}
		aggregate->Run(inputs, input_count, groups, group_count, result);
	}

	void Execute(const Vector &input, idx_t offset, idx_t count, Vector &result) {
		CheckNotAggregate();
		auto &parameter_types = source->parameter_types;
		if (parameter_types.size() != 1 || !source->capture_types.empty()) {
			throw InvalidInputException("The expression reads %llu parameters and %llu captures: run it with "
			                            "duckdb_v2_bound_expression_executor_execute_lambda",
			                            parameter_types.size(), source->capture_types.size());
		}
		if (input.GetType() != parameter_types[0]) {
			throw InvalidInputException("The input vector is of type %s, the expression reads %s",
			                            input.GetType().ToString(), parameter_types[0].ToString());
		}
		CheckResult(result);
		if (offset > input.size() || count > input.size() - offset) {
			throw InvalidInputException("The window of %llu rows at row %llu exceeds the input's %llu rows", count,
			                            offset, input.size());
		}
		CheckCount(count);
		if (count == 0) {
			return;
		}
		SelectionVector sel(offset, count);
		Vector window(input, sel, count);
		DataChunk chunk;
		chunk.InitializeEmpty(input_types);
		chunk.data[0].Reference(window);
		chunk.SetChildCardinality(count);
		Run(chunk, result);
	}

	void ExecuteLambda(idx_t count, const Vector *const *parameters, const idx_t *parameter_rows, idx_t parameter_count,
	                   optional_ptr<Vector> captures, const idx_t *capture_rows, Vector &result) {
		CheckNotAggregate();
		auto &parameter_types = source->parameter_types;
		auto &capture_types = source->capture_types;
		if (parameter_count != parameter_types.size()) {
			throw InvalidInputException("The lambda has %llu parameters, but %llu parameter vectors were passed",
			                            parameter_types.size(), parameter_count);
		}
		for (idx_t p = 0; p < parameter_count; p++) {
			if (!parameters[p]) {
				throw InvalidInputException("Parameter vector %llu is null", p);
			}
			if (parameters[p]->GetType() != parameter_types[p]) {
				throw InvalidInputException("Parameter vector %llu is of type %s, the lambda reads %s", p,
				                            parameters[p]->GetType().ToString(), parameter_types[p].ToString());
			}
		}
		if (!capture_types.empty()) {
			if (!captures) {
				throw InvalidInputException("The lambda has %llu captures, but no capture vector was passed",
				                            capture_types.size());
			}
			if (captures->GetType() != capture_type) {
				throw InvalidInputException("The capture vector is of type %s, not the argument of the lambda",
				                            captures->GetType().ToString());
			}
		}
		CheckResult(result);
		CheckCount(count);
		for (idx_t p = 0; p < parameter_count; p++) {
			auto in_order = CheckRows(parameter_rows ? parameter_rows + p * count : nullptr, count,
			                          parameters[p]->size(), "parameter");
			parameter_in_order[p] = in_order;
		}
		bool captures_in_order = true;
		if (!capture_types.empty() && captures->GetVectorType() != VectorType::CONSTANT_VECTOR) {
			captures_in_order = CheckRows(capture_rows, count, captures->size(), "capture");
		}
		if (count == 0) {
			return;
		}

		auto &chunk = lambda_chunk;
		// the vectors the chunk slices, which must outlive the execution
		vector<Vector> slices;
		slices.reserve(parameter_count + capture_types.size());
		// a vector read in order with exactly `count` rows is referenced in place; any other is sliced, as sizing the
		// chunk resizes the vectors it references, which the caller still reads
		SelectionVector identity;
		auto read_rows = [&](Vector &target, const Vector &source, const SelectionVector *rows) {
			if (!rows && source.size() == count) {
				target.Reference(source);
				return;
			}
			if (!rows) {
				if (!identity.data()) {
					identity.Initialize(count);
					for (idx_t i = 0; i < count; i++) {
						identity.set_index(i, i);
					}
				}
				rows = &identity;
			}
			slices.emplace_back(source, *rows, count);
			target.Reference(slices.back());
		};
		SelectionVector parameter_sel;
		for (idx_t p = 0; p < parameter_count; p++) {
			auto &target = chunk.data[parameter_count - p - 1];
			if (parameter_in_order[p]) {
				read_rows(target, *parameters[p], nullptr);
				continue;
			}
			parameter_sel.Initialize(count);
			for (idx_t i = 0; i < count; i++) {
				parameter_sel.set_index(i, parameter_rows[p * count + i]);
			}
			read_rows(target, *parameters[p], &parameter_sel);
		}
		// the captures are read in place, a vector of another layout is flattened into a copy
		unique_ptr<Vector> flat_captures;
		if (!capture_types.empty() && captures->GetVectorType() != VectorType::FLAT_VECTOR &&
		    captures->GetVectorType() != VectorType::CONSTANT_VECTOR) {
			flat_captures = make_uniq<Vector>(captures->GetType());
			flat_captures->Reference(*captures);
			flat_captures->Flatten();
			captures = flat_captures.get();
		}
		if (!capture_types.empty()) {
			auto &entries = StructVector::GetEntries(*captures);
			SelectionVector capture_sel;
			for (idx_t c = 0; c < capture_types.size(); c++) {
				auto &target = chunk.data[parameter_count + c];
				auto &entry = entries[c];
				if (entry.GetVectorType() == VectorType::CONSTANT_VECTOR || captures_in_order) {
					read_rows(target, entry, nullptr);
					continue;
				}
				if (!capture_sel.data()) {
					capture_sel.Initialize(count);
					for (idx_t i = 0; i < count; i++) {
						capture_sel.set_index(i, capture_rows[i]);
					}
				}
				read_rows(target, entry, &capture_sel);
			}
		}
		chunk.SetChildCardinality(count);
		Run(chunk, result);
	}

private:
	void CheckNotAggregate() const {
		if (aggregate) {
			throw InvalidInputException(
			    "The expression is an aggregate: run it with duckdb_v2_bound_expression_executor_execute_aggregate");
		}
	}

	void CheckResult(const Vector &result) const {
		auto &return_type = source->expression->GetReturnType();
		if (result.GetType() != return_type) {
			throw InvalidInputException("The result vector is of type %s, the expression returns %s",
			                            result.GetType().ToString(), return_type.ToString());
		}
	}

	static void CheckCount(idx_t count) {
		if (count > STANDARD_VECTOR_SIZE) {
			throw InvalidInputException("A batch of %llu rows exceeds the vector size of %llu rows", count,
			                            idx_t(STANDARD_VECTOR_SIZE));
		}
	}

	//! Checks the rows read from a vector, and returns whether they are its first `count` rows in order
	static bool CheckRows(const idx_t *rows, idx_t count, idx_t size, const char *what) {
		if (!rows) {
			if (count > size) {
				throw InvalidInputException("The %llu rows exceed the %llu rows of a %s vector", count, size, what);
			}
			return true;
		}
		bool in_order = true;
		for (idx_t i = 0; i < count; i++) {
			if (rows[i] >= size) {
				throw InvalidInputException("Row %llu of a %s vector is out of range: it has %llu rows", rows[i], what,
				                            size);
			}
			in_order = in_order && rows[i] == i;
		}
		return in_order;
	}

	void Run(DataChunk &chunk, Vector &result) {
		// a fresh vector per call, so that a result handed out earlier is never overwritten
		Vector output(source->expression->GetReturnType());
		executor->ExecuteExpression(chunk, output);
		result.Reference(output);
	}

private:
	unique_ptr<CV2BoundExpression> source;
	vector<LogicalType> input_types;
	//! The type of the capture vector: a TUPLE of the capture types
	LogicalType capture_type;
	//! Runs the expression, unless it is an aggregate
	unique_ptr<ExpressionExecutor> executor;
	//! Runs the aggregate, for an aggregate
	unique_ptr<CV2AggregateRunner> aggregate;
	//! The chunk of the lambda's inputs, reused across calls
	DataChunk lambda_chunk;
	//! Per parameter of the last call: whether it reads its first `count` rows in order
	vector<bool> parameter_in_order;
};

static auto Convert(duckdb_v2_bound_expression_executor_handle executor) -> CV2BoundExpressionExecutor * {
	return reinterpret_cast<CV2BoundExpressionExecutor *>(executor);
}
static auto Convert(CV2BoundExpressionExecutor *executor) -> duckdb_v2_bound_expression_executor_handle {
	return reinterpret_cast<duckdb_v2_bound_expression_executor_handle>(executor);
}

static auto CreateCollationKey(ClientContext &context, const LogicalType &type) -> unique_ptr<CV2BoundExpression> {
	if (IsSignatureOnlyType(type)) {
		throw InvalidInputException("A collation key needs a concrete type, not %s", type.ToString());
	}
	CheckNoWildcardType(type, "A collation key type");
	unique_ptr<Expression> key = make_uniq<BoundReferenceExpression>(type, 0U);
	ExpressionBinder::PushCollation(context, key, type);
	return make_uniq<CV2BoundExpression>(vector<LogicalType> {type}, vector<LogicalType>(), std::move(key));
}

static auto CreateAggregate(const CV2FunctionBindInfo &info, const string &name, const vector<LogicalType> &input_types,
                            const vector<idx_t> &arg_indices) -> unique_ptr<CV2BoundExpression> {
	for (auto index : arg_indices) {
		if (index >= info.GetArgCount()) {
			throw InvalidInputException("Argument index %llu is out of range: the call has %llu arguments", index,
			                            info.GetArgCount());
		}
	}
	auto &context = info.GetClientContext();
	// the aggregate is looked up first, so that a call with an unresolved parameter still reports an unknown name
	auto &catalog = Catalog::GetSystemCatalog(context);
	auto &entry = catalog.GetEntry<AggregateFunctionCatalogEntry>(
	    context, QualifiedName(catalog.GetName(), info.schema, Identifier(name)));
	for (auto &type : input_types) {
		if (TypeVisitor::Contains(type, LogicalTypeId::UNKNOWN)) {
			throw ParameterNotResolvedException();
		}
		if (IsSignatureOnlyType(type)) {
			throw InvalidInputException("An aggregate input needs a concrete type, not %s", type.ToString());
		}
		CheckNoWildcardType(type, "An aggregate input type");
	}

	vector<unique_ptr<Expression>> children;
	for (idx_t i = 0; i < input_types.size(); i++) {
		children.push_back(make_uniq<BoundReferenceExpression>(input_types[i], i));
	}
	for (auto index : arg_indices) {
		children.push_back(info.GetArgExpression(index));
	}
	// the aggregate constructs DECIMAL types within the width the call is bound in
	const auto decimal_width_limit = info.GetDecimalWidthLimit();
	FunctionBinder function_binder(context, &decimal_width_limit);
	ErrorData error;
	auto aggregate = function_binder.BindAggregateFunction(entry, std::move(children), error);
	if (!aggregate) {
		throw BinderException("No matching aggregate function\n%s", error.Message());
	}
	auto &function = aggregate->Function();
	if (!function.HasStateUpdateCallback() || !function.HasStateFinalizeCallback() ||
	    !function.HasStateInitCallback() || !function.HasStateSizeCallback()) {
		throw InvalidInputException("Aggregate function %s cannot run over groups of rows", aggregate->ToString());
	}
	// the inputs are read as passed, cast to the bound argument types: whatever the bind put in their place (a
	// constant, a collation) is ignored, as list_aggregate does
	auto &aggr_children = aggregate->GetChildrenMutable();
	auto &argument_types = function.GetArguments();
	for (idx_t i = 0; i < input_types.size() && i < aggr_children.size(); i++) {
		unique_ptr<Expression> input = make_uniq<BoundReferenceExpression>(input_types[i], i);
		if (i < argument_types.size() && argument_types[i].id() != LogicalTypeId::ANY &&
		    argument_types[i] != input_types[i]) {
			input = BoundCastExpression::AddCastToType(context, std::move(input), argument_types[i]);
		}
		aggr_children[i] = std::move(input);
	}
	// the arguments of the call are passed to the aggregate as constants - children after them were added by its bind
	const auto end = MinValue<idx_t>(aggr_children.size(), input_types.size() + arg_indices.size());
	for (idx_t child_idx = input_types.size(); child_idx < end; child_idx++) {
		auto &child = aggr_children[child_idx];
		if (!child->IsFoldable()) {
			throw InvalidInputException("Aggregate function %s cannot run over groups of rows: extra arguments must "
			                            "be constant",
			                            aggregate->ToString());
		}
		child = make_uniq<BoundConstantExpression>(ExpressionExecutor::EvaluateScalar(context, *child));
	}
	auto result = make_uniq<CV2BoundExpression>(input_types, vector<LogicalType>(), std::move(aggregate));
	result->db = context.db;
	return result;
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_function_bind_create_collation_key(duckdb_v2_function_bind_info_handle info,
                                                             duckdb_v2_logical_type_handle type,
                                                             duckdb_v2_bound_expression_handle *out_expression,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(out_expression);
	*out_expression = nullptr;
	return WithErrorHandler(err, [&]() {
		auto type_ref = Convert(type);
		const auto &key_type = *type_ref;
		auto key = CreateCollationKey(Convert(info)->GetClientContext(), key_type);
		*out_expression = Convert(key.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_function_bind_create_aggregate(duckdb_v2_function_bind_info_handle info, const char *name,
                                                         idx_t name_length,
                                                         const duckdb_v2_logical_type_handle *input_types,
                                                         idx_t input_count, const idx_t *arg_indices, idx_t arg_count,
                                                         duckdb_v2_bound_expression_handle *out_expression,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	if (input_count > 0) {
		DUCKDB_CHECK_ARG(input_types);
	}
	if (arg_count > 0) {
		DUCKDB_CHECK_ARG(arg_indices);
	}
	DUCKDB_CHECK_ARG(out_expression);
	*out_expression = nullptr;
	return WithErrorHandler(err, [&]() {
		auto function_name = ConvertIdentifierName(name, name_length);
		if (function_name.empty()) {
			throw duckdb::InvalidInputException("The name of the aggregate function cannot be empty");
		}
		duckdb::vector<duckdb::LogicalType> types;
		for (idx_t i = 0; i < input_count; i++) {
			if (!input_types[i]) {
				throw duckdb::InvalidInputException("Input type %llu is null", i);
			}
			auto type_ref = Convert(input_types[i]);
			const duckdb::LogicalType &type = *type_ref;
			types.push_back(type);
		}
		duckdb::vector<idx_t> indices(arg_indices, arg_indices + arg_count);
		auto aggregate = CreateAggregate(*Convert(info), duckdb::string(function_name), types, indices);
		*out_expression = Convert(aggregate.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_copy(duckdb_v2_bound_expression_handle expression,
                                                duckdb_v2_bound_expression_handle *out_expression,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(out_expression);
	*out_expression = nullptr;
	return WithErrorHandler(err, [&]() { *out_expression = Convert(Convert(expression)->Copy().release()); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_destroy(duckdb_v2_bound_expression_handle *expression) {
	return WithErrorHandler(nullptr, [&]() {
		if (!expression) {
			return;
		}
		if (*expression) {
			delete Convert(*expression);
			*expression = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_get_return_type(duckdb_v2_bound_expression_handle expression,
                                                           duckdb_v2_logical_type_handle *type,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(Convert(expression)->expression->GetReturnType()); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_get_parameter_count(duckdb_v2_bound_expression_handle expression,
                                                               idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(expression)->parameter_types.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_get_parameter_type(duckdb_v2_bound_expression_handle expression, idx_t index,
                                                              duckdb_v2_logical_type_handle *type,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &parameter_types = Convert(expression)->parameter_types;
		if (index >= parameter_types.size()) {
			throw duckdb::InvalidInputException("Parameter index %llu is out of range: the expression has %llu", index,
			                                    parameter_types.size());
		}
		*type = Convert(parameter_types[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_is_equal(duckdb_v2_bound_expression_handle left,
                                                    duckdb_v2_bound_expression_handle right, bool *result,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(left);
	DUCKDB_CHECK_ARG(right);
	DUCKDB_CHECK_ARG(result);
	return WithErrorHandler(err, [&]() { *result = Convert(left)->Equals(*Convert(right)); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_create(duckdb_v2_bound_expression_handle expression,
                                                           duckdb_v2_context_handle context,
                                                           duckdb_v2_bound_expression_executor_handle *out_executor,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(out_executor);
	*out_executor = nullptr;
	return WithErrorHandler(err, [&]() {
		duckdb::optional_ptr<duckdb::ClientContext> client;
		if (context) {
			client = &Convert(context)->context;
		}
		auto executor = duckdb::make_uniq<CV2BoundExpressionExecutor>(client, *Convert(expression));
		*out_executor = Convert(executor.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_execute(duckdb_v2_bound_expression_executor_handle executor,
                                                            duckdb_v2_vector_handle input, idx_t offset, idx_t count,
                                                            duckdb_v2_vector_handle result,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(input);
	DUCKDB_CHECK_ARG(result);
	return WithErrorHandler(err,
	                        [&]() { Convert(executor)->Execute(*Convert(input), offset, count, *Convert(result)); });
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_execute_lambda(
    duckdb_v2_bound_expression_executor_handle executor, idx_t count, const duckdb_v2_vector_handle *parameters,
    const idx_t *parameter_rows, idx_t parameter_count, duckdb_v2_vector_handle captures, const idx_t *capture_rows,
    duckdb_v2_vector_handle result, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(result);
	if (parameter_count > 0) {
		DUCKDB_CHECK_ARG(parameters);
	}
	return WithErrorHandler(err, [&]() {
		duckdb::vector<const duckdb::Vector *> parameter_vectors;
		for (idx_t p = 0; p < parameter_count; p++) {
			parameter_vectors.push_back(parameters[p] ? Convert(parameters[p]) : nullptr);
		}
		Convert(executor)->ExecuteLambda(count, parameter_vectors.data(), parameter_rows, parameter_count,
		                                 captures ? Convert(captures) : nullptr, capture_rows, *Convert(result));
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_execute_aggregate(
    duckdb_v2_bound_expression_executor_handle executor, const duckdb_v2_vector_handle *inputs, idx_t input_count,
    const duckdb_v2_list_entry *groups, idx_t group_count, duckdb_v2_vector_handle result,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(result);
	if (input_count > 0) {
		DUCKDB_CHECK_ARG(inputs);
	}
	if (group_count > 0) {
		DUCKDB_CHECK_ARG(groups);
	}
	return WithErrorHandler(err, [&]() {
		duckdb::vector<const duckdb::Vector *> input_vectors;
		for (idx_t i = 0; i < input_count; i++) {
			input_vectors.push_back(inputs[i] ? Convert(inputs[i]) : nullptr);
		}
		Convert(executor)->ExecuteAggregate(input_vectors.data(), input_count, groups, group_count, *Convert(result));
	});
}

DUCKDB_V2_ERROR duckdb_v2_bound_expression_executor_destroy(duckdb_v2_bound_expression_executor_handle *executor) {
	return WithErrorHandler(nullptr, [&]() {
		if (!executor) {
			return;
		}
		if (*executor) {
			delete Convert(*executor);
			*executor = nullptr;
		}
	});
}
