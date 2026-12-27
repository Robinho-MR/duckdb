#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_data_source_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/common/multi_file/base_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_data.hpp"
#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_states.hpp"
#include "duckdb/main/capi/capi_function_signature.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/common/multi_file/table_function_multi_file_list.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

namespace duckdb::capiv2 {

class CV2TableFunctionInfo;

//! The bind data of a bound call site: what the data source it scans with needs, and what is only known to the call.
//! It also carries a borrowed pointer back to the function info, which the registered function owns and which outlives
//! every call site bound against it.
class CV2TableFunctionData final : public CV2DataSourceBindData {
public:
	optional_ptr<const CV2TableFunctionInfo> info;

	// The estimate a bind callback may set via table_function_bind_set_cardinality. The filter pushdown of a function
	// that lists the files of a reader replaces it on the bind data of the file list, which it receives as const and
	// which the list copies right after
	mutable idx_t cardinality = 0;
	mutable bool cardinality_is_exact = false;
	mutable bool cardinality_set = false;

	vector<Identifier> column_names;

	//! The table this is a scan of, if it is the scan of a catalog table
	optional_ptr<TableCatalogEntry> table;

	//! For a function with an operator: whether the operator receives its input from a child of the plan, rather than
	//! once from the constant arguments of the call
	bool streaming_input = false;
	//! Whether the filter pushdown callback accepted filters, which then live only in the bind data
	bool accepted_filters = false;
	//! For a function with a serialize callback: the arguments of the call, and the transaction and the query the
	//! call or scan was bound in
	vector<Value> call_parameters;
	named_argument_map_t call_named_parameters;
	transaction_t bound_transaction = 0;
	idx_t bound_query = 0;
	optional<reference<DatabaseInstance>> bound_database;

	auto Copy() const -> unique_ptr<FunctionData> override {
		auto copy = make_uniq<CV2TableFunctionData>();
		CopyTo(*copy);
		copy->info = info;
		copy->table = table;
		copy->cardinality = cardinality;
		copy->cardinality_is_exact = cardinality_is_exact;
		copy->cardinality_set = cardinality_set;
		copy->column_names = column_names;
		copy->streaming_input = streaming_input;
		copy->accepted_filters = accepted_filters;
		copy->call_parameters = call_parameters;
		copy->call_named_parameters = call_named_parameters;
		copy->bound_transaction = bound_transaction;
		copy->bound_query = bound_query;
		copy->bound_database = bound_database;
		return std::move(copy);
	}
	auto Equals(const FunctionData &other) const -> bool override {
		return table == other.Cast<CV2TableFunctionData>().table && CV2DataSourceBindData::Equals(other);
	}
	//! A function of the C API is bound from its call only, unless it scans a catalog table or took over filters
	auto IsIdentifiedByCall() const -> bool override {
		return !accepted_filters && !table;
	}
	//! The scan of a catalog table is bound for every execution: its bind data may refer to its transaction
	auto SupportStatementCache() const -> bool override {
		return !table;
	}
};

class CV2TableBindInfo {
public:
	//! The columns of the input of the function's operator
	optional_ptr<const vector<LogicalType>> in_input_types;
	optional_ptr<const vector<Identifier>> in_input_names;
	optional_ptr<const vector<LogicalType>> in_expected_types;
	optional_ptr<const vector<Identifier>> in_expected_names;
	optional_ptr<ClientContext> in_context;
	optional_ptr<Binder> in_binder;

	vector<LogicalType> out_column_types;
	vector<Identifier> out_column_names;
	idx_t out_cardinality = 0;
	bool out_cardinality_is_exact = false;
	bool out_cardinality_set = false;
	OrderPreservationType out_order_preservation = OrderPreservationType::INSERTION_ORDER;
	optional<StatementReturnType> out_statement_result;

	//! For a function in reader mode: the reader, and the options the callback sets for it
	optional_ptr<const TableFunction> in_reader;
	named_argument_map_t out_reader_options;
	optional<bool> out_late_materialization;
	//! For a copy of a call: the state the serialize callback reported for the original
	optional_ptr<const Value> in_serialized_state;
};

static auto Convert(duckdb_v2_table_function_bind_info_handle info) -> CV2TableBindInfo * {
	return reinterpret_cast<CV2TableBindInfo *>(info);
}
static auto Convert(CV2TableBindInfo *info) -> duckdb_v2_table_function_bind_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_bind_info_handle>(info);
}

class CV2TableStatsInfo {
public:
	explicit CV2TableStatsInfo(BaseStatistics &result) : result_stats(CV2Stats::Writable(result)) {
	}

	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	idx_t in_column_index = 0;

	CV2Stats result_stats;
};

static auto Convert(duckdb_v2_table_function_stats_info_handle info) -> CV2TableStatsInfo * {
	return reinterpret_cast<CV2TableStatsInfo *>(info);
}
static auto Convert(CV2TableStatsInfo *info) -> duckdb_v2_table_function_stats_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_stats_info_handle>(info);
}

static_assert(static_cast<int>(OrderPreservationType::NO_ORDER) == DUCKDB_V2_ORDER_PRESERVATION_NO_ORDER,
              "OrderPreservationType::NO_ORDER mismatch");
static_assert(static_cast<int>(OrderPreservationType::INSERTION_ORDER) == DUCKDB_V2_ORDER_PRESERVATION_INSERTION_ORDER,
              "OrderPreservationType::INSERTION_ORDER mismatch");
static_assert(static_cast<int>(OrderPreservationType::FIXED_ORDER) == DUCKDB_V2_ORDER_PRESERVATION_FIXED_ORDER,
              "OrderPreservationType::FIXED_ORDER mismatch");

auto CV2ConvertOrderPreservation(DUCKDB_V2_ORDER_PRESERVATION value) -> OrderPreservationType {
	if (static_cast<uint32_t>(value) > DUCKDB_V2_ORDER_PRESERVATION_FIXED_ORDER) {
		throw duckdb::InvalidInputException("Invalid order preservation value");
	}
	return static_cast<OrderPreservationType>(value);
}

class CV2TableFunctionInfo : public TableFunctionInfo {
public:
	duckdb_v2_table_function_bind_callback_fn bind_cb = nullptr;
	duckdb_v2_table_function_bind_replace_callback_fn bind_replace_cb = nullptr;
	duckdb_v2_table_function_stats_callback_fn stats_cb = nullptr;
	duckdb_v2_table_function_get_bind_info_callback_fn get_bind_info_cb = nullptr;
	duckdb_v2_table_function_to_string_callback_fn to_string_cb = nullptr;
	duckdb_v2_table_function_serialize_callback_fn serialize_cb = nullptr;
	duckdb_v2_table_function_partitioning_callback_fn partitioning_cb = nullptr;
	shared_ptr<CV2UserData> user_data = nullptr;
	//! Whether the function can produce the file_row_number virtual column
	bool file_row_number = false;
	//! How the scan runs, as decided at plan time
	CV2ScanOptions scan;
	//! The data source the function scans with. The bind data of a call refers to it, which the function outlives.
	CV2DataSourceInfo source;
	//! The operator producing the rows of a table in-out function
	shared_ptr<const CV2OperatorInfo> op;
	//! Whether the operator's input is a table argument, rather than the positional arguments
	bool table_input = false;
	//! For a function in reader mode: the multi-file reader it lists the files of, and the type of the column the
	//! data source produces the files in
	Identifier reader_name;
	LogicalType file_type;

	Identifier name;
};

//! What the "get bind info" callback describes a bound call with
class CV2TableGetBindInfoInfo {
public:
	explicit CV2TableGetBindInfoInfo(const CV2TableFunctionData &bind_data_p) : bind_data(bind_data_p) {
	}

	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	//! The bound call - its result columns are the columns identifiers are attached to
	const CV2TableFunctionData &bind_data;

	//! What the callback reports
	BindInfo out_bind_info {ScanType::EXTERNAL};
};

static auto Convert(duckdb_v2_table_function_get_bind_info_info_handle info) -> CV2TableGetBindInfoInfo * {
	return reinterpret_cast<CV2TableGetBindInfoInfo *>(info);
}
static auto Convert(CV2TableGetBindInfoInfo *info) -> duckdb_v2_table_function_get_bind_info_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_get_bind_info_info_handle>(info);
}

//! Asks the function to describe a bound call: e.g. the identifiers of its columns
static auto CV2TableGetBindInfo(TableFunctionGetBindInfoInput &input) -> BindInfo {
	if (!input.bind_data) {
		return BindInfo(ScanType::EXTERNAL);
	}
	const auto &bind_data = input.bind_data->Cast<CV2TableFunctionData>();
	const auto &info = *bind_data.info;

	CV2TableGetBindInfoInfo args(bind_data);
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(input.context);
	info.get_bind_info_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	return std::move(args.out_bind_info);
}

//! What the "to string" callback describes a bound call with in a query plan
class CV2TableToStringInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	InsertionOrderPreservingMap<string> out_entries;
};

static auto Convert(duckdb_v2_table_function_to_string_info_handle info) -> CV2TableToStringInfo * {
	return reinterpret_cast<CV2TableToStringInfo *>(info);
}
static auto Convert(CV2TableToStringInfo *info) -> duckdb_v2_table_function_to_string_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_to_string_info_handle>(info);
}

static auto CV2TableToString(TableFunctionToStringInput &input) -> InsertionOrderPreservingMap<string> {
	if (!input.bind_data) {
		return InsertionOrderPreservingMap<string>();
	}
	const auto &bind_data = input.bind_data->Cast<CV2TableFunctionData>();
	const auto &info = *bind_data.info;

	CV2TableToStringInfo args;
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.to_string_cb(Convert(&args), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	return std::move(args.out_entries);
}

//! A copy of a call or scan is bound in the transaction and the query of the original only
static auto CV2RecordBinding(ClientContext &context, CV2TableFunctionData &data) -> void {
	data.bound_transaction = MetaTransaction::Get(context).global_transaction_id;
	data.bound_query = context.transaction.GetActiveQuery();
	data.bound_database = *context.db;
}

//! Runs the bind callback for a call site, and takes over what it set. In reader mode, args.in_reader is the reader
static auto CV2RunTableBind(ClientContext &context, TableFunctionBindInput &input, const CV2TableFunctionInfo &info,
                            CV2TableBindInfo &args) -> unique_ptr<CV2TableFunctionData> {
	// the binder places every argument in its signature slot, defaults included, so the call reads them as-is
	CV2ConstantBindInfo bind_info(input.table_function, input.table_function.GetSignature(),
	                              info.user_data ? info.user_data->GetData() : nullptr, input.inputs,
	                              input.named_parameters);
	args.in_input_types = &input.input_table_types;
	args.in_input_names = &input.input_table_names;
	args.in_expected_types = input.expected_types.get();
	args.in_expected_names = input.expected_names.get();
	args.in_context = &context;
	args.in_binder = input.binder;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.bind_cb(Convert(&bind_info), Convert(&args), Convert(&callback_context), &err_ptr);

	// Take ownership of whatever the callback set before reporting an error, so it is destroyed either way.
	auto result = make_uniq<CV2TableFunctionData>();
	result->info = &info;
	result->source = &info.source;
	result->scan = &info.scan;
	result->handle = std::move(bind_info.out_bind_data);
	result->cardinality = args.out_cardinality;
	result->cardinality_is_exact = args.out_cardinality_is_exact;
	result->cardinality_set = args.out_cardinality_set;
	// Without a child plan, the scan hands the operator the constant arguments as its only input. A child plan's
	// columns arrive as input columns without parameters, also when a deserialized plan binds without the child plan.
	result->streaming_input =
	    input.input_plan ? bool(*input.input_plan) : input.inputs.empty() && !input.input_table_types.empty();
	if (info.serialize_cb) {
		result->call_parameters = input.inputs;
		result->call_named_parameters = input.named_parameters;
		CV2RecordBinding(context, *result);
	}

	if (err.HasError()) {
		err.ThrowAsException();
	}
	return result;
}

//! Binds a call, or the copy of one with the state the serialize callback reported for the original
static auto CV2TableBindWithState(ClientContext &context, TableFunctionBindInput &input,
                                  vector<LogicalType> &return_types, vector<Identifier> &names,
                                  optional_ptr<const Value> state) -> unique_ptr<FunctionData> {
	const auto &info = input.info->Cast<CV2TableFunctionInfo>();
	CV2TableBindInfo args = {};
	args.in_serialized_state = state;
	auto result = CV2RunTableBind(context, input, info, args);

	if (args.out_column_types.empty()) {
		throw InvalidInputException("The bind callback of table function %s did not declare any result columns.",
		                            input.table_function.GetName());
	}

	// The binder hands each call site its own copy of the function, so this does not leak into other calls.
	input.table_function.order_preservation_type = args.out_order_preservation;
	if (args.out_statement_result) {
		input.table_function.call_return_type = *args.out_statement_result;
	}

	result->column_types = args.out_column_types;
	result->column_names = args.out_column_names;
	return_types = std::move(args.out_column_types);
	names = std::move(args.out_column_names);
	return std::move(result);
}

static auto CV2TableBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                         vector<Identifier> &names) -> unique_ptr<FunctionData> {
	return CV2TableBindWithState(context, input, return_types, names, nullptr);
}

