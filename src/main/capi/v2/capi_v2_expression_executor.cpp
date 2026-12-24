#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include <cstring>

#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/operator/aggregate/ungrouped_aggregate_state.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/table_filter_state.hpp"

namespace duckdb::capiv2 {
namespace {

//! Binds an expression over the input columns of an executor: a scalar expression, or one aggregate call at its root
class ChunkExpressionBinder final : public ExpressionBinder {
public:
	ChunkExpressionBinder(Binder &binder, ClientContext &context, const ParsedExpression &root)
	    : ExpressionBinder(binder, context), root(root) {
	}

protected:
	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) override {
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::SUBQUERY:
			return BindResult("subqueries are not allowed in an executor expression");
		case ExpressionClass::PARAMETER:
			return BindResult("prepared statement parameters are not allowed in an executor expression");
		case ExpressionClass::WINDOW:
			return BindResult("window functions are not allowed in an executor expression");
		default:
			return ExpressionBinder::BindExpression(expr, depth, root_expression);
		}
	}

	BindResult BindAggregate(const FunctionExpression &aggr, AggregateFunctionCatalogEntry &function,
	                         idx_t depth) override {
		if (&aggr != &root || inside_aggregate) {
			return BindResult(UnsupportedAggregateMessage());
		}
		if (aggr.Distinct() || aggr.Filter() || (aggr.OrderBy() && !aggr.OrderBy()->orders.empty()) ||
		    aggr.ExportState()) {
			return BindResult("the aggregate of an executor expression takes no DISTINCT, FILTER, ORDER BY or "
			                  "EXPORT_STATE");
		}
		inside_aggregate = true;
		ErrorData error;
		vector<pair<Identifier, unique_ptr<Expression>>> arguments;
		for (auto &argument : aggr.GetArguments()) {
			auto bound = BindChild(argument.GetExpression(), 0, error, argument.GetName());
			arguments.emplace_back(aggr.IsLegacyFunctionCall() ? Identifier() : argument.GetName(), std::move(bound));
		}
		inside_aggregate = false;
		if (error.HasError()) {
			return BindResult(std::move(error));
		}
		FunctionBinder function_binder(binder);
		auto bound = function_binder.BindAggregateFunction(function, std::move(arguments), error);
		if (!bound) {
			error.AddQueryLocation(aggr);
			error.Throw();
		}
		if (!bound->Function().CanAggregate()) {
			return BindResult(StringUtil::Format("function %s can only be used as a window function", function.name));
		}
		return BindResult(std::move(bound));
	}

	string UnsupportedAggregateMessage() override {
		return "an executor expression takes an aggregate only as a single call at its top";
	}

private:
	const ParsedExpression &root;
	bool inside_aggregate = false;
};

//! Serializes the binds of the executors of a client
struct ExpressionExecutorBindLock : public ClientContextState {
	mutex lock;
};
constexpr const char *BIND_LOCK_KEY = "capi_v2_expression_executor_bind";

//! Parses the text of exactly one expression, with nothing around it
unique_ptr<ParsedExpression> ParseExpression(ClientContext &context, const string &text) {
	Parser parser(context);
	parser.ParseQuery("SELECT " + text);
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw ParserException("Expected a single expression, found \"%s\"", text);
	}
	auto &node = parser.statements[0]->Cast<SelectStatement>().node;
	if (node->type != QueryNodeType::SELECT_NODE) {
		throw ParserException("Expected a single expression, found \"%s\"", text);
	}
	auto &select = node->Cast<SelectNode>();
	if (select.select_list.size() != 1 || !select.modifiers.empty() || select.where_clause ||
	    !select.groups.group_expressions.empty() || select.having || select.qualify || select.sample ||
	    (select.from_table && select.from_table->type != TableReferenceType::EMPTY_FROM) ||
	    node->cte_map.map.size() != 0) {
		throw ParserException("Expected a single expression, found \"%s\"", text);
	}
	return std::move(select.select_list[0]);
}

} // namespace