//! What a bind replace callback replaces the call with
class CV2TableBindReplaceInfo {
public:
	optional<string> query;
};

static auto Convert(duckdb_v2_table_function_bind_replace_info_handle info) -> CV2TableBindReplaceInfo * {
	return reinterpret_cast<CV2TableBindReplaceInfo *>(info);
}
static auto Convert(CV2TableBindReplaceInfo *info) -> duckdb_v2_table_function_bind_replace_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_bind_replace_info_handle>(info);
}

static auto CV2TableBindReplace(ClientContext &context, TableFunctionBindInput &input) -> unique_ptr<TableRef> {
	const auto &info = input.info->Cast<CV2TableFunctionInfo>();
	D_ASSERT(info.bind_replace_cb);

	CV2ConstantBindInfo bind_info(input.table_function, input.table_function.GetSignature(),
	                              info.user_data ? info.user_data->GetData() : nullptr, input.inputs,
	                              input.named_parameters);
	CV2TableBindReplaceInfo args;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.bind_replace_cb(Convert(&bind_info), Convert(&args), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (bind_info.out_bind_data) {
		throw InvalidInputException("The bind replace callback of table function %s cannot set bind data.",
		                            input.table_function.GetName());
	}
	if (!args.query) {
		return nullptr;
	}
	Parser parser(context);
	parser.ParseQuery(*args.query);
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw InvalidInputException("The query replacing a call of table function %s must be a single SELECT statement",
		                            input.table_function.GetName());
	}
	return make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0])));
}

//----------------------------------------------------------------------------------------------------------------------
// Operators
//----------------------------------------------------------------------------------------------------------------------
class CV2OperatorGlobalState final : public GlobalTableFunctionState {
public:
	auto MaxThreads() const -> idx_t override {
		return max_threads;
	}

	CV2UserData handle;
	idx_t max_threads = GlobalTableFunctionState::MAX_THREADS;
};

class CV2OperatorLocalState final : public LocalTableFunctionState {
public:
	CV2UserData handle;
	//! Whether the operator is done with the constant arguments the scan keeps handing it
	bool arguments_consumed = false;
	//! Whether the operator reported that it is finished along with its last rows
	bool finished = false;
	//! Written into when the engine requests no columns, as the operator produces its rows through its first column
	unique_ptr<DataChunk> row_chunk;
};

static auto CV2OperatorOf(const CV2TableFunctionData &bind_data) -> const CV2OperatorInfo & {
	D_ASSERT(bind_data.info && bind_data.info->op);
	return *bind_data.info->op;
}

static auto CV2OperatorProgress(ClientContext &context, const FunctionData *bind_data,
                                const GlobalTableFunctionState *global_state) -> double {
	void *state = global_state ? global_state->Cast<CV2OperatorGlobalState>().handle.GetData() : nullptr;
	return CV2DataSourceReportProgress(context, bind_data->Cast<CV2DataSourceBindData>(), state);
}

static auto CV2OperatorInitGlobal(ClientContext &context, TableFunctionInitInput &input)
    -> unique_ptr<GlobalTableFunctionState> {
	const auto &bind_data = input.bind_data->Cast<CV2TableFunctionData>();
	const auto &op = CV2OperatorOf(bind_data);

	auto result = make_uniq<CV2OperatorGlobalState>();
	if (!bind_data.streaming_input) {
		// every thread of the scan would be handed the same arguments
		result->max_threads = 1;
	}
	if (!op.init_global_cb) {
		return std::move(result);
	}

	CV2OperatorInitGlobalInfo args = {};
	args.in_user_data = op.GetUserData();
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	op.init_global_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (args.out_global_state.ptr) {
		result->handle =
		    CV2UserData(args.out_global_state.ptr, args.out_global_state.destroy, args.out_global_state.equals);
	}
	if (args.out_max_threads.IsValid() && bind_data.streaming_input) {
		result->max_threads = args.out_max_threads.GetIndex();
	}

	// Throw after taking ownership of the state, so that it is destroyed even if we error.
	if (err.HasError()) {
		err.ThrowAsException();
	}
	return std::move(result);
}

static auto CV2OperatorInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                 GlobalTableFunctionState *global_state) -> unique_ptr<LocalTableFunctionState> {
	const auto &bind_data = input.bind_data->Cast<CV2TableFunctionData>();
	const auto &op = CV2OperatorOf(bind_data);

	auto result = make_uniq<CV2OperatorLocalState>();
	if (!op.init_local_cb) {
		return std::move(result);
	}

	CV2OperatorInitLocalInfo args = {};
	args.in_user_data = op.GetUserData();
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;
	if (global_state) {
		args.in_global_state = global_state->Cast<CV2OperatorGlobalState>().handle.GetData();
	}

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context.client);
	op.init_local_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (args.out_local_state.ptr) {
		result->handle =
		    CV2UserData(args.out_local_state.ptr, args.out_local_state.destroy, args.out_local_state.equals);
	}

	// Throw after taking ownership of the state, so that it is destroyed even if we error.
	if (err.HasError()) {
		err.ThrowAsException();
	}
	return std::move(result);
}

//! The chunk the operator writes into: the output chunk, or the local row chunk when the engine requests no columns
static auto CV2OperatorTarget(ClientContext &context, const CV2TableFunctionData &bind_data,
                              CV2OperatorLocalState &local_state, DataChunk &output) -> DataChunk & {
	if (output.ColumnCount() > 0) {
		return output;
	}
	if (!local_state.row_chunk) {
		local_state.row_chunk = make_uniq<DataChunk>();
		local_state.row_chunk->Initialize(context, {bind_data.column_types[0]});
	}
	local_state.row_chunk->Reset();
	return *local_state.row_chunk;
}

//! Takes the row count of what the operator wrote from its first vector, as the exec callback does
static auto CV2OperatorSetCardinality(const CV2TableFunctionData &bind_data, DataChunk &target, DataChunk &output)
    -> void {
	auto row_count = target.data[0].size();
	if (row_count > target.GetCapacity()) {
		throw InvalidInputException("The operator of table function %s produced %llu rows, more than the %llu rows "
		                            "an output chunk holds.",
		                            bind_data.info->name, row_count, target.GetCapacity());
	}
	if (output.ColumnCount() == 0) {
		output.SetCardinalityUnsafe(row_count);
		return;
	}
	output.SetChildCardinality(row_count);
}

static auto CV2OperatorCallExecute(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                                   DataChunk &output) -> OperatorResultType {
	const auto &bind_data = data.bind_data->Cast<CV2TableFunctionData>();
	const auto &op = CV2OperatorOf(bind_data);
	auto &local_state = data.local_state->Cast<CV2OperatorLocalState>();

	CV2OperatorExecuteInfo args = {};
	args.in_user_data = op.GetUserData();
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;
	if (data.global_state) {
		args.in_global_state = data.global_state->Cast<CV2OperatorGlobalState>().handle.GetData();
	}
	args.in_local_state = local_state.handle.GetData();
	auto &target = CV2OperatorTarget(context.client, bind_data, local_state, output);
	args.input = &input;
	args.output = &target;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context.client);
	op.execute_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
	CV2OperatorSetCardinality(bind_data, target, output);
	return args.out_result;
}

//! Runs the operator for the in-out function. Called with constant arguments, the table scan hands the operator the
//! same input chunk until it produces no rows, so the operator only sees it until it is done with it.
static auto CV2OperatorExecute(ExecutionContext &context, TableFunctionInput &data, DataChunk &input, DataChunk &output)
    -> OperatorResultType {
	const auto &bind_data = data.bind_data->Cast<CV2TableFunctionData>();
	auto &local_state = data.local_state->Cast<CV2OperatorLocalState>();
	if (bind_data.streaming_input) {
		if (local_state.finished) {
			return OperatorResultType::FINISHED;
		}
		auto result = CV2OperatorCallExecute(context, data, input, output);
		if (result == OperatorResultType::FINISHED && output.size() > 0) {
			// the engine drops the output of an operator that reports it is finished
			local_state.finished = true;
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
		return result;
	}
	if (input.ColumnCount() == 0) {
		// a call without arguments is a single row without columns
		input.SetCardinalityUnsafe(1);
	}
	while (!local_state.arguments_consumed) {
		output.Reset();
		auto result = CV2OperatorCallExecute(context, data, input, output);
		if (result != OperatorResultType::HAVE_MORE_OUTPUT) {
			local_state.arguments_consumed = true;
		}
		if (output.size() > 0) {
			break;
		}
		context.client.FastInterruptCheck();
	}
	return local_state.arguments_consumed ? OperatorResultType::FINISHED : OperatorResultType::HAVE_MORE_OUTPUT;
}

static auto CV2OperatorFinalize(ExecutionContext &context, TableFunctionInput &data, DataChunk &output)
    -> OperatorFinalizeResultType {
	const auto &bind_data = data.bind_data->Cast<CV2TableFunctionData>();
	const auto &op = CV2OperatorOf(bind_data);
	auto &local_state = data.local_state->Cast<CV2OperatorLocalState>();

	CV2OperatorFinalizeInfo args = {};
	args.in_user_data = op.GetUserData();
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;
	if (data.global_state) {
		args.in_global_state = data.global_state->Cast<CV2OperatorGlobalState>().handle.GetData();
	}
	args.in_local_state = local_state.handle.GetData();
	auto &target = CV2OperatorTarget(context.client, bind_data, local_state, output);
	args.output = &target;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context.client);
	op.finalize_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
	CV2OperatorSetCardinality(bind_data, target, output);
	return args.out_have_more_output ? OperatorFinalizeResultType::HAVE_MORE_OUTPUT
	                                 : OperatorFinalizeResultType::FINISHED;
}

//! An exact estimate also pins the maximum; otherwise only the estimate is known.
static auto CV2TableMakeStatistics(idx_t cardinality, bool is_exact) -> unique_ptr<NodeStatistics> {
	if (is_exact) {
		return make_uniq<NodeStatistics>(cardinality, cardinality);
	}
	return make_uniq<NodeStatistics>(cardinality);
}

static auto CV2TableCardinality(ClientContext &context, const FunctionData *bind_data) -> unique_ptr<NodeStatistics> {
	const auto &data = bind_data->Cast<CV2TableFunctionData>();
	if (!data.cardinality_set) {
		// No estimate at all: the optimizer falls back on its own defaults.
		return nullptr;
	}
	return CV2TableMakeStatistics(data.cardinality, data.cardinality_is_exact);
}

static auto CV2TableStats(ClientContext &context, TableFunctionGetStatisticsInput &input)
    -> unique_ptr<BaseStatistics> {
	const auto &data = input.bind_data->Cast<CV2TableFunctionData>();
	const auto &info = *data.info;

	// The callback only describes whole declared columns, not virtual columns or fields extracted from a column
	const auto &column_index = input.column_index;
	if (!column_index.HasPrimaryIndex() || column_index.HasChildren() || column_index.IsVirtualColumn() ||
	    column_index.GetPrimaryIndex() >= data.column_types.size()) {
		return nullptr;
	}

	auto result = BaseStatistics::CreateUnknown(data.column_types[column_index.GetPrimaryIndex()]);
	CV2TableStatsInfo args(result);
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = data.handle ? data.handle->GetData() : nullptr;
	args.in_column_index = column_index.GetPrimaryIndex();

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.stats_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	return result.ToUnique();
}

class CV2TablePartitioningInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	const vector<column_t> *in_partition_ids = nullptr;

	// Not calling the setter is not a caller error: it means "not partitioned", the conservative default.
	TablePartitionInfo out_partition_info = TablePartitionInfo::NOT_PARTITIONED;
};

static auto Convert(duckdb_v2_table_function_partitioning_info_handle info) -> CV2TablePartitioningInfo * {
	return reinterpret_cast<CV2TablePartitioningInfo *>(info);
}
static auto Convert(CV2TablePartitioningInfo *info) -> duckdb_v2_table_function_partitioning_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_partitioning_info_handle>(info);
}

static_assert(static_cast<int>(TablePartitionInfo::NOT_PARTITIONED) == DUCKDB_V2_TABLE_PARTITION_INFO_NOT_PARTITIONED,
              "TablePartitionInfo::NOT_PARTITIONED mismatch");
static_assert(static_cast<int>(TablePartitionInfo::SINGLE_VALUE_PARTITIONS) ==
                  DUCKDB_V2_TABLE_PARTITION_INFO_SINGLE_VALUE_PARTITIONS,
              "TablePartitionInfo::SINGLE_VALUE_PARTITIONS mismatch");
static_assert(static_cast<int>(TablePartitionInfo::OVERLAPPING_PARTITIONS) ==
                  DUCKDB_V2_TABLE_PARTITION_INFO_OVERLAPPING_PARTITIONS,
              "TablePartitionInfo::OVERLAPPING_PARTITIONS mismatch");
static_assert(static_cast<int>(TablePartitionInfo::DISJOINT_PARTITIONS) ==
                  DUCKDB_V2_TABLE_PARTITION_INFO_DISJOINT_PARTITIONS,
              "TablePartitionInfo::DISJOINT_PARTITIONS mismatch");

static auto CV2ConvertPartitionInfo(DUCKDB_V2_TABLE_PARTITION_INFO value) -> TablePartitionInfo {
	if (static_cast<uint32_t>(value) > DUCKDB_V2_TABLE_PARTITION_INFO_DISJOINT_PARTITIONS) {
		throw duckdb::InvalidInputException(
		    "Invalid value in duckdb_v2_table_function_partitioning_set_partition_info");
	}
	return static_cast<TablePartitionInfo>(value);
}

//! Marks a scan whose accepted filters live only in its bind data: a scan bound again from the call would lose them,
//! so the plan cannot be serialized, copied or exported as SQL. A function with a serialize callback keeps them in the
//! state it reports instead
class CV2AcceptedFiltersInfo final : public TableFunctionInfo {};

//! The optimizer hands over the predicates it would otherwise evaluate above the scan; whatever the callback accepts
//! is removed from the list, and the engine keeps applying the rest itself.
static auto CV2TableFilterPushdown(ClientContext &context, LogicalGet &get,
                                   optional_ptr<const FunctionData> bind_data_p,
                                   vector<unique_ptr<Expression>> &filters) -> void {
	if (filters.empty()) {
		return;
	}
	const auto &bind_data = bind_data_p->Cast<CV2TableFunctionData>();
	const auto &info = *bind_data.info;

	CV2TableFilterPushdownInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;
	args.in_filters = &filters;
	// a function that lists the files of a reader sees the columns of the reader's scan, virtual columns as they are
	const bool lists_files = get.bind_data.get() != bind_data_p.get();
	for (auto &column : get.GetColumnIds()) {
		auto index = column.GetPrimaryIndex();
		args.in_column_ids.push_back(lists_files ? index : CV2ScanColumnIndex(index, nullptr));
	}
	args.out_handled.resize(filters.size(), false);

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.scan.filter_pushdown_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	if (args.out_cardinality_set) {
		auto &target = lists_files ? bind_data : get.bind_data.write().Cast<CV2TableFunctionData>();
		target.cardinality = args.out_cardinality;
		target.cardinality_is_exact = args.out_cardinality_is_exact;
		target.cardinality_set = true;
	}
	if (lists_files) {
		// the files the callback leaves may still hold rows a filter rejects: the reader applies every filter
		return;
	}
	vector<unique_ptr<Expression>> remaining;
	for (idx_t i = 0; i < filters.size(); i++) {
		if (!args.out_handled[i]) {
			remaining.push_back(std::move(filters[i]));
		}
	}
	if (remaining.size() < filters.size()) {
		get.bind_data.write().Cast<CV2TableFunctionData>().accepted_filters = true;
		if (!get.bind_info && !info.serialize_cb) {
			get.bind_info = make_shared_ptr<CV2AcceptedFiltersInfo>();
		}
	}
	filters = std::move(remaining);
}

//! Runs at plan time and must be deterministic: the optimizer may call it for a plan shape it later discards.
static auto CV2TableGetPartitionInfo(ClientContext &context, TableFunctionPartitionInput &input) -> TablePartitionInfo {
	const auto &bind_data = input.bind_data->Cast<CV2TableFunctionData>();
	const auto &info = *bind_data.info;

	CV2TablePartitioningInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;
	args.in_partition_ids = &input.partition_ids;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.partitioning_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	return args.out_partition_info;
}

//! Registered only for functions that declared virtual columns, which is all there is to know
template <bool FILE_ROW_NUMBER, bool EMPTY>
static auto CV2TableGetVirtualColumns(ClientContext &, optional_ptr<FunctionData>) -> virtual_column_map_t {
	virtual_column_map_t result;
	if (FILE_ROW_NUMBER) {
		result.insert(make_pair(MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER,
		                        TableColumn("file_row_number", LogicalType::BIGINT)));
	}
	if (EMPTY) {
		result.insert(make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN)));
	}
	return result;
}

//----------------------------------------------------------------------------------------------------------------------
// Reader mode
//----------------------------------------------------------------------------------------------------------------------
//! The function info of a function in reader mode: the function listing the files, and the reader reading them
class CV2ReaderInfo final : public TableFunctionInfo {
public:
	//! Runs the callbacks of the C API function, which produces the files in its only column
	TableFunction list_function;
	LogicalType file_type;
	//! The reader as it is registered, with its own bind and function info
	TableFunction reader;
};

//! The overload of a multi-file reader that binds a scan of the files it is given
static auto CV2SelectReader(unique_ptr<TableFunctionSet> overloads, const Identifier &name) -> TableFunction {
	if (!overloads) {
		throw InvalidInputException("Table function %s to read the files with does not exist.", name);
	}
	for (auto &function : overloads->functions) {
		if (function->binds_file_list && function->bind) {
			return *function;
		}
	}
	throw InvalidInputException("Table function %s is not a multi-file reader: it cannot read a list of files.", name);
}

auto CV2SetReaderOption(const TableFunction &reader, named_argument_map_t &options, const string &name,
                        const Value &value) -> void {
	auto &signature = reader.GetSignature();
	Identifier option_name(name);
	LogicalType type = LogicalType::ANY;
	auto index = signature.GetParameterIndexByName(option_name);
	auto typed_kwargs = signature.GetTypedKwargs();
	if (index.IsValid() && signature.GetParameter(index.GetIndex()).GetKind() == FunctionParameterKind::KEYWORD_ONLY) {
		type = signature.GetParameter(index.GetIndex()).GetType();
	} else if (typed_kwargs && typed_kwargs->Find(option_name)) {
		auto &option = *typed_kwargs->Find(option_name);
		option_name = option.name;
		type = option.type;
	} else if (signature.GetKwargs() && !typed_kwargs) {
		// untyped **kwargs take any option; typed ones only those they declare
		type = signature.GetKwargs()->GetType();
	} else {
		throw InvalidInputException("Multi-file reader %s has no option %s.", reader.name, name);
	}
	options[option_name] = type.id() == LogicalTypeId::ANY ? value : value.DefaultCastAs(type);
}

static auto CV2ReaderBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                          vector<Identifier> &names) -> unique_ptr<FunctionData>;
static auto CV2DeserializeCall(Deserializer &deserializer, BoundTableFunction &function) -> unique_ptr<FunctionData>;

//! A virtual catalog table's scan in reader mode is bound through the table, not by the name of its function
static void CV2ReaderScanSerialize(Serializer &, const optional_ptr<const FunctionData>, const BoundTableFunction &) {
	throw NotImplementedException("The scan of a virtual catalog table in reader mode cannot be serialized");
}

static auto CV2ReaderScanDeserialize(Deserializer &, BoundTableFunction &) -> unique_ptr<FunctionData> {
	throw NotImplementedException("The scan of a virtual catalog table in reader mode cannot be deserialized");
}

//! The function a call of a function in reader mode binds: the reader, taking the C API function's parameters and
//! reading the files the C API function lists
static auto CV2MakeReaderFunction(const TableFunction &reader, TableFunction list_function,
                                  const LogicalType &file_type) -> TableFunction {
	TableFunction result = reader;
	result.name = list_function.name;
	result.GetSignature() = list_function.GetSignature();
	result.bind = CV2ReaderBind;
	// a plan is restored by binding the call again, which lists the files anew
	result.serialize = nullptr;
	result.deserialize = nullptr;
	if (list_function.function_info->Cast<CV2TableFunctionInfo>().serialize_cb) {
		result.serialize = CV2SerializeScan;
		result.deserialize = CV2DeserializeCall;
	}
	result.stability = list_function.stability;
	auto info = make_shared_ptr<CV2ReaderInfo>();
	info->file_type = file_type;
	info->reader = reader;
	info->list_function = std::move(list_function);
	result.function_info = std::move(info);
	return result;
}