//! A bound expression over the input columns, evaluated on chunks of them
struct CV2ExpressionExecutor {
	shared_ptr<ClientContext> context;
	vector<LogicalType> input_types;
	unique_ptr<Expression> expression;
	//! Scalar: the expression. Aggregate: its arguments
	unique_ptr<ExpressionExecutor> executor;
	//! Aggregate only: the aggregate expression, its state and the arguments evaluated per chunk
	vector<unique_ptr<Expression>> aggregates;
	unique_ptr<UngroupedAggregateState> state;
	unique_ptr<ArenaAllocator> allocator;
	DataChunk arguments;
	Vector repeated_state {LogicalType::POINTER};
	//! Select only: the input columns the expression reads
	vector<idx_t> referenced;
	bool referenced_known = false;
	//! Select only: the expression as a filter on the one column it reads, evaluated once per dictionary. The
	//! filter state refers to the expression, so it is destroyed first
	unique_ptr<Expression> dictionary_filter_expression;
	unique_ptr<ExpressionFilterState> dictionary_filter;
	bool dictionary_filter_known = false;
	//! Select only: the selection buffer and the view of the input, kept across calls
	SelectionVector select_rows;
	DataChunk select_view;
	//! Vectors that hold no data, which the view refers to between calls so that it keeps no input alive
	DataChunk select_empty;
	bool select_view_ready = false;

	bool IsAggregate() const {
		return expression->GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE;
	}
	const LogicalType &ReturnType() const {
		return expression->GetReturnType();
	}

	void ResetAggregate() {
		state.reset();
		allocator = make_uniq<ArenaAllocator>(BufferAllocator::Get(*context));
		state = make_uniq<UngroupedAggregateState>(aggregates);
	}

	void CheckInput(const DataChunk &input, const char *function) const {
		if (input.ColumnCount() != input_types.size()) {
			throw InvalidInputException("%s: the chunk has %llu columns, the executor takes %llu", function,
			                            input.ColumnCount(), input_types.size());
		}
		for (idx_t i = 0; i < input_types.size(); i++) {
			if (input.data[i].GetType() != input_types[i]) {
				throw InvalidInputException("%s: column %llu of the chunk is %s, the executor takes %s", function, i,
				                            input.data[i].GetType().ToString(), input_types[i].ToString());
			}
		}
	}

	void CheckResult(const Vector &result, const char *function) const {
		if (result.GetType() != ReturnType()) {
			throw InvalidInputException("%s: the result vector is %s, the expression returns %s", function,
			                            result.GetType().ToString(), ReturnType().ToString());
		}
	}
};

inline auto Convert(duckdb_v2_expression_executor_handle executor) -> CV2ExpressionExecutor * {
	return reinterpret_cast<CV2ExpressionExecutor *>(executor);
}

inline auto Convert(CV2ExpressionExecutor *executor) -> duckdb_v2_expression_executor_handle {
	return reinterpret_cast<duckdb_v2_expression_executor_handle>(executor);
}

} // namespace duckdb::capiv2