//! What the reader is bound with, next to the files
struct CV2ReaderBindInput {
	named_argument_map_t options;
	optional_ptr<Binder> binder;
	optional_ptr<const vector<Identifier>> expected_names;
	optional_ptr<const vector<LogicalType>> expected_types;
};

//! Binds the reader over the files the list function produces, as the reader binds a call of it
static auto CV2BindReader(ClientContext &context, BoundTableFunction &function,
                          unique_ptr<CV2TableFunctionData> list_data, CV2ReaderBindInput input,
                          const TableFunctionRef &ref, vector<LogicalType> &return_types, vector<Identifier> &names)
    -> unique_ptr<FunctionData> {
	// keeps the info alive while the function carries the reader's
	auto own_info = function.function_info;
	auto &info = own_info->Cast<CV2ReaderInfo>();
	list_data->column_types = {info.file_type};
	list_data->column_names = {Identifier("file")};
	auto file_list = make_shared_ptr<TableFunctionMultiFileList>(context, info.list_function, std::move(list_data),
	                                                             vector<LogicalType> {info.file_type});

	vector<Value> inputs;
	vector<LogicalType> input_table_types;
	vector<Identifier> input_table_names;
	TableFunctionBindInput reader_input(inputs, input.options, input_table_types, input_table_names,
	                                    info.reader.function_info.get(), input.binder, function, ref);
	reader_input.file_list = std::move(file_list);
	reader_input.expected_names = input.expected_names;
	reader_input.expected_types = input.expected_types;
	// the reader reaches its own function info through the function it binds
	function.function_info = info.reader.function_info;
	unique_ptr<FunctionData> result;
	try {
		result = info.reader.bind(context, reader_input, return_types, names);
	} catch (...) {
		function.function_info = std::move(own_info);
		throw;
	}
	function.function_info = std::move(own_info);
	return result;
}

static auto CV2ReaderBindWithState(ClientContext &context, TableFunctionBindInput &input,
                                   vector<LogicalType> &return_types, vector<Identifier> &names,
                                   optional_ptr<const Value> state) -> unique_ptr<FunctionData> {
	const auto &info = input.info->Cast<CV2ReaderInfo>();
	const auto &list_info = info.list_function.function_info->Cast<CV2TableFunctionInfo>();
	CV2TableBindInfo args = {};
	args.in_reader = &info.reader;
	args.in_serialized_state = state;
	auto list_data = CV2RunTableBind(context, input, list_info, args);
	if (!args.out_column_types.empty()) {
		throw InvalidInputException("The bind callback of table function %s declared result columns, but the function "
		                            "lists the files of %s, which declares the columns.",
		                            input.table_function.GetName(), info.reader.name);
	}
	CV2ReaderBindInput reader_input;
	reader_input.options = std::move(args.out_reader_options);
	reader_input.binder = input.binder;
	reader_input.expected_names = input.expected_names;
	reader_input.expected_types = input.expected_types;
	auto result = CV2BindReader(context, input.table_function, std::move(list_data), std::move(reader_input), input.ref,
	                            return_types, names);
	if (args.out_late_materialization) {
		input.table_function.late_materialization = *args.out_late_materialization;
	}
	return result;
}

static auto CV2ReaderBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                          vector<Identifier> &names) -> unique_ptr<FunctionData> {
	return CV2ReaderBindWithState(context, input, return_types, names, nullptr);
}

auto CV2SetReaderLateMaterialization(optional_ptr<const TableFunction> reader, optional<bool> &target, bool enabled)
    -> void {
	if (!reader) {
		throw InvalidInputException("Late materialization can only be set for a function in reader mode.");
	}
	if (enabled && !reader->get_row_id_columns) {
		throw InvalidInputException("The reader %s does not support late materialization.", reader->name);
	}
	target = enabled;
}

//----------------------------------------------------------------------------------------------------------------------
// Serialization
//----------------------------------------------------------------------------------------------------------------------
//! What the "serialize" callback reports for a bound call or scan
class CV2TableSerializeInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	optional_ptr<CV2Factory> in_factory;

	optional<Value> out_state;
};

static auto Convert(duckdb_v2_table_function_serialize_info_handle info) -> CV2TableSerializeInfo * {
	return reinterpret_cast<CV2TableSerializeInfo *>(info);
}
static auto Convert(CV2TableSerializeInfo *info) -> duckdb_v2_table_function_serialize_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_serialize_info_handle>(info);
}

void CV2SerializedScan::Write(Serializer &serializer) const {
	serializer.WriteProperty(100, "transaction", transaction);
	serializer.WriteProperty(101, "query", query);
	serializer.WriteProperty(102, "parameters", parameters);
	serializer.WriteProperty(103, "named_parameters", named_parameters);
	serializer.WriteProperty(104, "is_table", is_table);
	serializer.WriteProperty(105, "table", table);
	serializer.WriteProperty(106, "column_types", column_types);
	serializer.WriteProperty(107, "has_state", has_state);
	if (has_state) {
		serializer.WriteProperty(108, "state", state);
	}
}

auto CV2SerializedScan::Read(Deserializer &deserializer) -> CV2SerializedScan {
	CV2SerializedScan result;
	deserializer.ReadProperty(100, "transaction", result.transaction);
	deserializer.ReadProperty(101, "query", result.query);
	deserializer.ReadProperty(102, "parameters", result.parameters);
	deserializer.ReadProperty(103, "named_parameters", result.named_parameters);
	deserializer.ReadProperty(104, "is_table", result.is_table);
	deserializer.ReadProperty(105, "table", result.table);
	deserializer.ReadProperty(106, "column_types", result.column_types);
	deserializer.ReadProperty(107, "has_state", result.has_state);
	if (result.has_state) {
		deserializer.ReadProperty(108, "state", result.state);
	}
	return result;
}

void CV2SerializedScan::CheckQuery(ClientContext &context) const {
	if (transaction != MetaTransaction::Get(context).global_transaction_id ||
	    query != context.transaction.GetActiveQuery()) {
		throw NotImplementedException(
		    "The scan of a C API table function can only be copied in the query that bound it");
	}
}

void CV2SerializedScan::CheckColumns(const vector<LogicalType> &types, const Identifier &name) const {
	if (types != column_types) {
		throw NotImplementedException("The copy of the scan of %s binds other columns than the scan", name);
	}
}

auto CV2HasSerializeCallback(const TableFunction &function) -> bool {
	auto info = dynamic_cast<const CV2TableFunctionInfo *>(function.function_info.get());
	return info && info->serialize_cb;
}

auto CV2SerializeScan(Serializer &serializer, const optional_ptr<const FunctionData> bind_data,
                      const BoundTableFunction &function) -> void {
	optional_ptr<const CV2TableFunctionData> data;
	optional_ptr<const MultiFileBindData> files;
	if (bind_data) {
		data = dynamic_cast<const CV2TableFunctionData *>(bind_data.get());
		files = dynamic_cast<const MultiFileBindData *>(bind_data.get());
	}
	if (files) {
		// in reader mode, the list of files holds the bind data of the call, unless pruning replaced the list
		auto list = dynamic_cast<const TableFunctionMultiFileList *>(files->file_list.get());
		if (list && list->GetBindData()) {
			data = dynamic_cast<const CV2TableFunctionData *>(list->GetBindData().get());
		}
	}
	if (!data || !data->info->serialize_cb) {
		throw NotImplementedException("This scan of %s cannot be serialized", function.GetName());
	}
	auto &info = *data->info;
	CV2TableSerializeInfo args;
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = data->handle ? data->handle->GetData() : nullptr;
	CV2DatabaseFactory factory(data->bound_database->get());
	args.in_factory = &factory;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.serialize_cb(Convert(&args), &err_ptr);
	if (err.HasError()) {
		// thrown as its class, which the optimizers catch to keep the plan as it is
		if (err.code == DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED) {
			throw NotImplementedException(err.raw_message ? *err.raw_message : err.message);
		}
		err.ThrowAsException();
	}

	CV2SerializedScan scan;
	scan.transaction = data->bound_transaction;
	scan.query = data->bound_query;
	scan.parameters = data->call_parameters;
	scan.named_parameters = data->call_named_parameters;
	if (data->table) {
		scan.is_table = true;
		scan.table = data->table->schema.GetQualifiedName(data->table->name);
	}
	scan.column_types = files ? files->types : data->column_types;
	if (args.out_state) {
		scan.has_state = true;
		scan.state = *args.out_state;
	}
	scan.Write(serializer);
}

//! Binds the copy of a call with the arguments and the state of the original
static auto CV2DeserializeCall(Deserializer &deserializer, BoundTableFunction &function) -> unique_ptr<FunctionData> {
	auto &context = deserializer.Get<ClientContext &>();
	auto scan = CV2SerializedScan::Read(deserializer);
	scan.CheckQuery(context);
	vector<LogicalType> input_types;
	vector<Identifier> input_names;
	TableFunctionRef ref;
	TableFunctionBindInput input(scan.parameters, scan.named_parameters, input_types, input_names,
	                             function.function_info.get(), nullptr, function, ref, nullptr);
	vector<LogicalType> types;
	vector<Identifier> names;
	unique_ptr<FunctionData> result;
	if (dynamic_cast<const CV2ReaderInfo *>(function.function_info.get())) {
		result = CV2ReaderBindWithState(context, input, types, names, scan.GetState());
	} else {
		result = CV2TableBindWithState(context, input, types, names, scan.GetState());
	}
	scan.CheckColumns(types, function.GetName());
	return result;
}

//! The `schema` option that reads the columns of a table from the files by name
static auto CV2TableSchemaOption(TableCatalogEntry &table) -> Value {
	vector<Value> keys;
	vector<Value> definitions;
	for (auto &column : table.GetColumns().Logical()) {
		auto &name = column.Name().GetIdentifierName();
		keys.emplace_back(name);
		child_list_t<Value> definition;
		definition.emplace_back("name", Value(name));
		definition.emplace_back("type", Value(column.Type().ToString()));
		definition.emplace_back("default_value", Value(LogicalType::VARCHAR));
		definitions.push_back(Value::STRUCT(std::move(definition)));
	}
	auto definition_type = definitions[0].type();
	return Value::MAP(LogicalType::VARCHAR, definition_type, std::move(keys), std::move(definitions));
}

//! The `virtual_columns` option that declares the virtual columns of a table which the reader does not have itself,
//! in the order of their ids; NULL if there are none
static auto CV2TableVirtualColumnsOption(TableCatalogEntry &table) -> Value {
	auto virtual_columns = table.GetVirtualColumns();
	map<column_t, const TableColumn *> declared;
	for (auto &entry : virtual_columns) {
		if (entry.first >= MultiFileReader::COLUMN_IDENTIFIER_DECLARED_VIRTUAL_START) {
			declared.emplace(entry.first, &entry.second);
		}
	}
	if (declared.empty()) {
		return Value();
	}
	vector<Value> names;
	vector<Value> types;
	for (auto &entry : declared) {
		D_ASSERT(entry.first == MultiFileReader::COLUMN_IDENTIFIER_DECLARED_VIRTUAL_START + names.size());
		names.emplace_back(entry.second->name.GetIdentifierName());
		types.emplace_back(entry.second->type.ToString());
	}
	return Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(names), std::move(types));
}

static auto CV2TableScanGetTableEntry(optional_ptr<const FunctionData> bind_data) -> optional_ptr<TableCatalogEntry>;

class CV2TableFunction {
public:
	explicit CV2TableFunction(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and builds the table function to register on `target`. In reader mode, the
	//! function is built from the overloads of the reader registered there.
	TableFunction Build(DatabaseInstance &target, unique_ptr<TableFunctionSet> reader_overloads = nullptr) {
		CheckRegistrationTarget(db, target, "table function");
		if (name.empty()) {
			throw InvalidInputException("Function name cannot be empty.");
		}
		if (!info.bind_cb) {
			throw InvalidInputException("Bind callback must be set for the function.");
		}
		VerifyConfiguration();
		auto function = CreateFunction(BuildSignature());
		unique_ptr<TableFunction> reader;
		if (IsReaderMode()) {
			reader = make_uniq<TableFunction>(CV2SelectReader(std::move(reader_overloads), info.reader_name));
		}
		// Only once nothing can refuse the registration: a refused one leaves the configuration as it was.
		FinishInfo(info, name);
		info.name = name;
		auto file_type = info.file_type;
		function.function_info = make_shared_ptr<CV2TableFunctionInfo>(std::move(info));
		if (reader) {
			return CV2MakeReaderFunction(*reader, std::move(function), file_type);
		}
		return function;
	}

	//! Whether the function lists the files of a multi-file reader
	bool IsReaderMode() const {
		return !info.reader_name.empty();
	}

	//! Makes the function list the files of a multi-file reader, in a column of `file_type`
	void SetFileReader(Identifier reader_name, LogicalType file_type) {
		if (reader_name.empty()) {
			throw InvalidInputException("The name of the reader cannot be empty.");
		}
		bool is_file_type = file_type.id() == LogicalTypeId::VARCHAR;
		if (file_type.id() == LogicalTypeId::STRUCT) {
			for (auto &field : StructType::GetChildTypes(file_type)) {
				if (field.first == "filename" && field.second.id() == LogicalTypeId::VARCHAR) {
					is_file_type = true;
				}
			}
		}
		if (!is_file_type) {
			throw InvalidInputException(
			    "The files of a reader are VARCHAR paths, or a STRUCT with a VARCHAR filename field, not %s.",
			    file_type.ToString());
		}
		info.reader_name = std::move(reader_name);
		info.file_type = std::move(file_type);
	}

	//! Validates the configuration and builds the function the tables of `target` are scanned with. It has no bind
	//! callback: CV2BindTableScan binds it. Leaves the configuration as it was, so one function builds many scans.
	TableFunction BuildTableScan(DatabaseInstance &target, const Identifier &default_name) const {
		CheckRegistrationTarget(db, target, "table function");
		if (info.op) {
			throw InvalidInputException("The scan function of a table cannot have an operator.");
		}
		if (signature.GetParameterCount() > 0) {
			throw InvalidInputException("The scan function of a table cannot have parameters.");
		}
		VerifyConfiguration();
		auto function = CreateFunction(BuildSignature());
		auto scan_info = info;
		auto scan_name = name.empty() ? default_name : name;
		function.bind = nullptr;
		function.bind_replace = nullptr;
		function.name = scan_name;
		function.get_table_entry = CV2TableScanGetTableEntry;
		FinishInfo(scan_info, scan_name);
		scan_info.name = scan_name;
		function.function_info = make_shared_ptr<CV2TableFunctionInfo>(std::move(scan_info));
		return function;
	}

private:
	void VerifyConfiguration() const {
		// A table function declares the columns it returns from its bind callback, not through a return type.
		if (signature.GetReturnType().id() != LogicalTypeId::INVALID) {
			throw InvalidInputException("A table function signature cannot set a return type.");
		}

		if (IsReaderMode()) {
			CheckReaderMode();
		}
		if (info.op) {
			CheckOperator();
		} else {
			info.source.Verify();
			// The engine calls get_partition_data without a null check once get_partition_info claims partitions.
			if (info.partitioning_cb && !info.source.partition_data_cb) {
				throw InvalidInputException(
				    "The data source must have a partition data callback when the partitioning callback is set.");
			}
		}
		// Virtual columns are told apart from the declared columns by their place among the columns the scan was asked
		// for
		if ((info.file_row_number || info.scan.empty_column) && !info.scan.projection_pushdown) {
			throw InvalidInputException(
			    "A table function that produces a virtual column requires projection pushdown.");
		}
	}

	//! The data source gets the name for its error messages, and the user data of the function unless it has some.
	static void FinishInfo(CV2TableFunctionInfo &function_info, const Identifier &function_name) {
		function_info.source.name = function_name;
		function_info.source.InheritUserData(function_info.user_data);
		function_info.scan.user_data = function_info.user_data;
	}

	//! The function running the callbacks of the configuration, short of its function info
	TableFunction CreateFunction(FunctionSignature function_signature) const {
		function_signature.Verify();

		// A table function holds a signature of its own, so the declared one is handed over as-is
		TableFunction function(name, {}, CV2DataSourceExec, CV2TableBind, CV2DataSourceInitGlobal,
		                       CV2DataSourceInitLocal);
		if (info.op) {
			function = TableFunction(name, {}, nullptr, CV2TableBind, CV2OperatorInitGlobal, CV2OperatorInitLocal);
			function.in_out_function = CV2OperatorExecute;
			if (info.op->finalize_cb) {
				function.in_out_function_final = CV2OperatorFinalize;
			}
			if (info.source.progress_cb) {
				function.table_scan_progress = CV2OperatorProgress;
			}
		}
		function.GetSignature() = std::move(function_signature);

		// Always wired: it serves the estimate a bind callback may set, which is not known at registration. It
		// reports no estimate when the bind callback sets none.
		function.cardinality = CV2TableCardinality;
		// The extended variant: setting the plain one would turn off pushing field extraction into the scan
		if (info.stats_cb) {
			function.statistics_extended = CV2TableStats;
		}
		if (info.bind_replace_cb) {
			function.bind_replace = CV2TableBindReplace;
		}
		if (info.get_bind_info_cb) {
			function.get_bind_info = CV2TableGetBindInfo;
		}
		if (info.to_string_cb) {
			function.to_string = CV2TableToString;
		}
		if (info.serialize_cb) {
			function.serialize = CV2SerializeScan;
			function.deserialize = CV2DeserializeCall;
		}
		if (!info.op) {
			info.source.ConfigureScan(function);
		}
		if (info.scan.filter_pushdown_cb) {
			function.pushdown_complex_filter = CV2TableFilterPushdown;
		}
		if (info.partitioning_cb) {
			function.get_partition_info = CV2TableGetPartitionInfo;
		}
		function.projection_pushdown = info.scan.projection_pushdown;
		if (info.scan.ReadsFilters()) {
			// The engine applies the filters to what the function produces, so they only need to reach the scan
			function.filter_pushdown = true;
		}
		if (info.file_row_number && info.scan.empty_column) {
			function.get_virtual_columns = CV2TableGetVirtualColumns<true, true>;
		} else if (info.file_row_number) {
			function.get_virtual_columns = CV2TableGetVirtualColumns<true, false>;
		} else if (info.scan.empty_column) {
			function.get_virtual_columns = CV2TableGetVirtualColumns<false, true>;
		}

		// a function registered through the C API makes no stability promise unless one was declared
		function.stability = stability;
		function.return_type = return_type;
		return function;
	}

	//! The signature of the registered function: the declared one, preceded by the table input of an operator
	FunctionSignature BuildSignature() const {
		if (!info.op || !info.table_input) {
			return signature;
		}
		// the declared parameters are all named, so the table input goes first
		auto result = signature;
		CAPIFunctionSignature::AddParameter(result, FunctionParameter(Identifier("input"), LogicalType::TABLE, {},
		                                                              FunctionParameterKind::POSITIONAL_ONLY));
		return result;
	}

	//! A function in reader mode lists files: the reader provides what scans them
	void CheckReaderMode() const {
		auto reject = [](bool set, const char *what) {
			if (set) {
				throw InvalidInputException("A table function that lists the files of a reader cannot have %s.", what);
			}
		};
		reject(info.op != nullptr, "an operator");
		reject(info.scan.projection_pushdown, "projection pushdown");
		reject(info.file_row_number || info.scan.empty_column, "virtual columns");
		reject(info.source.progress_cb, "a progress callback");
		reject(info.stats_cb, "a stats callback");
		reject(info.partitioning_cb, "a partitioning callback");
		reject(info.source.partition_data_cb, "a partition data callback");
		reject(info.source.claim_batch_cb, "a claim batch callback");
		reject(info.source.metrics_cb, "a metrics callback");
		reject(info.get_bind_info_cb, "a get bind info callback");
		reject(info.to_string_cb, "a to string callback");
	}

	//! A function with an operator transforms an input instead of scanning: the scanning callbacks do not apply
	void CheckOperator() const {
		auto reject = [](bool set, const char *what) {
			if (set) {
				throw InvalidInputException("A table function with an operator cannot have %s.", what);
			}
		};
		reject(info.source.exec_cb, "an exec callback");
		reject(info.source.init_global_cb, "an init global callback");
		reject(info.source.init_local_cb, "an init local callback");
		reject(info.source.metrics_cb, "a metrics callback");
		reject(info.scan.filter_pushdown_cb, "a filter pushdown callback");
		reject(info.source.partition_data_cb, "a partition data callback");
		reject(info.partitioning_cb, "a partitioning callback");
		reject(info.source.claim_batch_cb, "a claim batch callback");
		reject(info.scan.projection_pushdown, "projection pushdown");
		reject(info.file_row_number || info.scan.empty_column, "virtual columns");
		reject(info.serialize_cb, "a serialize callback");
		if (!info.op->execute_cb) {
			throw InvalidInputException("Execute callback must be set for the operator of the function.");
		}
		if (info.table_input) {
			for (idx_t i = 0; i < signature.GetParameterCount(); i++) {
				auto &parameter = signature.GetParameter(i);
				if (parameter.AcceptsPosition() || parameter.GetKind() == FunctionParameterKind::VAR_POSITIONAL) {
					throw InvalidInputException(
					    "A table function whose operator takes a table input cannot declare positional parameters.");
				}
			}
		} else if (info.op->finalize_cb) {
			throw InvalidInputException(
			    "The operator of a table function that takes its input from its arguments cannot have a finalize "
			    "callback.");
		}
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	FunctionSignature signature;
	CV2FunctionDocs docs;
	CV2TableFunctionInfo info;
	Identifier name;
	FunctionStability stability = FunctionStability::VOLATILE;
	TableFunctionReturnType return_type = TableFunctionReturnType::TABLE_RETURNING_FUNCTION;
};

static auto Convert(duckdb_v2_table_function_handle func) -> CV2TableFunction * {
	return reinterpret_cast<CV2TableFunction *>(func);
}
static auto Convert(CV2TableFunction *func) -> duckdb_v2_table_function_handle {
	return reinterpret_cast<duckdb_v2_table_function_handle>(func);
}

static auto CV2TableScanGetTableEntry(optional_ptr<const FunctionData> bind_data) -> optional_ptr<TableCatalogEntry> {
	return bind_data ? bind_data->Cast<CV2TableFunctionData>().table : nullptr;
}

auto CV2BuildTableScanFunction(duckdb_v2_table_function_handle function, DatabaseInstance &target,
                               const Identifier &default_name) -> TableFunction {
	return Convert(function)->BuildTableScan(target, default_name);
}

auto CV2BuildTableFunctionInfo(duckdb_v2_table_function_handle function, DatabaseInstance &target)
    -> unique_ptr<CreateTableFunctionInfo> {
	auto &self = *Convert(function);
	auto built = self.Build(target);
	auto signature = built.GetSignature();
	auto info = make_uniq<CreateTableFunctionInfo>(std::move(built));
	self.docs.AddTo(signature, *info);
	return info;
}

auto CV2IsReaderScanFunction(const TableFunction &function) -> bool {
	return function.function_info && !function.function_info->Cast<CV2TableFunctionInfo>().reader_name.empty();
}

auto CV2LookupTableScanReader(ClientContext &context, const TableFunction &function)
    -> shared_ptr<const TableFunction> {
	auto &info = function.function_info->Cast<CV2TableFunctionInfo>();
	if (info.reader_name.empty()) {
		return nullptr;
	}
	auto &catalog = Catalog::GetSystemCatalog(context);
	auto entry = catalog.GetEntry(context, CatalogType::TABLE_FUNCTION_ENTRY, Identifier::DefaultSchema(),
	                              info.reader_name, OnEntryNotFound::RETURN_NULL);
	return make_shared_ptr<const TableFunction>(CV2SelectReader(CopyTableFunctions(entry), info.reader_name));
}

//! The table a reader scans in reader mode: the table of the list function, whose bind data the file list owns
static auto CV2ReaderScanGetTableEntry(optional_ptr<const FunctionData> bind_data) -> optional_ptr<TableCatalogEntry> {
	if (!bind_data) {
		return nullptr;
	}
	auto *data = dynamic_cast<const MultiFileBindData *>(bind_data.get());
	if (!data) {
		return nullptr;
	}
	auto *list = dynamic_cast<const TableFunctionMultiFileList *>(data->file_list.get());
	if (!list || !list->GetBindData()) {
		return nullptr;
	}
	return list->GetBindData()->Cast<CV2TableFunctionData>().table;
}

//! The row identity of a table in reader mode whose identity is made of the reader's virtual columns only: it
//! identifies a row the same way in every scan of the table, e.g. by its file name and its row number in the file
static auto CV2ReaderScanRowIdColumns(ClientContext &, optional_ptr<const FunctionData> bind_data) -> vector<column_t> {
	return CV2ReaderScanGetTableEntry(bind_data)->GetRowIdColumns();
}

//! Binds the reader of a scan function in reader mode over the files of `table`, which has the columns the reader
//! produces
static auto CV2BindTableScanReader(ClientContext &context, TableFunction &function, TableCatalogEntry &table,
                                   unique_ptr<CV2TableFunctionData> list_data, CV2TableScanBindResult bind)
    -> unique_ptr<FunctionData> {
	auto &info = function.function_info->Cast<CV2TableFunctionInfo>();
	CV2ReaderBindInput input;
	input.options = std::move(bind.reader_options);
	if (input.options.find(Identifier("schema")) == input.options.end()) {
		input.options[Identifier("schema")] = CV2TableSchemaOption(table);
	}
	if (input.options.find(Identifier("virtual_columns")) == input.options.end()) {
		auto virtual_columns = CV2TableVirtualColumnsOption(table);
		if (!virtual_columns.IsNull()) {
			input.options[Identifier("virtual_columns")] = std::move(virtual_columns);
		}
	}
	auto reader_function = CV2MakeReaderFunction(*bind.reader, function, info.file_type);
	// the scan function of a table is not found by its name: a plan that copies the scan keeps it uncopied instead
	reader_function.serialize = CV2ReaderScanSerialize;
	reader_function.deserialize = CV2ReaderScanDeserialize;
	// statements that modify the table find it through the scan, e.g. a DELETE
	list_data->table = table;
	reader_function.get_table_entry = CV2ReaderScanGetTableEntry;
	BoundTableFunction bound(reader_function);
	TableFunctionRef ref;
	vector<LogicalType> types;
	vector<Identifier> names;
	auto result = CV2BindReader(context, bound, std::move(list_data), std::move(input), ref, types, names);
	auto &columns = table.GetColumns();
	bool matches = types.size() == columns.LogicalColumnCount();
	for (idx_t i = 0; matches && i < types.size(); i++) {
		auto &column = columns.GetColumn(LogicalIndex(i));
		matches = column.Name() == names[i] && column.Type() == types[i];
	}
	if (!matches) {
		string reader_columns;
		for (idx_t i = 0; i < types.size(); i++) {
			reader_columns += (i == 0 ? "" : ", ") + names[i].GetIdentifierName() + " " + types[i].ToString();
		}
		throw InvalidInputException("The reader of table %s produces the columns (%s), not the columns of the table.",
		                            table.name, reader_columns);
	}
	auto row_identity = table.GetRowIdColumns();
	if (!row_identity.empty() && reader_function.get_row_id_columns && reader_function.get_virtual_columns) {
		auto virtual_columns = reader_function.get_virtual_columns(context, result.get());
		bool virtual_only = true;
		for (auto column : row_identity) {
			virtual_only = virtual_only && virtual_columns.find(column) != virtual_columns.end();
		}
		if (virtual_only) {
			reader_function.get_row_id_columns = CV2ReaderScanRowIdColumns;
		}
	}
	if (bind.late_materialization) {
		reader_function.late_materialization = *bind.late_materialization;
	}
	function = std::move(reader_function);
	return result;
}

//! The virtual columns of a scan of a catalog table: those of the table, and the empty column of the function
template <bool EMPTY>
static auto CV2TableScanVirtualColumns(ClientContext &, optional_ptr<FunctionData> bind_data) -> virtual_column_map_t {
	auto result = bind_data->Cast<CV2TableFunctionData>().table->GetVirtualColumns();
	if (EMPTY) {
		result.insert(make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN)));
	}
	return result;
}