using namespace duckdb;
using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_expression_executor_create(duckdb_v2_factory_handle factory, const char *expression,
                                                     idx_t expression_length, const char *const *input_names,
                                                     const idx_t *input_name_lengths,
                                                     const duckdb_v2_logical_type_handle *input_types,
                                                     idx_t input_count, duckdb_v2_expression_executor_handle *executor,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_STR_ARG(expression, expression_length);
	DUCKDB_CHECK_ARG(executor);
	*executor = nullptr;
	if (input_count > 0) {
		DUCKDB_CHECK_ARG(input_names);
		DUCKDB_CHECK_ARG(input_name_lengths);
		DUCKDB_CHECK_ARG(input_types);
	}
	return WithErrorHandler(err, [&]() {
		auto client = Convert(factory)->TryGetClientContext();
		if (!client) {
			throw InvalidInputException(
			    "duckdb_v2_expression_executor_create: the factory has no client, use a connection's or a callback's");
		}
		auto result = make_uniq<CV2ExpressionExecutor>();
		result->context = client->shared_from_this();
		vector<Identifier> names;
		for (idx_t i = 0; i < input_count; i++) {
			if (!input_types[i]) {
				throw InvalidInputException("duckdb_v2_expression_executor_create: input type %llu is null", i);
			}
			if (!input_names[i] && input_name_lengths[i] > 0) {
				throw InvalidInputException("duckdb_v2_expression_executor_create: input name %llu is null", i);
			}
			names.emplace_back(string(input_names[i] ? input_names[i] : "", input_name_lengths[i]));
			auto type_ref = Convert(input_types[i]);
			result->input_types.push_back(*type_ref);
		}
		const string text(expression ? expression : "", expression_length);
		auto &context = *client;
		auto bind = [&]() {
			auto parsed = ParseExpression(context, text);
			auto binder = Binder::CreateBinder(context);
			auto table_index = binder->GenerateTableIndex();
			binder->bind_context.AddGenericBinding(table_index, Identifier("input"), names, result->input_types);
			ChunkExpressionBinder expression_binder(*binder, context, *parsed);
			auto bound = expression_binder.Bind(*parsed);
			// the column references of the inputs become references to the columns of the chunk
			bound = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
			    std::move(bound), [&](const BoundColumnRefExpression &ref) -> unique_ptr<Expression> {
				    auto &binding = ref.Binding();
				    if (ref.Depth() != 0 || binding.table_index != table_index) {
					    throw BinderException("the executor expression references a column that is not an input");
				    }
				    return make_uniq<BoundReferenceExpression>(ref.GetReturnType(), binding.column_index.GetIndex());
			    });
			result->expression = std::move(bound);
		};
		// a client binds on one thread at a time, so executors created on the threads of a scan bind in turn
		auto bind_lock =
		    context.GetContext().GetRegisteredState().GetOrCreate<ExpressionExecutorBindLock>(BIND_LOCK_KEY);
		lock_guard<mutex> guard(bind_lock->lock);
		if (context.HasActiveTransaction()) {
			bind();
		} else {
			context.RunFunctionInTransaction(bind);
		}
		if (result->IsAggregate()) {
			auto &aggregate = result->expression->Cast<BoundAggregateExpression>();
			result->executor = make_uniq<ExpressionExecutor>(context);
			vector<LogicalType> argument_types;
			for (auto &child : aggregate.GetChildren()) {
				result->executor->AddExpression(*child);
				argument_types.push_back(child->GetReturnType());
			}
			if (!argument_types.empty()) {
				result->arguments.Initialize(BufferAllocator::Get(context), argument_types);
			}
			result->aggregates.push_back(result->expression->Copy());
			result->ResetAggregate();
		} else {
			result->executor = make_uniq<ExpressionExecutor>(context, *result->expression);
		}
		*executor = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_destroy(duckdb_v2_expression_executor_handle *executor) {
	return WithErrorHandler(nullptr, [&]() {
		if (!executor || !*executor) {
			return;
		}
		delete Convert(*executor);
		*executor = nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_get_kind(duckdb_v2_expression_executor_handle executor,
                                                       DUCKDB_V2_EXPRESSION_EXECUTOR_KIND *kind,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(kind);
	return WithErrorHandler(err, [&]() {
		*kind = Convert(executor)->IsAggregate() ? DUCKDB_V2_EXPRESSION_EXECUTOR_KIND_AGGREGATE
		                                         : DUCKDB_V2_EXPRESSION_EXECUTOR_KIND_SCALAR;
	});
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_get_return_type(duckdb_v2_expression_executor_handle executor,
                                                              duckdb_v2_logical_type_handle *type,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = capiv2::Convert(LogicalType(Convert(executor)->ReturnType())); });
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_execute(duckdb_v2_expression_executor_handle executor,
                                                      duckdb_v2_data_chunk_handle input, duckdb_v2_vector_handle result,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(input);
	DUCKDB_CHECK_ARG(result);
	return WithErrorHandler(err, [&]() {
		auto &exec = *Convert(executor);
		static constexpr const char *NAME = "duckdb_v2_expression_executor_execute";
		if (exec.IsAggregate()) {
			throw InvalidInputException("%s: the executor computes an aggregate, use update and finalize", NAME);
		}
		auto &chunk = *Convert(input);
		auto &target = *Convert(result);
		exec.CheckInput(chunk, NAME);
		exec.CheckResult(target, NAME);
		// a fresh result, so stale validity or data in the target cannot leak into it
		Vector computed(exec.ReturnType(), chunk.size());
		exec.executor->ExecuteExpression(chunk, computed);
		target.Reference(computed);
	});
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_update(duckdb_v2_expression_executor_handle executor,
                                                     duckdb_v2_data_chunk_handle input,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(input);
	return WithErrorHandler(err, [&]() {
		auto &exec = *Convert(executor);
		static constexpr const char *NAME = "duckdb_v2_expression_executor_update";
		if (!exec.IsAggregate()) {
			throw InvalidInputException("%s: the executor computes a scalar expression, use execute", NAME);
		}
		auto &chunk = *Convert(input);
		exec.CheckInput(chunk, NAME);
		const auto count = chunk.size();
		if (count == 0) {
			return;
		}
		auto &state = *exec.state;
		auto &function = state.functions[0];
		Vector *argument_data = nullptr;
		if (exec.arguments.ColumnCount() > 0) {
			exec.arguments.Reset();
			exec.executor->Execute(chunk, exec.arguments);
			argument_data = exec.arguments.data.data();
		}
		AggregateInputData input_data(function, state.bind_data[0].get(), *exec.allocator);
		const auto state_pointer = CastPointerToValue(state.aggregate_data[0].get());
		{
			auto writer = FlatVector::Writer<uintptr_t>(exec.repeated_state, count);
			for (idx_t i = 0; i < count; i++) {
				writer.WriteValue(state_pointer);
			}
		}
		function.GetStateUpdateCallback()(argument_data, input_data, exec.arguments.ColumnCount(), exec.repeated_state,
		                                  count);
	});
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_finalize(duckdb_v2_expression_executor_handle executor,
                                                       duckdb_v2_vector_handle result,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(result);
	return WithErrorHandler(err, [&]() {
		auto &exec = *Convert(executor);
		static constexpr const char *NAME = "duckdb_v2_expression_executor_finalize";
		if (!exec.IsAggregate()) {
			throw InvalidInputException("%s: the executor computes a scalar expression, use execute", NAME);
		}
		auto &target = *Convert(result);
		exec.CheckResult(target, NAME);
		auto &state = *exec.state;
		auto &function = state.functions[0];
		Vector state_vector(Value::POINTER(CastPointerToValue(state.aggregate_data[0].get())), count_t(1));
		Vector computed(exec.ReturnType(), 1);
		AggregateFinalizeInputData input_data(function, state.bind_data[0].get(), *exec.allocator);
		function.GetStateFinalizeCallback()(state_vector, input_data, computed, 1, 0);
		FlatVector::SetSize(computed, count_t(1));
		target.Reference(computed);
		exec.ResetAggregate();
	});
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_create_from_expression(duckdb_v2_factory_handle factory,
                                                                     duckdb_v2_expression_handle expression,
                                                                     const duckdb_v2_logical_type_handle *input_types,
                                                                     idx_t input_count,
                                                                     duckdb_v2_expression_executor_handle *executor,
                                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(expression);
	DUCKDB_CHECK_ARG(executor);
	*executor = nullptr;
	if (input_count > 0) {
		DUCKDB_CHECK_ARG(input_types);
	}
	return WithErrorHandler(err, [&]() {
		static constexpr const char *NAME = "duckdb_v2_expression_executor_create_from_expression";
		auto client = Convert(factory)->TryGetClientContext();
		if (!client) {
			throw InvalidInputException("%s: the factory has no client, use a connection's or a callback's", NAME);
		}
		auto result = make_uniq<CV2ExpressionExecutor>();
		result->context = client->shared_from_this();
		for (idx_t i = 0; i < input_count; i++) {
			if (!input_types[i]) {
				throw InvalidInputException("%s: input type %llu is null", NAME, i);
			}
			auto type_ref = Convert(input_types[i]);
			result->input_types.push_back(*type_ref);
		}
		auto copy = Convert(expression)->Copy();
		for (auto expression_class :
		     {ExpressionClass::BOUND_AGGREGATE, ExpressionClass::BOUND_WINDOW, ExpressionClass::BOUND_SUBQUERY}) {
			ExpressionIterator::VisitExpressionClass(*copy, expression_class, [&](const Expression &node) {
				throw InvalidInputException("%s: only a scalar expression can be evaluated, not %s", NAME,
				                            node.ToString());
			});
		}
		// the column references index the input columns: they become references to the columns of the chunk
		auto check_input = [&](idx_t index, const LogicalType &type) {
			if (index >= result->input_types.size()) {
				throw InvalidInputException("%s: the expression reads column %llu, but there are %llu inputs", NAME,
				                            index, result->input_types.size());
			}
			if (type != result->input_types[index]) {
				throw InvalidInputException("%s: the expression reads column %llu as %s, but the input is %s", NAME,
				                            index, type.ToString(), result->input_types[index].ToString());
			}
		};
		copy = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
		    std::move(copy), [&](const BoundColumnRefExpression &ref) -> unique_ptr<Expression> {
			    const auto index = ref.Binding().column_index.GetIndex();
			    check_input(index, ref.GetReturnType());
			    return make_uniq<BoundReferenceExpression>(ref.GetReturnType(), index);
		    });
		ExpressionIterator::VisitExpression<BoundReferenceExpression>(
		    *copy, [&](const BoundReferenceExpression &ref) { check_input(ref.Index(), ref.GetReturnType()); });
		result->expression = std::move(copy);
		result->executor = make_uniq<ExpressionExecutor>(*client, *result->expression);
		*executor = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_expression_executor_select(duckdb_v2_expression_executor_handle executor,
                                                     duckdb_v2_data_chunk_handle input, const duckdb_v2_sel_t *sel_in,
                                                     idx_t count_in, duckdb_v2_sel_t *sel_out, idx_t *count_out,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(executor);
	DUCKDB_CHECK_ARG(input);
	DUCKDB_CHECK_ARG(count_out);
	if (count_in > 0) {
		DUCKDB_CHECK_ARG(sel_out);
	}
	return WithErrorHandler(err, [&]() {
		auto &exec = *Convert(executor);
		static constexpr const char *NAME = "duckdb_v2_expression_executor_select";
		if (exec.IsAggregate()) {
			throw InvalidInputException("%s: the executor computes an aggregate", NAME);
		}
		if (exec.ReturnType().id() != LogicalTypeId::BOOLEAN) {
			throw InvalidInputException("%s: the expression returns %s, not BOOLEAN", NAME,
			                            exec.ReturnType().ToString());
		}
		auto &chunk = *Convert(input);
		exec.CheckInput(chunk, NAME);
		if (!exec.referenced_known) {
			ExpressionIterator::VisitExpression<BoundReferenceExpression>(
			    *exec.expression, [&](const BoundReferenceExpression &ref) {
				    if (std::find(exec.referenced.begin(), exec.referenced.end(), ref.Index()) ==
				        exec.referenced.end()) {
					    exec.referenced.push_back(ref.Index());
				    }
			    });
			exec.referenced_known = true;
		}
		// the rows are those of the columns the expression reads: the other columns need not be filled in yet
		idx_t rows = 0;
		if (exec.referenced.empty()) {
			rows = chunk.size();
		} else {
			rows = chunk.data[exec.referenced[0]].size();
			for (auto column : exec.referenced) {
				if (chunk.data[column].size() != rows) {
					throw InvalidInputException("%s: column %llu of the chunk has %llu rows, column %llu %llu", NAME,
					                            column, chunk.data[column].size(), exec.referenced[0], rows);
				}
			}
		}
		if (count_in > rows) {
			throw InvalidInputException("%s: %llu rows to evaluate, but the chunk has %llu", NAME, count_in, rows);
		}
		*count_out = 0;
		if (count_in == 0) {
			return;
		}
		if (sel_in) {
			// a strictly increasing selection is within the rows if its last row is
			sel_t not_increasing = 0;
			for (idx_t i = 1; i < count_in; i++) {
				not_increasing |= static_cast<sel_t>(sel_in[i] <= sel_in[i - 1]);
			}
			if (not_increasing || sel_in[count_in - 1] >= rows) {
				for (idx_t i = 0; i < count_in; i++) {
					if (sel_in[i] >= rows) {
						throw InvalidInputException(
						    "%s: row %llu of the selection is %llu, but the chunk has %llu rows", NAME, i,
						    static_cast<idx_t>(sel_in[i]), rows);
					}
					if (i > 0 && sel_in[i] <= sel_in[i - 1]) {
						throw InvalidInputException("%s: the selection is not increasing at row %llu", NAME, i);
					}
				}
			}
		}
		// a subset of the rows is evaluated through a selection, as the engine would otherwise resize the inputs
		const bool subset = sel_in || count_in < rows;
		auto &current = exec.select_rows;
		auto fill_current = [&]() {
			if (!current.IsSet() || current.Capacity() < count_in) {
				current.Initialize(MaxValue<idx_t>(count_in, STANDARD_VECTOR_SIZE));
			}
			if (sel_in) {
				std::memcpy(current.data(), sel_in, count_in * sizeof(sel_t));
				return;
			}
			for (idx_t i = 0; i < count_in; i++) {
				current.set_index(i, i);
			}
		};
		bool current_filled = false;
		if (!exec.dictionary_filter_known) {
			exec.dictionary_filter_known = true;
			if (exec.referenced.size() == 1) {
				// the filter reads its column as column 0
				auto filter = exec.expression->Copy();
				ExpressionIterator::VisitExpressionMutable<BoundReferenceExpression>(
				    filter,
				    [&](BoundReferenceExpression &ref, unique_ptr<Expression> &child) { child = ref.WithIndex(0); });
				exec.dictionary_filter_expression = std::move(filter);
				exec.dictionary_filter =
				    make_uniq<ExpressionFilterState>(exec.context->GetContext(), *exec.dictionary_filter_expression);
			}
		}
		if (exec.dictionary_filter) {
			auto &column = chunk.data[exec.referenced[0]];
			// the filter caches which dictionary values pass, under the conditions of the storage scans
			SelectionVector filtered;
			if (sel_in && sel_in == sel_out) {
				// the filter reads the rows and writes the passing ones to a buffer of its own
				filtered.Initialize(sel_out, count_in);
			} else if (subset) {
				fill_current();
				current_filled = true;
				filtered.Initialize(current);
			}
			idx_t count = count_in;
			if (exec.dictionary_filter->TryFilterDictionary(filtered, column, count)) {
				if (!filtered.IsSet()) {
					for (idx_t i = 0; i < count; i++) {
						sel_out[i] = static_cast<duckdb_v2_sel_t>(i);
					}
				} else if (filtered.data() != sel_out) {
					std::memcpy(sel_out, filtered.data(), count * sizeof(sel_t));
				}
				*count_out = count;
				return;
			}
		}
		// evaluated on the input's columns with the row count of those the expression reads
		auto &view = exec.select_view;
		if (!exec.select_view_ready) {
			view.InitializeEmpty(exec.input_types);
			exec.select_empty.InitializeEmpty(exec.input_types);
			exec.select_view_ready = true;
		}
		// only the columns the expression reads are referenced: the others stay empty
		struct ViewRelease {
			CV2ExpressionExecutor &exec;
			~ViewRelease() {
				for (auto column : exec.referenced) {
					exec.select_view.data[column].Reference(exec.select_empty.data[column]);
				}
			}
		} release {exec};
		for (auto column : exec.referenced) {
			auto &source = chunk.data[column];
			if (subset && source.GetVectorType() == VectorType::CONSTANT_VECTOR) {
				// a constant shares its size with the input: evaluate a copy of its value
				view.data[column].Reference(source.GetValue(0), count_t(rows));
			} else {
				view.data[column].Reference(source);
			}
		}
		view.SetCardinality(rows);
		// the rows to evaluate are in their own buffer, so the selected rows are written to sel_out directly
		if (subset && !current_filled) {
			fill_current();
		}
		SelectionVector selected(sel_out, count_in);
		const auto count = exec.executor->SelectExpression(view, selected, subset ? &current : nullptr, count_in);
		if (selected.data() != sel_out) {
			std::memcpy(sel_out, selected.data(), count * sizeof(sel_t));
		}
		*count_out = count;
	});
}