auto CV2BindTableScan(ClientContext &context, TableFunction &function, TableCatalogEntry &table,
                      CV2TableScanBindResult bind) -> unique_ptr<FunctionData> {
	auto &info = function.function_info->Cast<CV2TableFunctionInfo>();
	auto result = make_uniq<CV2TableFunctionData>();
	result->info = &info;
	result->source = &info.source;
	result->scan = &info.scan;
	result->handle = std::move(bind.bind_data);
	result->cardinality = bind.cardinality;
	result->cardinality_is_exact = bind.cardinality_is_exact;
	result->cardinality_set = bind.cardinality_set;
	if (info.serialize_cb) {
		CV2RecordBinding(context, *result);
	}
	if (bind.reader) {
		return CV2BindTableScanReader(context, function, table, std::move(result), std::move(bind));
	}
	result->table = table;
	// The function's own virtual columns would hide those of the table, such as its rowid
	function.get_virtual_columns =
	    info.scan.empty_column ? CV2TableScanVirtualColumns<true> : CV2TableScanVirtualColumns<false>;
	for (auto &column : table.GetColumns().Logical()) {
		result->column_types.push_back(column.Type());
		result->column_names.push_back(column.Name());
	}
	// GetScanFunction hands each scan its own copy of the function, so this does not leak into other scans.
	function.order_preservation_type = bind.order_preservation;
	return std::move(result);
}

//----------------------------------------------------------------------------------------------------------------------
// Multi-file functions
//----------------------------------------------------------------------------------------------------------------------
auto CopyTableFunctions(optional_ptr<CatalogEntry> entry) -> unique_ptr<TableFunctionSet> {
	if (!entry) {
		return nullptr;
	}
	return make_uniq<TableFunctionSet>(entry->Cast<TableFunctionCatalogEntry>().functions);
}

auto TakesOnlyAPath(const TableFunction &function) -> bool {
	// an in-out function transforms an input rather than reading a file
	if (!function.function || function.in_out_function || !function.bind) {
		return false;
	}
	auto &signature = function.GetSignature();
	if (signature.GetRequiredParameterCount() != 1 || signature.GetPositionalParameterCount() < 1 ||
	    !signature.GetParameter(0).AcceptsPosition()) {
		return false;
	}
	auto &type = signature.GetParameter(0).GetType();
	return type == LogicalType::VARCHAR || type.id() == LogicalTypeId::ANY;
}

class CV2MultiFileFunction {
public:
	explicit CV2MultiFileFunction(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and builds the function set to register on `target`, wrapping the overloads of
	//! the single-file function registered there.
	TableFunctionSet Build(DatabaseInstance &target, unique_ptr<TableFunctionSet> single_file_overloads) {
		CheckRegistrationTarget(db, target, "multi-file function");
		if (name.empty()) {
			throw InvalidInputException("Function name cannot be empty.");
		}
		if (single_file_function.empty()) {
			throw InvalidInputException("The single-file function must be set for the multi-file function.");
		}
		TableFunctionMultiFileSettings settings;
		settings.reader_type = reader_type;
		if (!file_extension.empty()) {
			settings.glob_input = FileGlobInput(FileGlobOptions::FALLBACK_GLOB, file_extension);
		}
		auto single_file = SelectSingleFileFunction(std::move(single_file_overloads));
		if (single_file.function == CV2DataSourceExec && single_file.function_info) {
			// the multi-file scan claims the batches of a C API function that scans one batch at a time
			if (single_file.function_info->Cast<CV2TableFunctionInfo>().source.claim_batch_cb) {
				settings.claim_batch = CV2DataSourceClaimBatch;
			}
		}
		auto function = TableFunctionMultiFileWrapper::CreateFunctionSet(std::move(single_file), name, settings);
		return function;
	}

private:
	//! The overload of the single-file function that takes the path of the file to read
	TableFunction SelectSingleFileFunction(unique_ptr<TableFunctionSet> overloads) const {
		if (!overloads) {
			throw InvalidInputException("Table function %s to read single files with does not exist.",
			                            single_file_function);
		}
		for (auto &function : overloads->functions) {
			if (TakesOnlyAPath(*function)) {
				return *function;
			}
		}
		throw InvalidInputException(
		    "Table function %s cannot read single files: it must take the file to read as its only positional "
		    "parameter, of type ANY (or VARCHAR).",
		    single_file_function);
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	Identifier name;
	Identifier single_file_function;
	string reader_type;
	string file_extension;
};

static auto Convert(duckdb_v2_multi_file_function_handle func) -> CV2MultiFileFunction * {
	return reinterpret_cast<CV2MultiFileFunction *>(func);
}
static auto Convert(CV2MultiFileFunction *func) -> duckdb_v2_multi_file_function_handle {
	return reinterpret_cast<duckdb_v2_multi_file_function_handle>(func);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_table_function_create(duckdb_v2_factory_handle factory,
                                                duckdb_v2_table_function_handle *function,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(function);
	*function = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2TableFunction>(Convert(factory)->GetDatabase());
		*function = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_name(duckdb_v2_table_function_handle function, const char *name,
                                                  idx_t name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(function)->name = duckdb::Identifier(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_property(duckdb_v2_table_function_handle function,
                                                      DUCKDB_V2_FUNCTION_PROPERTY_KEY key,
                                                      DUCKDB_V2_FUNCTION_PROPERTY_VALUE value,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		SetTableFunctionProperty(Convert(function)->stability, Convert(function)->return_type, key, value);
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_get_docs(duckdb_v2_table_function_handle function,
                                                  duckdb_v2_function_docs_handle *docs,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(docs);
	return WithErrorHandler(err, [&]() { *docs = Convert(&Convert(function)->docs); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_get_signature(duckdb_v2_table_function_handle function,
                                                       duckdb_v2_function_signature_handle *sig,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(sig);
	return WithErrorHandler(err, [&]() { *sig = Convert(&Convert(function)->signature); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_user_data(duckdb_v2_table_function_handle function, duckdb_v2_opaque *data,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(function)->info.user_data =
		    duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_data_source(duckdb_v2_table_function_handle function,
                                                         duckdb_v2_data_source_handle data_source,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(data_source);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &source = *Convert(data_source);
		CheckRegistrationTarget(source.db, self.db, "data source");
		// The function keeps a copy: changing the data source afterwards does not change the function
		self.info.source = source.info;
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_bind_callback(duckdb_v2_table_function_handle function,
                                                           duckdb_v2_table_function_bind_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.bind_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_set_bind_replace_callback(duckdb_v2_table_function_handle function,
                                                   duckdb_v2_table_function_bind_replace_callback_fn callback,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.bind_replace_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_replace_set_query(duckdb_v2_table_function_bind_replace_info_handle info,
                                                                const char *query, idx_t query_length,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(query, query_length);
	return WithErrorHandler(err, [&]() { Convert(info)->query = duckdb::string(Convert(query, query_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_projection_pushdown(duckdb_v2_table_function_handle function, bool enable,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.scan.projection_pushdown = enable; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_add_virtual_column(duckdb_v2_table_function_handle function,
                                                            DUCKDB_V2_TABLE_VIRTUAL_COLUMN column,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		switch (column) {
		case DUCKDB_V2_TABLE_VIRTUAL_COLUMN_FILE_ROW_NUMBER:
			Convert(function)->info.file_row_number = true;
			break;
		case DUCKDB_V2_TABLE_VIRTUAL_COLUMN_EMPTY:
			Convert(function)->info.scan.empty_column = true;
			break;
		default:
			throw duckdb::InvalidInputException("Invalid value in duckdb_v2_table_function_add_virtual_column");
		}
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_set_filter_pushdown_callback(duckdb_v2_table_function_handle function,
                                                      duckdb_v2_table_function_filter_pushdown_callback_fn callback,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.scan.filter_pushdown_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_set_partitioning_callback(duckdb_v2_table_function_handle function,
                                                   duckdb_v2_table_function_partitioning_callback_fn callback,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.partitioning_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_stats_callback(duckdb_v2_table_function_handle function,
                                                            duckdb_v2_table_function_stats_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.stats_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_add_result_column(duckdb_v2_table_function_bind_info_handle info,
                                                                const char *name, idx_t name_length,
                                                                duckdb_v2_logical_type_handle type,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto column_type_ref = Convert(type);
		const auto &column_type = *column_type_ref;
		// A result column carries data, so a wildcard or otherwise incomplete type has no meaning here.
		if (!column_type.IsComplete()) {
			throw duckdb::InvalidInputException("Result column type must be a fully defined concrete type");
		}
		auto &bind_info = *Convert(info);
		bind_info.out_column_names.emplace_back(ConvertIdentifierName(name, name_length));
		bind_info.out_column_types.push_back(column_type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_set_cardinality(duckdb_v2_table_function_bind_info_handle info,
                                                              idx_t cardinality, bool is_exact,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		bind_info.out_cardinality = cardinality;
		bind_info.out_cardinality_is_exact = is_exact;
		bind_info.out_cardinality_set = true;
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_file_reader(duckdb_v2_table_function_handle function,
                                                         const char *reader_name, idx_t reader_name_length,
                                                         duckdb_v2_logical_type_handle file_type,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(reader_name, reader_name_length);
	DUCKDB_CHECK_ARG(file_type);
	return WithErrorHandler(err, [&]() {
		auto type = Convert(file_type);
		Convert(function)->SetFileReader(duckdb::Identifier(ConvertIdentifierName(reader_name, reader_name_length)),
		                                 *type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_set_reader_option(duckdb_v2_table_function_bind_info_handle info,
                                                                const char *name, idx_t name_length,
                                                                duckdb_v2_value_handle value,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		if (!bind_info.in_reader) {
			throw duckdb::InvalidInputException(
			    "Only a table function that lists the files of a reader has reader options: see "
			    "duckdb_v2_table_function_set_file_reader.");
		}
		CV2SetReaderOption(*bind_info.in_reader, bind_info.out_reader_options,
		                   duckdb::string(Convert(name, name_length)), *Convert(value));
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_set_late_materialization(duckdb_v2_table_function_bind_info_handle info,
                                                                       bool enabled, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		CV2SetReaderLateMaterialization(bind_info.in_reader, bind_info.out_late_materialization, enabled);
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_set_order_preservation(duckdb_v2_table_function_bind_info_handle info,
                                                                     DUCKDB_V2_ORDER_PRESERVATION order,
                                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->out_order_preservation = CV2ConvertOrderPreservation(order); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_set_statement_result(duckdb_v2_table_function_bind_info_handle info,
                                                                   DUCKDB_V2_TABLE_STATEMENT_RESULT result,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		switch (result) {
		case DUCKDB_V2_TABLE_STATEMENT_RESULT_QUERY_RESULT:
			Convert(info)->out_statement_result = duckdb::StatementReturnType::QUERY_RESULT;
			break;
		case DUCKDB_V2_TABLE_STATEMENT_RESULT_CHANGED_ROWS:
			Convert(info)->out_statement_result = duckdb::StatementReturnType::CHANGED_ROWS;
			break;
		case DUCKDB_V2_TABLE_STATEMENT_RESULT_NOTHING:
			Convert(info)->out_statement_result = duckdb::StatementReturnType::NOTHING;
			break;
		default:
			throw duckdb::InvalidInputException("'%d' is not a statement result.", static_cast<int>(result));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_register_database_access(duckdb_v2_table_function_bind_info_handle info,
                                                                       const char *database, idx_t database_length,
                                                                       DUCKDB_V2_TABLE_DATABASE_ACCESS access,
                                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(database, database_length);
	return WithErrorHandler(err, [&]() {
		auto &bind = *Convert(info);
		if (access != DUCKDB_V2_TABLE_DATABASE_ACCESS_READ && access != DUCKDB_V2_TABLE_DATABASE_ACCESS_MODIFY_DATA &&
		    access != DUCKDB_V2_TABLE_DATABASE_ACCESS_ALTER_CATALOG) {
			throw duckdb::InvalidInputException("'%d' is not a database access.", static_cast<int>(access));
		}
		if (!bind.in_context) {
			return;
		}
		auto &context = *bind.in_context;
		auto &catalog =
		    duckdb::Catalog::GetCatalog(context, duckdb::Identifier(duckdb::string(database, database_length)));
		if (!bind.in_binder) {
			return;
		}
		auto &properties = bind.in_binder->GetStatementProperties();
		properties.RegisterDBRead(catalog, context);
		if (access == DUCKDB_V2_TABLE_DATABASE_ACCESS_MODIFY_DATA) {
			properties.RegisterDBModify(catalog, context, duckdb::DatabaseModificationType::UPDATE_DATA);
		} else if (access == DUCKDB_V2_TABLE_DATABASE_ACCESS_ALTER_CATALOG) {
			properties.RegisterDBModify(catalog, context, duckdb::DatabaseModificationType::ALTER_TABLE);
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_stats_get_user_data(duckdb_v2_table_function_stats_info_handle info,
                                                             void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_stats_get_bind_data(duckdb_v2_table_function_stats_info_handle info,
                                                             void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_stats_get_column_index(duckdb_v2_table_function_stats_info_handle info,
                                                                idx_t *column_index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(column_index);
	return WithErrorHandler(err, [&]() { *column_index = Convert(info)->in_column_index; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_stats_get_result_stats(duckdb_v2_table_function_stats_info_handle info,
                                                                duckdb_v2_stats_handle *stats,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(stats);
	return WithErrorHandler(err, [&]() { *stats = Convert(&Convert(info)->result_stats); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_get_input_column_count(duckdb_v2_table_function_bind_info_handle info,
                                                                     idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->in_input_types->size(); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_get_input_column_type(duckdb_v2_table_function_bind_info_handle info,
                                                                    idx_t index, duckdb_v2_logical_type_handle *type,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		const auto &types = *Convert(info)->in_input_types;
		if (index >= types.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_bind_get_input_column_type");
		}
		*type = Convert(types[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_get_input_column_name(duckdb_v2_table_function_bind_info_handle info,
                                                                    idx_t index, const char **name, idx_t *name_length,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		const auto &names = *Convert(info)->in_input_names;
		if (index >= names.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_bind_get_input_column_name");
		}
		SetStringOut(name, name_length, names[index]);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_bind_get_expected_column_count(duckdb_v2_table_function_bind_info_handle info, idx_t *count,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() {
		auto &types = Convert(info)->in_expected_types;
		*count = types ? types->size() : 0;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_bind_get_expected_column_type(duckdb_v2_table_function_bind_info_handle info, idx_t index,
                                                       duckdb_v2_logical_type_handle *type,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &types = Convert(info)->in_expected_types;
		if (!types || index >= types->size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_bind_get_expected_column_type");
		}
		*type = Convert((*types)[index]);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_bind_get_expected_column_name(duckdb_v2_table_function_bind_info_handle info, idx_t index,
                                                       const char **name, idx_t *name_length,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &names = Convert(info)->in_expected_names;
		if (!names || index >= names->size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_bind_get_expected_column_name");
		}
		SetStringOut(name, name_length, (*names)[index]);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_get_user_data(duckdb_v2_table_function_filter_pushdown_info_handle info,
                                                       void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_get_bind_data(duckdb_v2_table_function_filter_pushdown_info_handle info,
                                                       void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_get_filter_count(duckdb_v2_table_function_filter_pushdown_info_handle info,
                                                          idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->in_filters->size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_get_filter(duckdb_v2_table_function_filter_pushdown_info_handle info,
                                                    idx_t index, duckdb_v2_expression_handle *filter,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(filter);
	*filter = nullptr;
	return WithErrorHandler(err, [&]() {
		const auto &filters = *Convert(info)->in_filters;
		if (index >= filters.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_filter_pushdown_get_filter");
		}
		*filter = Convert(filters[index].get());
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_accept(duckdb_v2_table_function_filter_pushdown_info_handle info, idx_t index,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &handled = Convert(info)->out_handled;
		if (index >= handled.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_filter_pushdown_accept");
		}
		handled[index] = true;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_get_column_count(duckdb_v2_table_function_filter_pushdown_info_handle info,
                                                          idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->in_column_ids.size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_get_column_index(duckdb_v2_table_function_filter_pushdown_info_handle info,
                                                          idx_t index, idx_t *column_index,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(column_index);
	return WithErrorHandler(err, [&]() {
		const auto &columns = Convert(info)->in_column_ids;
		if (index >= columns.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_filter_pushdown_get_column_index");
		}
		*column_index = columns[index];
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_filter_pushdown_set_cardinality(duckdb_v2_table_function_filter_pushdown_info_handle info,
                                                         idx_t cardinality, bool is_exact,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &args = *Convert(info);
		args.out_cardinality = cardinality;
		args.out_cardinality_is_exact = is_exact;
		args.out_cardinality_set = true;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partitioning_get_user_data(duckdb_v2_table_function_partitioning_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partitioning_get_bind_data(duckdb_v2_table_function_partitioning_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partitioning_get_partition_column_count(duckdb_v2_table_function_partitioning_info_handle info,
                                                                 idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->in_partition_ids->size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partitioning_get_partition_column_index(duckdb_v2_table_function_partitioning_info_handle info,
                                                                 idx_t index, idx_t *column_index,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(column_index);
	return WithErrorHandler(err, [&]() {
		const auto &columns = *Convert(info)->in_partition_ids;
		if (index >= columns.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_partitioning_get_partition_column_index");
		}
		*column_index = columns[index];
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partitioning_set_partition_info(duckdb_v2_table_function_partitioning_info_handle info,
                                                         DUCKDB_V2_TABLE_PARTITION_INFO partition_info,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err,
	                        [&]() { Convert(info)->out_partition_info = CV2ConvertPartitionInfo(partition_info); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_operator(duckdb_v2_table_function_handle function,
                                                      duckdb_v2_operator_handle op,
                                                      DUCKDB_V2_TABLE_OPERATOR_INPUT input,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(op);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &source = *Convert(op);
		CheckRegistrationTarget(source.db, self.db, "operator");
		if (static_cast<uint32_t>(input) > DUCKDB_V2_TABLE_OPERATOR_INPUT_TABLE) {
			throw duckdb::InvalidInputException("Invalid value in duckdb_v2_table_function_set_operator");
		}
		self.info.op = duckdb::make_shared_ptr<CV2OperatorInfo>(source.info);
		self.info.table_input = input == DUCKDB_V2_TABLE_OPERATOR_INPUT_TABLE;
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_register_table_function(duckdb_v2_connection_handle conn,
                                                             duckdb_v2_table_function_handle function,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &context = *Convert(conn)->context;
		context.RunFunctionInTransaction([&]() {
			auto &self = *Convert(function);
			auto &catalog = duckdb::Catalog::GetSystemCatalog(context);
			duckdb::unique_ptr<duckdb::TableFunctionSet> reader;
			if (self.IsReaderMode()) {
				reader = CopyTableFunctions(catalog.GetEntry(context, duckdb::CatalogType::TABLE_FUNCTION_ENTRY,
				                                             duckdb::Identifier::DefaultSchema(), self.info.reader_name,
				                                             duckdb::OnEntryNotFound::RETURN_NULL));
			}
			auto function = self.Build(*context.db, std::move(reader));
			auto signature = function.GetSignature();
			auto info = duckdb::CreateTableFunctionInfo(std::move(function));
			self.docs.AddTo(signature, info);
			info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
			// CreateFunction, unlike CreateTableFunction, adds the overloads to an existing function.
			catalog.CreateFunction(context, info);
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_table_function(duckdb_v2_extension_handle extension,
                                                            duckdb_v2_table_function_handle function,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &loader = GetExtensionLoader(extension);
		duckdb::unique_ptr<duckdb::TableFunctionSet> reader;
		if (self.IsReaderMode()) {
			reader = CopyTableFunctions(loader.TryGetTableFunction(self.info.reader_name));
		}
		auto function = self.Build(loader.GetDatabaseInstance(), std::move(reader));
		auto signature = function.GetSignature();
		duckdb::CreateTableFunctionInfo info(std::move(function));
		self.docs.AddTo(signature, info);
		info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
		loader.RegisterFunction(std::move(info));
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_destroy(duckdb_v2_table_function_handle *function) {
	return WithErrorHandler(nullptr, [&]() {
		if (!function) {
			return;
		}
		if (*function) {
			delete Convert(*function);
			*function = nullptr;
		}
	});
}

//----------------------------------------------------------------------------------------------------------------------
// File readers
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR
duckdb_v2_table_function_set_get_bind_info_callback(duckdb_v2_table_function_handle function,
                                                    duckdb_v2_table_function_get_bind_info_callback_fn callback,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.get_bind_info_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_get_bind_info_get_user_data(duckdb_v2_table_function_get_bind_info_info_handle info,
                                                     void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_get_bind_info_get_bind_data(duckdb_v2_table_function_get_bind_info_info_handle info,
                                                     void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_get_bind_info_set_column_identifier(duckdb_v2_table_function_get_bind_info_info_handle info,
                                                             idx_t column_index, const idx_t *child_path,
                                                             idx_t child_path_length, duckdb_v2_value_handle identifier,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(identifier);
	return WithErrorHandler(err, [&]() {
		auto &args = *Convert(info);
		auto &bind_data = args.bind_data;
		if (column_index >= bind_data.column_types.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_table_function_get_bind_info_set_column_identifier: result column "
			    "%llu has not been declared",
			    column_index);
		}
		if (child_path_length > 0 && !child_path) {
			throw duckdb::InvalidInputException("duckdb_v2_table_function_get_bind_info_set_column_identifier: the "
			                                    "child path cannot be null unless it is empty");
		}
		const auto &value = *Convert(identifier);
		const auto identifier_type = value.type().id();
		if (value.IsNull() ||
		    (identifier_type != duckdb::LogicalTypeId::INTEGER && identifier_type != duckdb::LogicalTypeId::VARCHAR)) {
			throw duckdb::InvalidInputException("duckdb_v2_table_function_get_bind_info_set_column_identifier: an "
			                                    "identifier must be a non-NULL INTEGER or VARCHAR, got %s",
			                                    value.ToString());
		}
		duckdb::vector<duckdb::idx_t> path(child_path, child_path + child_path_length);
		// verify the path addresses a nested field of the column, so a mistake is reported where it is made
		auto definition = duckdb::MultiFileColumnDefinition::CreateNested(bind_data.column_names[column_index],
		                                                                  bind_data.column_types[column_index]);
		definition.ResolveChildPath(path);

		auto &identifiers = args.out_bind_info.column_identifiers;
		for (auto &entry : identifiers) {
			if (entry.column_index == column_index && entry.child_path == path) {
				entry.identifier = value;
				return;
			}
		}
		identifiers.push_back({column_index, std::move(path), value});
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_get_bind_info_set_option(duckdb_v2_table_function_get_bind_info_info_handle info,
                                                  const char *key, idx_t key_length, duckdb_v2_value_handle value,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(key, key_length);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		Convert(info)->out_bind_info.options[duckdb::string(Convert(key, key_length))] = *Convert(value);
	});
}

//----------------------------------------------------------------------------------------------------------------------
// To string
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR
duckdb_v2_table_function_set_to_string_callback(duckdb_v2_table_function_handle function,
                                                duckdb_v2_table_function_to_string_callback_fn callback,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.to_string_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_to_string_get_user_data(duckdb_v2_table_function_to_string_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_to_string_get_bind_data(duckdb_v2_table_function_to_string_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_serialize_callback(duckdb_v2_table_function_handle function,
                                                                duckdb_v2_table_function_serialize_callback_fn callback,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.serialize_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_serialize_get_user_data(duckdb_v2_table_function_serialize_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_serialize_get_bind_data(duckdb_v2_table_function_serialize_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_serialize_get_factory(duckdb_v2_table_function_serialize_info_handle info,
                                                               duckdb_v2_factory_handle *factory,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(factory);
	*factory = nullptr;
	return WithErrorHandler(err, [&]() { *factory = Convert(Convert(info)->in_factory.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_serialize_set_state(duckdb_v2_table_function_serialize_info_handle info,
                                                             duckdb_v2_value_handle state,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() { Convert(info)->out_state = *Convert(state); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_get_serialized_state(duckdb_v2_table_function_bind_info_handle info,
                                                                   duckdb_v2_value_handle *state,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		auto serialized_state = Convert(info)->in_serialized_state;
		*state = serialized_state ? Convert(new duckdb::Value(*serialized_state)) : nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_table_function_to_string_set(duckdb_v2_table_function_to_string_info_handle info,
                                                       const char *key, idx_t key_length, const char *value,
                                                       idx_t value_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(key, key_length);
	DUCKDB_CHECK_STR_ARG(value, value_length);
	return WithErrorHandler(err, [&]() {
		if (key_length == 0) {
			throw duckdb::InvalidInputException("duckdb_v2_table_function_to_string_set: the key cannot be empty");
		}
		Convert(info)->out_entries[duckdb::string(Convert(key, key_length))] =
		    duckdb::string(Convert(value, value_length));
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Multi-file functions
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_multi_file_function_create(duckdb_v2_factory_handle factory,
                                                     duckdb_v2_multi_file_function_handle *function,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(function);
	*function = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2MultiFileFunction>(Convert(factory)->GetDatabase());
		*function = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_multi_file_function_set_name(duckdb_v2_multi_file_function_handle function, const char *name,
                                                       idx_t name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() { Convert(function)->name = duckdb::Identifier(Convert(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_multi_file_function_set_single_file_function(duckdb_v2_multi_file_function_handle function,
                                                                       const char *name, idx_t name_length,
                                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(function)->single_file_function = duckdb::Identifier(Convert(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_multi_file_function_set_reader_type(duckdb_v2_multi_file_function_handle function,
                                                              const char *reader_type, idx_t reader_type_length,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(reader_type, reader_type_length);
	return WithErrorHandler(
	    err, [&]() { Convert(function)->reader_type = duckdb::string(Convert(reader_type, reader_type_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_multi_file_function_set_file_extension(duckdb_v2_multi_file_function_handle function,
                                                                 const char *extension, idx_t extension_length,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(extension, extension_length);
	return WithErrorHandler(err, [&]() {
		auto file_extension = duckdb::string(Convert(extension, extension_length));
		if (duckdb::StringUtil::StartsWith(file_extension, ".")) {
			throw duckdb::InvalidInputException("The file extension \"%s\" must be given without a leading dot",
			                                    file_extension);
		}
		Convert(function)->file_extension = std::move(file_extension);
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_register_multi_file_function(duckdb_v2_connection_handle conn,
                                                                  duckdb_v2_multi_file_function_handle function,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &context = *Convert(conn)->context;
		context.RunFunctionInTransaction([&]() {
			auto &catalog = duckdb::Catalog::GetSystemCatalog(context);
			auto single_file = catalog.GetEntry(context, duckdb::CatalogType::TABLE_FUNCTION_ENTRY,
			                                    duckdb::Identifier::DefaultSchema(), self.single_file_function,
			                                    duckdb::OnEntryNotFound::RETURN_NULL);
			duckdb::CreateTableFunctionInfo info(self.Build(*context.db, CopyTableFunctions(single_file)));
			info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
			// CreateFunction, unlike CreateTableFunction, adds the overloads to an existing function.
			catalog.CreateFunction(context, info);
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_multi_file_function(duckdb_v2_extension_handle extension,
                                                                 duckdb_v2_multi_file_function_handle function,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &loader = GetExtensionLoader(extension);
		auto single_file = CopyTableFunctions(loader.TryGetTableFunction(self.single_file_function));
		loader.RegisterFunction(self.Build(loader.GetDatabaseInstance(), std::move(single_file)));
	});
}

DUCKDB_V2_ERROR duckdb_v2_multi_file_function_destroy(duckdb_v2_multi_file_function_handle *function) {
	return WithErrorHandler(nullptr, [&]() {
		if (!function) {
			return;
		}
		if (*function) {
			delete Convert(*function);
			*function = nullptr;
		}
	});
}
