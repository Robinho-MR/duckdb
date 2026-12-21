#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_data_source_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/multi_file/base_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_data.hpp"
#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/main/capi/capi_function_signature.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"

namespace duckdb::capiv2 {

class CV2TableFunctionInfo;

//! The bind data of a bound call site: what the data source it scans with needs, and what is only known to the call.
//! It also carries a borrowed pointer back to the function info, which the registered function owns and which outlives
//! every call site bound against it.
class CV2TableFunctionData final : public CV2DataSourceBindData {
public:
	optional_ptr<const CV2TableFunctionInfo> info;

	// The static estimate a bind callback may set via table_function_bind_set_cardinality.
	idx_t cardinality = 0;
	bool cardinality_is_exact = false;
	bool cardinality_set = false;

	vector<Identifier> column_names;

	//! The table this is a scan of, if it is the scan of a catalog table
	optional_ptr<TableCatalogEntry> table;

	//! For a function with an operator: whether the operator receives its input from a child of the plan, rather than
	//! once from the constant arguments of the call
	bool streaming_input = false;
	//! Whether the filter pushdown callback accepted filters, which then live only in the bind data
	bool accepted_filters = false;
	//! The columns the scan produces the result of an expression for, rather than the column as bound
	vector<idx_t> pushed_expression_columns;

	//! Copies what the data source needs, which every call of the function shares
	void CopyTo(CV2TableFunctionData &other) const {
		CV2DataSourceBindData::CopyTo(other);
	}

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
		copy->pushed_expression_columns = pushed_expression_columns;
		return std::move(copy);
	}
	auto Equals(const FunctionData &other) const -> bool override {
		return table == other.Cast<CV2TableFunctionData>().table && CV2DataSourceBindData::Equals(other);
	}
	//! A function of the C API is bound from its call only, unless it scans a catalog table or took over filters
	auto IsIdentifiedByCall() const -> bool override {
		return !accepted_filters && !table;
	}
};

class CV2TableBindInfo {
public:
	//! The columns of the input of the function's operator
	optional_ptr<const vector<LogicalType>> in_input_types;
	optional_ptr<const vector<Identifier>> in_input_names;
	//! The columns the caller expects the call to produce, if it knows them
	optional_ptr<const vector<LogicalType>> in_expected_types;
	optional_ptr<const vector<Identifier>> in_expected_names;

	vector<LogicalType> out_column_types;
	vector<Identifier> out_column_names;
	idx_t out_cardinality = 0;
	bool out_cardinality_is_exact = false;
	bool out_cardinality_set = false;
	OrderPreservationType out_order_preservation = OrderPreservationType::INSERTION_ORDER;
	//! Whether the bind must run again at every execution of a prepared statement
	bool out_require_rebind = false;
	//! The bind data that determined the expected schema, if it came from this function
	void *in_expected_bind_data = nullptr;
	//! The bind data an earlier bind of the same file produced, if it was a bind of this function
	void *in_file_bind_data = nullptr;
	//! Whether the file is only bound to determine the schema of a multi-file scan
	bool in_schema_only = false;
	//! Whether the file is bound as part of a multi-file scan that reads several files
	bool in_multi_file_scan = false;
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
	//! The data the partition stats callback attached to the partition asked about, null for the whole call
	void *in_partition_data = nullptr;

	CV2Stats result_stats;
	//! Whether the bounds of the partition are values it holds, rather than bounds around them
	bool out_min_max_exact = false;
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
	duckdb_v2_table_function_stats_callback_fn stats_cb = nullptr;
	duckdb_v2_table_function_get_bind_info_callback_fn get_bind_info_cb = nullptr;
	duckdb_v2_table_function_to_string_callback_fn to_string_cb = nullptr;
	duckdb_v2_table_function_partitioning_callback_fn partitioning_cb = nullptr;
	duckdb_v2_table_function_partition_stats_callback_fn partition_stats_cb = nullptr;
	duckdb_v2_table_function_projection_expression_callback_fn projection_expression_cb = nullptr;
	shared_ptr<CV2UserData> user_data = nullptr;
	//! Whether the function can produce the file_row_number virtual column
	bool file_row_number = false;
	//! Whether the optimizer may read the rows in two passes, identifying them by their file_row_number
	bool late_materialization = false;
	//! How the scan runs, as decided at plan time
	CV2ScanOptions scan;
	//! The data source the function scans with. The bind data of a call refers to it, which the function outlives.
	CV2DataSourceInfo source;
	//! The operator producing the rows of a table in-out function
	shared_ptr<const CV2OperatorInfo> op;
	//! Whether the operator's input is a table argument, rather than the positional arguments
	bool table_input = false;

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

//! What the "combine schema" callback combines the schemas of several bound files with
class CV2MultiFileCombineSchemaInfo {
public:
	void *in_user_data = nullptr;
	optional_ptr<const vector<reference<const FunctionData>>> in_bind_data;
	bool in_union_by_name = false;
	//! The columns the files combine to by name
	optional_ptr<const vector<LogicalType>> in_types;
	optional_ptr<const vector<Identifier>> in_names;

	//! The columns the callback declared, which replace the combined ones when it declared any
	vector<LogicalType> out_types;
	vector<Identifier> out_names;
	shared_ptr<CV2UserData> out_bind_data;
};

static auto Convert(duckdb_v2_multi_file_function_combine_schema_info_handle info) -> CV2MultiFileCombineSchemaInfo * {
	return reinterpret_cast<CV2MultiFileCombineSchemaInfo *>(info);
}
static auto Convert(CV2MultiFileCombineSchemaInfo *info) -> duckdb_v2_multi_file_function_combine_schema_info_handle {
	return reinterpret_cast<duckdb_v2_multi_file_function_combine_schema_info_handle>(info);
}

//! The callback a multi-file function combines the schemas of its files with, which its scan gives back to it
class CV2CombineSchemaCallbackInfo : public TableFunctionInfo {
public:
	CV2CombineSchemaCallbackInfo(duckdb_v2_multi_file_function_combine_schema_callback_fn callback_p,
	                             shared_ptr<CV2UserData> user_data_p)
	    : callback(callback_p), user_data(std::move(user_data_p)) {
	}

	duckdb_v2_multi_file_function_combine_schema_callback_fn callback;
	shared_ptr<CV2UserData> user_data;
};

//! Combines the schemas of the files a multi-file function sampled, with the callback of the function
static auto CV2TableCombineSchema(ClientContext &context, TableFunctionCombineSchemaInput &input,
                                  vector<LogicalType> &return_types, vector<Identifier> &names)
    -> unique_ptr<FunctionData> {
	if (input.bind_data.empty() || !input.info) {
		return nullptr;
	}
	const auto &combine_schema_info = input.info->Cast<CV2CombineSchemaCallbackInfo>();
	const auto &first = input.bind_data[0].get().Cast<CV2TableFunctionData>();

	CV2MultiFileCombineSchemaInfo args;
	args.in_user_data = combine_schema_info.user_data ? combine_schema_info.user_data->GetData() : nullptr;
	args.in_bind_data = &input.bind_data;
	args.in_union_by_name = input.union_by_name;
	args.in_types = &return_types;
	args.in_names = &names;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	combine_schema_info.callback(Convert(&args), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}

	if (!args.out_types.empty()) {
		return_types = std::move(args.out_types);
		names = std::move(args.out_names);
	}
	if (!args.out_bind_data) {
		return nullptr;
	}
	// the combined bind data describes how every file of the scan is read, like the bind data of a file does
	auto result = make_uniq<CV2TableFunctionData>();
	first.CopyTo(*result);
	result->info = first.info;
	result->handle = std::move(args.out_bind_data);
	result->column_types = return_types;
	result->column_names = names;
	return std::move(result);
}

static auto CV2TableBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                         vector<Identifier> &names) -> unique_ptr<FunctionData> {
	const auto &info = input.info->Cast<CV2TableFunctionInfo>();

	// the binder places every argument in its signature slot, defaults included, so the call reads them as-is
	CV2ConstantBindInfo bind_info(input.table_function, input.table_function.GetSignature(),
	                              info.user_data ? info.user_data->GetData() : nullptr, input.inputs,
	                              input.named_parameters, &input.input_table_types);
	CV2TableBindInfo args = {};
	args.in_input_types = &input.input_table_types;
	args.in_input_names = &input.input_table_names;
	args.in_expected_types = input.expected_types.get();
	args.in_expected_names = input.expected_names.get();
	auto &file_input = TableFunctionFileBindInput::Get(input);
	if (file_input.HasExpectedSchema() && file_input.expected_bind_data) {
		auto &expected = file_input.expected_bind_data->Cast<CV2TableFunctionData>();
		args.in_expected_bind_data = expected.handle ? expected.handle->GetData() : nullptr;
	}
	if (file_input.file_bind_data) {
		// only bind data of this same registered function is handed back: another one's has another layout
		auto earlier = dynamic_cast<const CV2TableFunctionData *>(file_input.file_bind_data.get());
		if (earlier && earlier->info.get() == &info && earlier->handle) {
			args.in_file_bind_data = earlier->handle->GetData();
		}
	}
	args.in_schema_only = file_input.schema_only;
	args.in_multi_file_scan = file_input.multi_file_scan;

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

	if (err.HasError()) {
		err.ThrowAsException();
	}

	if (args.out_column_types.empty()) {
		throw InvalidInputException("The bind callback of table function %s did not declare any result columns.",
		                            input.table_function.GetName());
	}

	// The binder hands each call site its own copy of the function, so this does not leak into other calls.
	input.table_function.order_preservation_type = args.out_order_preservation;

	result->require_rebind = args.out_require_rebind;
	result->column_types = args.out_column_types;
	result->column_names = args.out_column_names;
	return_types = std::move(args.out_column_types);
	names = std::move(args.out_column_names);
	return std::move(result);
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

	// The callback describes whole declared columns and the file_row_number virtual column, not fields extracted from
	// a column
	const auto &column_index = input.column_index;
	if (!column_index.HasPrimaryIndex() || column_index.HasChildren()) {
		return nullptr;
	}
	LogicalType type;
	column_t callback_index;
	if (column_index.IsVirtualColumn()) {
		if (!info.file_row_number ||
		    column_index.GetPrimaryIndex() != MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER) {
			return nullptr;
		}
		type = LogicalType::BIGINT;
		callback_index = CV2ScanColumnIndex(column_index.GetPrimaryIndex(), nullptr);
	} else {
		if (column_index.GetPrimaryIndex() >= data.column_types.size()) {
			return nullptr;
		}
		// nor a column the scan produces an expression for: the callback describes the column as bound
		const auto &pushed = data.pushed_expression_columns;
		if (std::find(pushed.begin(), pushed.end(), column_index.GetPrimaryIndex()) != pushed.end()) {
			return nullptr;
		}
		type = data.column_types[column_index.GetPrimaryIndex()];
		callback_index = column_index.GetPrimaryIndex();
	}

	auto result = BaseStatistics::CreateUnknown(type);
	CV2TableStatsInfo args(result);
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = data.handle ? data.handle->GetData() : nullptr;
	args.in_column_index = callback_index;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.stats_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	return result.ToUnique();
}

class CV2TableMultiColumnFilterInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	optional_ptr<Expression> in_expression;

	bool out_accepted = false;
};

static auto Convert(duckdb_v2_table_function_multi_column_filter_info_handle info) -> CV2TableMultiColumnFilterInfo * {
	return reinterpret_cast<CV2TableMultiColumnFilterInfo *>(info);
}
static auto Convert(CV2TableMultiColumnFilterInfo *info) -> duckdb_v2_table_function_multi_column_filter_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_multi_column_filter_info_handle>(info);
}

//! Asks the multi-column filter callback whether a predicate on several columns of the scan becomes a filter of the
//! scan. It is offered with each column reference reading the declared column, and only when it cannot fail and every
//! input is a declared column, as bound
static auto CV2TableAskMultiColumnFilter(ClientContext &context, const CV2TableFunctionInfo &info, void *bind_data,
                                         const LogicalGet &get, const Expression &expression) -> bool {
	if (!info.scan.multi_column_filter_cb || expression.IsVolatile() || expression.CanThrow()) {
		return false;
	}
	bool supported = true;
	unordered_set<idx_t> columns;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(expression, [&](const BoundColumnRefExpression &ref) {
		const auto &binding = ref.Binding();
		if (ref.Depth() || binding.table_index != get.table_index || !binding.column_index.IsValid() ||
		    binding.column_index.GetIndex() >= get.GetColumnIds().size()) {
			supported = false;
			return;
		}
		const auto &column = get.GetColumnIds()[binding.column_index.GetIndex()];
		if (column.IsVirtualColumn() || column.IsPushdownExtract() || column.HasChildren()) {
			supported = false;
			return;
		}
		columns.insert(column.GetPrimaryIndex());
	});
	if (!supported || columns.size() < 2) {
		return false;
	}
	auto offered = expression.Copy();
	ExpressionIterator::EnumerateExpression(offered, [&](unique_ptr<Expression> &child) {
		if (child->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return;
		}
		const auto &ref = child->Cast<BoundColumnRefExpression>();
		const auto column = get.GetColumnIds()[ref.Binding().column_index.GetIndex()].GetPrimaryIndex();
		child = make_uniq<BoundColumnRefExpression>(child->GetAlias(), child->GetReturnType(),
		                                            ColumnBinding(TableIndex(0), ProjectionIndex(column)));
	});
	CV2TableMultiColumnFilterInfo args;
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = bind_data;
	args.in_expression = offered.get();

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.scan.multi_column_filter_cb(Convert(&args), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	return args.out_accepted;
}

//! Accepts a filter expression on a single column of the scan when the function asked for them, and one on several
//! columns when its multi-column filter callback accepts it. The function only reads the filters it is offered, and
//! the engine applies them to what it produces (see CV2DataSourceInitLocal), so an expression it cannot use is still
//! evaluated.
static auto CV2TablePushdownExpression(ClientContext &context, const LogicalGet &get, Expression &expression) -> bool {
	if (!get.bind_data) {
		return false;
	}
	auto &data = get.bind_data->Cast<CV2TableFunctionData>();
	if (get.GetExpressionColumn(expression).IsValid()) {
		return data.info->scan.expression_filter_pushdown;
	}
	return CV2TableAskMultiColumnFilter(context, *data.info, data.handle ? data.handle->GetData() : nullptr, get,
	                                    expression);
}

//! The same for the scan of a multi-file function wrapping a function of the C API, asked once for all of its files
static auto CV2MultiFilePushdownExpression(ClientContext &context, const LogicalGet &get, Expression &expression)
    -> bool {
	if (!get.bind_data) {
		return false;
	}
	auto &bind_data = get.bind_data->Cast<MultiFileBindData>();
	DynamicCastCheck<TableFunctionMultiFileWrapper>(bind_data.interface.get());
	auto &wrapper = static_cast<const TableFunctionMultiFileWrapper &>(*bind_data.interface);
	auto &info = wrapper.function.function_info->Cast<CV2TableFunctionInfo>();
	if (get.GetExpressionColumn(expression).IsValid()) {
		return info.scan.expression_filter_pushdown;
	}
	// the statistics of the partitions of a file describe its columns by position, which are the columns of the scan
	// only when the files are not mapped onto an explicit schema or read by a custom multi-file reader
	if (get.function.get_multi_file_reader || !bind_data.reader_bind.schema.empty()) {
		return false;
	}
	return CV2TableAskMultiColumnFilter(context, info, nullptr, get, expression);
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
	for (auto &column : get.GetColumnIds()) {
		args.in_column_ids.push_back(CV2ScanColumnIndex(column.GetPrimaryIndex(), nullptr));
	}
	args.out_handled.resize(filters.size(), false);

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.scan.filter_pushdown_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	vector<unique_ptr<Expression>> remaining;
	for (idx_t i = 0; i < filters.size(); i++) {
		if (!args.out_handled[i]) {
			remaining.push_back(std::move(filters[i]));
		}
	}
	if (remaining.size() < filters.size()) {
		get.bind_data.write().Cast<CV2TableFunctionData>().accepted_filters = true;
	}
	filters = std::move(remaining);
}

class CV2TablePartitionStatsInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	//! The file the call describes, for a function wrapped in a multi-file function
	optional_ptr<const OpenFileInfo> in_file;
	//! Whether the callback asked which file the call describes
	bool file_requested = false;

	vector<PartitionStatistics> out_partitions;
	//! The data attached to each partition, at the same position as the partition
	vector<shared_ptr<CV2UserData>> out_partition_data;
};

static auto Convert(duckdb_v2_table_function_partition_stats_info_handle info) -> CV2TablePartitionStatsInfo * {
	return reinterpret_cast<CV2TablePartitionStatsInfo *>(info);
}
static auto Convert(CV2TablePartitionStatsInfo *info) -> duckdb_v2_table_function_partition_stats_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_partition_stats_info_handle>(info);
}

//! The statistics of the columns of a partition the partition stats callback attached data to, asked from the stats
//! callback with that data. Holds the bind data and the user data, so it may outlive the call it describes.
class CV2PartitionRowGroup final : public PartitionRowGroup {
public:
	CV2PartitionRowGroup(ClientContext &context_p, const CV2TableFunctionInfo &info_p,
	                     shared_ptr<CV2UserData> bind_data_p, vector<LogicalType> column_types_p,
	                     vector<idx_t> pushed_expression_columns_p, shared_ptr<CV2UserData> partition_data_p)
	    : context(context_p), info(info_p), user_data(info_p.user_data), bind_data(std::move(bind_data_p)),
	      column_types(std::move(column_types_p)), pushed_expression_columns(std::move(pushed_expression_columns_p)),
	      partition_data(std::move(partition_data_p)) {
	}

	unique_ptr<BaseStatistics> GetColumnStatistics(const StorageIndex &storage_index) override {
		auto column = GetColumn(storage_index.GetPrimaryIndex());
		if (!column || !column->stats) {
			return nullptr;
		}
		auto result = column->stats->ToUnique();
		if (storage_index.IsPushdownExtract() && result->GetType().IsNested()) {
			return result->PushdownExtract(storage_index.GetChildIndex(0));
		}
		return result;
	}

	bool MinMaxIsExact(const StorageIndex &storage_index) override {
		if (storage_index.IsPushdownExtract()) {
			// the callback only says whether the bounds of the whole column are exact
			return false;
		}
		auto column = GetColumn(storage_index.GetPrimaryIndex());
		return column && column->stats && column->min_max_exact;
	}

	bool HasPendingWrites() override {
		return false;
	}

private:
	struct ColumnStats {
		unique_ptr<BaseStatistics> stats;
		bool min_max_exact = false;
	};

	//! The statistics of a declared column, asked from the stats callback once
	optional_ptr<ColumnStats> GetColumn(idx_t column_index);

	ClientContext &context;
	const CV2TableFunctionInfo &info;
	shared_ptr<CV2UserData> user_data;
	shared_ptr<CV2UserData> bind_data;
	vector<LogicalType> column_types;
	//! The columns the scan produces an expression for, which the stats callback describes as bound
	vector<idx_t> pushed_expression_columns;
	shared_ptr<CV2UserData> partition_data;
	mutex lock;
	unordered_map<idx_t, unique_ptr<ColumnStats>> columns;
};

auto CV2PartitionRowGroup::GetColumn(idx_t column_index) -> optional_ptr<ColumnStats> {
	if (column_index >= column_types.size() ||
	    std::find(pushed_expression_columns.begin(), pushed_expression_columns.end(), column_index) !=
	        pushed_expression_columns.end()) {
		return nullptr;
	}
	lock_guard<mutex> guard(lock);
	auto entry = columns.find(column_index);
	if (entry != columns.end()) {
		return entry->second.get();
	}
	auto result = make_uniq<ColumnStats>();
	auto stats = BaseStatistics::CreateUnknown(column_types[column_index]);
	CV2TableStatsInfo args(stats);
	args.in_user_data = user_data ? user_data->GetData() : nullptr;
	args.in_bind_data = bind_data ? bind_data->GetData() : nullptr;
	args.in_column_index = column_index;
	args.in_partition_data = partition_data->GetData();

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.stats_cb(Convert(&args), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	result->stats = stats.ToUnique();
	result->min_max_exact = args.out_min_max_exact;
	auto &column = *result;
	columns.emplace(column_index, std::move(result));
	return column;
}

static auto CV2TableGetPartitionStats(ClientContext &context, GetPartitionStatsInput &input)
    -> vector<PartitionStatistics> {
	if (!input.bind_data) {
		return {};
	}
	const auto &bind_data = input.bind_data->Cast<CV2TableFunctionData>();
	// The engine no longer sees the predicates the scan applies itself, so it cannot count what the scan produces
	if (bind_data.accepted_filters) {
		return {};
	}
	const auto &info = *bind_data.info;

	CV2TablePartitionStatsInfo args;
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = bind_data.handle ? bind_data.handle->GetData() : nullptr;
	args.in_file = input.file;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.partition_stats_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (!input.file_is_bound && !args.file_requested) {
		// the callback described the file of the bind data, not the one asked about
		return {};
	}

	if (info.stats_cb) {
		// the stats callback describes the columns of the partitions that carry data
		for (idx_t i = 0; i < args.out_partitions.size(); i++) {
			if (args.out_partition_data[i]) {
				args.out_partitions[i].partition_row_group = make_shared_ptr<CV2PartitionRowGroup>(
				    context, info, bind_data.handle, bind_data.column_types, bind_data.pushed_expression_columns,
				    std::move(args.out_partition_data[i]));
			}
		}
	}
	return std::move(args.out_partitions);
}

class CV2TableProjectionExpressionInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;
	optional_ptr<const BoundFunctionExpression> in_expression;
	idx_t in_column_index = 0;

	bool out_accepted = false;
};

static auto Convert(duckdb_v2_table_function_projection_expression_info_handle info)
    -> CV2TableProjectionExpressionInfo * {
	return reinterpret_cast<CV2TableProjectionExpressionInfo *>(info);
}
static auto Convert(CV2TableProjectionExpressionInfo *info)
    -> duckdb_v2_table_function_projection_expression_info_handle {
	return reinterpret_cast<duckdb_v2_table_function_projection_expression_info_handle>(info);
}

//! Asks the projection expression callback whether the scan with this bind data produces the expression in place of
//! the column, and retypes the column if so
static auto CV2TableAskProjectionExpression(ClientContext &context, CV2TableFunctionData &data,
                                            const BoundFunctionExpression &expression, idx_t column) -> bool {
	const auto &info = *data.info;
	if (!info.projection_expression_cb || column >= data.column_types.size()) {
		return false;
	}
	CV2TableProjectionExpressionInfo args;
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = data.handle ? data.handle->GetData() : nullptr;
	args.in_expression = expression;
	args.in_column_index = column;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.projection_expression_cb(Convert(&args), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (!args.out_accepted) {
		return false;
	}
	data.column_types[column] = expression.GetReturnType();
	auto &pushed = data.pushed_expression_columns;
	if (std::find(pushed.begin(), pushed.end(), column) == pushed.end()) {
		pushed.push_back(column);
	}
	return true;
}

//! The projection_expression_pushdown of a scan of a function: a scalar function whose only argument is one of its
//! columns
static auto CV2TableProjectionExpressionPushdown(ClientContext &context,
                                                 const TableFunctionProjectionExpressionInput &input) -> bool {
	if (input.expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || BoundCastExpression::IsCast(input.expr)) {
		return false;
	}
	auto &expression = input.expr.Cast<BoundFunctionExpression>();
	if (expression.GetChildren().size() != 1 ||
	    expression.GetChildren()[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	const auto &column_id = input.get.GetColumnIds()[input.column_index];
	if (column_id.IsVirtualColumn() || column_id.IsPushdownExtract()) {
		return false;
	}
	// a filter of the scan reads the column as bound
	bool used_by_filter = false;
	input.get.table_filters.VisitColumns(
	    [&](ProjectionIndex column) { used_by_filter |= column == input.column_index; });
	if (used_by_filter) {
		return false;
	}
	auto &data = input.get.bind_data.write().Cast<CV2TableFunctionData>();
	return CV2TableAskProjectionExpression(context, data, expression, column_id.GetPrimaryIndex());
}

//! The same for the bind data of a file of a multi-file scan, which the wrapper checked the expression for
static auto CV2TableFileProjectionExpression(ClientContext &context, TableFunctionFileProjectionExpressionInput &input)
    -> bool {
	return CV2TableAskProjectionExpression(context, input.bind_data.Cast<CV2TableFunctionData>(), input.expression,
	                                       input.column_index);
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

//! A function with late materialization identifies its rows by their file_row_number
static auto CV2TableGetRowIdColumns(ClientContext &, optional_ptr<const FunctionData>) -> vector<column_t> {
	return {MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER};
}

//! The multi-file scan identifies a row by its file and its row number in that file
static auto CV2MultiFileGetRowIdColumns(ClientContext &, optional_ptr<const FunctionData>) -> vector<column_t> {
	return {MultiFileReader::COLUMN_IDENTIFIER_FILE_INDEX, MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER};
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

//! The virtual columns a function declared, which it produces for every call
static auto CV2TableVirtualColumns(const CV2TableFunctionInfo &info) -> virtual_column_map_t {
	virtual_column_map_t result;
	if (info.file_row_number) {
		result.insert(make_pair(MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER,
		                        TableColumn("file_row_number", LogicalType::BIGINT)));
	}
	if (info.scan.empty_column) {
		result.insert(make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN)));
	}
	for (auto &column : info.scan.custom_virtual_columns) {
		result.insert(make_pair(CV2_VIRTUAL_COLUMN_START + column.id, TableColumn(column.name, column.type)));
	}
	return result;
}

//! Registered for functions that declared virtual columns of their own, which the bind data leads back to: without
//! bind data none of them is known
static auto CV2TableGetCustomVirtualColumns(ClientContext &, optional_ptr<FunctionData> bind_data)
    -> virtual_column_map_t {
	if (!bind_data) {
		return virtual_column_map_t();
	}
	return CV2TableVirtualColumns(*bind_data->Cast<CV2TableFunctionData>().info);
}

static auto CV2TableScanGetTableEntry(optional_ptr<const FunctionData> bind_data) -> optional_ptr<TableCatalogEntry>;

class CV2TableFunction {
public:
	explicit CV2TableFunction(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and builds the table function to register on `target`.
	TableFunction Build(DatabaseInstance &target) {
		CheckRegistrationTarget(db, target, "table function");
		if (name.empty()) {
			throw InvalidInputException("Function name cannot be empty.");
		}
		if (!info.bind_cb) {
			throw InvalidInputException("Bind callback must be set for the function.");
		}
		VerifyConfiguration();
		auto function = CreateFunction(BuildSignature());
		// Only once nothing can refuse the registration: a refused one leaves the configuration as it was.
		FinishInfo(info, name);
		info.name = name;
		function.function_info = make_shared_ptr<CV2TableFunctionInfo>(std::move(info));
		return function;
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
		const auto has_virtual_columns =
		    info.file_row_number || info.scan.empty_column || !info.scan.custom_virtual_columns.empty();
		if (has_virtual_columns && !info.scan.projection_pushdown) {
			throw InvalidInputException(
			    "A table function that produces a virtual column requires projection pushdown.");
		}
		if (info.late_materialization && !info.file_row_number) {
			throw InvalidInputException("A table function with late materialization must produce the file_row_number "
			                            "virtual column, which identifies its rows.");
		}
		for (auto &column : info.scan.custom_virtual_columns) {
			if (info.file_row_number && column.name == Identifier("file_row_number")) {
				throw InvalidInputException("A table function cannot declare a virtual column named file_row_number "
				                            "next to the file_row_number virtual column.");
			}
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
		if (info.get_bind_info_cb) {
			function.get_bind_info = CV2TableGetBindInfo;
		}
		if (info.to_string_cb) {
			function.to_string = CV2TableToString;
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
		if (info.projection_expression_cb && info.scan.projection_pushdown && !info.op) {
			function.projection_expression_pushdown = CV2TableProjectionExpressionPushdown;
		}
		if (info.scan.ReadsFilters()) {
			// The engine applies the filters to what the function produces, so they only need to reach the scan
			function.filter_pushdown = true;
			if (info.scan.expression_filter_pushdown || info.scan.multi_column_filter_cb) {
				function.pushdown_expression = CV2TablePushdownExpression;
			}
		}
		if (!info.scan.custom_virtual_columns.empty()) {
			function.get_virtual_columns = CV2TableGetCustomVirtualColumns;
		} else if (info.file_row_number && info.scan.empty_column) {
			function.get_virtual_columns = CV2TableGetVirtualColumns<true, true>;
		} else if (info.file_row_number) {
			function.get_virtual_columns = CV2TableGetVirtualColumns<true, false>;
		} else if (info.scan.empty_column) {
			function.get_virtual_columns = CV2TableGetVirtualColumns<false, true>;
		}
		if (info.partition_stats_cb) {
			function.get_partition_stats = CV2TableGetPartitionStats;
		}
		if (info.late_materialization) {
			function.late_materialization = true;
			function.get_row_id_columns = CV2TableGetRowIdColumns;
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
		reject(info.partition_stats_cb, "a partition stats callback");
		reject(info.projection_expression_cb, "a projection expression callback");
		reject(info.scan.multi_column_filter_cb, "a multi-column filter callback");
		reject(info.source.claim_batch_cb, "a claim batch callback");
		reject(info.source.schedule_io_cb, "a schedule I/O callback");
		reject(info.scan.projection_pushdown, "projection pushdown");
		reject(info.file_row_number || info.scan.empty_column || !info.scan.custom_virtual_columns.empty(),
		       "virtual columns");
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

auto CV2BindTableScan(TableFunction &function, TableCatalogEntry &table, CV2TableScanBindResult bind)
    -> unique_ptr<FunctionData> {
	auto &info = function.function_info->Cast<CV2TableFunctionInfo>();
	auto result = make_uniq<CV2TableFunctionData>();
	result->info = &info;
	result->source = &info.source;
	result->scan = &info.scan;
	result->handle = std::move(bind.bind_data);
	result->cardinality = bind.cardinality;
	result->cardinality_is_exact = bind.cardinality_is_exact;
	result->cardinality_set = bind.cardinality_set;
	result->table = table;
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
		if (single_file_table) {
			// the function is built for this registration only: it is not registered on its own
			CheckRegistrationTarget(single_file_table->db, target, "single-file function");
			auto single_file = make_uniq<TableFunctionSet>(single_file_table->name);
			CV2TableFunction copy(*single_file_table);
			single_file->AddFunction(copy.Build(target));
			single_file_overloads = std::move(single_file);
		} else if (single_file_function.empty()) {
			throw InvalidInputException("The single-file function must be set for the multi-file function.");
		}
		TableFunctionMultiFileSettings settings;
		settings.reader_type = reader_type;
		if (!file_extension.empty()) {
			settings.glob_input = FileGlobInput(FileGlobOptions::FALLBACK_GLOB, file_extension);
		}
		auto single_file = SelectSingleFileFunction(std::move(single_file_overloads));
		if (single_file.function == CV2DataSourceExec && single_file.function_info) {
			auto &single_file_info = single_file.function_info->Cast<CV2TableFunctionInfo>();
			// the multi-file scan claims the batches of a C API function that scans one batch at a time
			if (single_file_info.source.claim_batch_cb) {
				settings.claim_batch = CV2DataSourceClaimBatch;
			}
			// with a schedule I/O callback the multi-file scan claims batches ahead and schedules their I/O
			if (single_file_info.source.schedule_io_cb) {
				settings.schedule_io = CV2DataSourceScheduleIO;
				settings.supports_read_ahead = [](optional_ptr<const FunctionData>) {
					return true;
				};
			}
			// a partition stats callback is told which file it describes, and reports none for a file it cannot
			settings.partition_stats_per_file = single_file_info.partition_stats_cb != nullptr;
			// the virtual columns a C API function declares are the same for every file it reads
			settings.virtual_columns = CV2TableVirtualColumns(single_file_info);
			// the wrapper offers the expressions of a single file, with the bind data of the file
			if (single_file.projection_expression_pushdown == CV2TableProjectionExpressionPushdown) {
				settings.file_projection_expression = CV2TableFileProjectionExpression;
			}
		}
		if (combine_schema_cb) {
			if (single_file.function != CV2DataSourceExec || !single_file.function_info) {
				throw InvalidInputException("The combine schema callback of multi-file function %s requires a "
				                            "single-file function created with the C API that has a data source, "
				                            "but %s is not one.",
				                            name, single_file.name);
			}
			settings.combine_schema = CV2TableCombineSchema;
			settings.combine_schema_info = make_shared_ptr<CV2CombineSchemaCallbackInfo>(combine_schema_cb, user_data);
		}
		const bool late_materialization = single_file.late_materialization;
		// the wrapper does not take over callbacks that see the bind data, so this one is set here: it looks at the
		// scan only, which the multi-file scan applies the filters to in the same way
		const bool pushdown_expression = single_file.pushdown_expression == CV2TablePushdownExpression;
		auto function = TableFunctionMultiFileWrapper::CreateFunctionSet(std::move(single_file), name, settings);
		if (late_materialization) {
			function.ApplyToFunctions(
			    [](TableFunction &overload) { overload.get_row_id_columns = CV2MultiFileGetRowIdColumns; });
		}
		if (pushdown_expression) {
			function.ApplyToFunctions(
			    [](TableFunction &overload) { overload.pushdown_expression = CV2MultiFilePushdownExpression; });
		}
		function.ApplyToFunctions([](TableFunction &overload) {
			// the multi-file reader implements these options for any reader it wraps, which declares them itself
			overload.GetSignature().ExtendTypedKwargs([](TypedKwargs &options) {
				options.Add("bound_schema", LogicalType::ANY).Add("maximum_files_for_stats", LogicalType::UBIGINT);
			});
		});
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
		    overloads->name);
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	Identifier name;
	Identifier single_file_function;
	shared_ptr<CV2UserData> user_data = nullptr;
	//! The callback that combines the schemas of the files of a scan, if set
	duckdb_v2_multi_file_function_combine_schema_callback_fn combine_schema_cb = nullptr;
	//! The single-file function when it was handed over rather than named
	unique_ptr<CV2TableFunction> single_file_table;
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

DUCKDB_V2_ERROR duckdb_v2_table_function_set_projection_pushdown(duckdb_v2_table_function_handle function, bool enable,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.scan.projection_pushdown = enable; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_late_materialization(duckdb_v2_table_function_handle function, bool enable,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.late_materialization = enable; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_expression_filter_pushdown(duckdb_v2_table_function_handle function,
                                                                        bool enable, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.scan.expression_filter_pushdown = enable; });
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

DUCKDB_V2_ERROR duckdb_v2_table_function_add_custom_virtual_column(duckdb_v2_table_function_handle function, idx_t id,
                                                                   const char *name, idx_t name_length,
                                                                   duckdb_v2_logical_type_handle type,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		if (id < DUCKDB_V2_TABLE_VIRTUAL_COLUMN_CUSTOM_START || id >= CV2_CUSTOM_VIRTUAL_COLUMN_END) {
			throw duckdb::InvalidInputException(
			    "duckdb_v2_table_function_add_custom_virtual_column: the id %llu is not at least %llu and less than "
			    "2^32",
			    id, idx_t(DUCKDB_V2_TABLE_VIRTUAL_COLUMN_CUSTOM_START));
		}
		if (name_length == 0) {
			throw duckdb::InvalidInputException(
			    "duckdb_v2_table_function_add_custom_virtual_column: the name cannot be empty");
		}
		auto column_type_ref = Convert(type);
		const auto &column_type = *column_type_ref;
		if (!column_type.IsComplete()) {
			throw duckdb::InvalidInputException("duckdb_v2_table_function_add_custom_virtual_column: the type must be "
			                                    "a fully defined concrete type");
		}
		duckdb::Identifier column_name(ConvertIdentifierName(name, name_length));
		auto &info = Convert(function)->info;
		for (auto &column : info.scan.custom_virtual_columns) {
			if (column.id == id || column.name == column_name) {
				throw duckdb::InvalidInputException("duckdb_v2_table_function_add_custom_virtual_column: the function "
				                                    "already declared a virtual column with id %llu or name \"%s\"",
				                                    id, column_name.GetIdentifierName());
			}
		}
		info.scan.custom_virtual_columns.push_back({id, std::move(column_name), column_type});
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

DUCKDB_V2_ERROR duckdb_v2_table_function_set_projection_expression_callback(
    duckdb_v2_table_function_handle function, duckdb_v2_table_function_projection_expression_callback_fn callback,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.projection_expression_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_set_multi_column_filter_callback(
    duckdb_v2_table_function_handle function, duckdb_v2_table_function_multi_column_filter_callback_fn callback,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.scan.multi_column_filter_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_multi_column_filter_get_user_data(
    duckdb_v2_table_function_multi_column_filter_info_handle info, void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_multi_column_filter_get_bind_data(
    duckdb_v2_table_function_multi_column_filter_info_handle info, void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_multi_column_filter_get_expression(
    duckdb_v2_table_function_multi_column_filter_info_handle info, duckdb_v2_expression_handle *expression,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(expression);
	*expression = nullptr;
	return WithErrorHandler(err, [&]() { *expression = Convert(Convert(info)->in_expression.get()); });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_multi_column_filter_accept(duckdb_v2_table_function_multi_column_filter_info_handle info,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->out_accepted = true; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_projection_expression_get_user_data(
    duckdb_v2_table_function_projection_expression_info_handle info, void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_projection_expression_get_bind_data(
    duckdb_v2_table_function_projection_expression_info_handle info, void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_projection_expression_get_function_name(
    duckdb_v2_table_function_projection_expression_info_handle info, const char **name, idx_t *name_length,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(
	    err, [&]() { SetStringOut(name, name_length, Convert(info)->in_expression->Function().GetName()); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_projection_expression_get_column_index(
    duckdb_v2_table_function_projection_expression_info_handle info, idx_t *index, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(index);
	return WithErrorHandler(err, [&]() { *index = Convert(info)->in_column_index; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_projection_expression_get_argument_type(
    duckdb_v2_table_function_projection_expression_info_handle info, duckdb_v2_logical_type_handle *type,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(
	    err, [&]() { *type = Convert(Convert(info)->in_expression->GetChildren()[0]->GetReturnType()); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_projection_expression_get_result_type(
    duckdb_v2_table_function_projection_expression_info_handle info, duckdb_v2_logical_type_handle *type,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() { *type = Convert(Convert(info)->in_expression->GetReturnType()); });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_projection_expression_accept(duckdb_v2_table_function_projection_expression_info_handle info,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->out_accepted = true; });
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

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_set_order_preservation(duckdb_v2_table_function_bind_info_handle info,
                                                                     DUCKDB_V2_ORDER_PRESERVATION order,
                                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->out_order_preservation = CV2ConvertOrderPreservation(order); });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_set_require_rebind(duckdb_v2_table_function_bind_info_handle info,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->out_require_rebind = true; });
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

DUCKDB_V2_ERROR duckdb_v2_table_function_stats_get_partition_data(duckdb_v2_table_function_stats_info_handle info,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_partition_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_stats_set_min_max_exact(duckdb_v2_table_function_stats_info_handle info,
                                                                 bool exact, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &args = *Convert(info);
		if (!args.in_partition_data) {
			throw duckdb::InvalidInputException("duckdb_v2_table_function_stats_set_min_max_exact: the statistics do "
			                                    "not describe a partition");
		}
		args.out_min_max_exact = exact;
	});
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
			auto function = self.Build(*context.db);
			auto signature = function.GetSignature();
			auto info = duckdb::CreateTableFunctionInfo(std::move(function));
			self.docs.AddTo(signature, info);
			info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
			auto &catalog = duckdb::Catalog::GetSystemCatalog(context);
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
		auto function = self.Build(loader.GetDatabaseInstance());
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
// Partition stats
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR
duckdb_v2_table_function_set_partition_stats_callback(duckdb_v2_table_function_handle function,
                                                      duckdb_v2_table_function_partition_stats_callback_fn callback,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.partition_stats_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partition_stats_get_user_data(duckdb_v2_table_function_partition_stats_info_handle info,
                                                       void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partition_stats_get_bind_data(duckdb_v2_table_function_partition_stats_info_handle info,
                                                       void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partition_stats_add_partition(duckdb_v2_table_function_partition_stats_info_handle info,
                                                       idx_t row_count, bool is_exact,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		duckdb::PartitionStatistics partition;
		partition.count = row_count;
		partition.count_type = is_exact ? duckdb::CountType::COUNT_EXACT : duckdb::CountType::COUNT_APPROXIMATE;
		auto &args = *Convert(info);
		idx_t row_start = 0;
		if (!args.out_partitions.empty()) {
			auto &last = args.out_partitions.back();
			row_start = last.row_start.GetIndex() + last.count;
		}
		partition.row_start = row_start;
		args.out_partitions.push_back(std::move(partition));
		args.out_partition_data.emplace_back();
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partition_stats_set_partition_data(duckdb_v2_table_function_partition_stats_info_handle info,
                                                            void *data, duckdb_v2_opaque_destroy_fn destroy,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	// owned from the start, so that it is destroyed when the call fails
	auto owned = duckdb::make_shared_ptr<CV2UserData>(data, destroy);
	return WithErrorHandler(err, [&]() {
		auto &args = *Convert(info);
		if (args.out_partitions.empty()) {
			throw duckdb::InvalidInputException(
			    "duckdb_v2_table_function_partition_stats_set_partition_data: no partition was added yet");
		}
		args.out_partition_data.back() = std::move(owned);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_table_function_partition_stats_get_file(duckdb_v2_table_function_partition_stats_info_handle info,
                                                  duckdb_v2_value_handle *file, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(file);
	*file = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &args = *Convert(info);
		if (!args.in_file) {
			throw duckdb::InvalidInputException("duckdb_v2_table_function_partition_stats_get_file: the call does not "
			                                    "describe a file of a multi-file function");
		}
		*file = Convert(new duckdb::Value(args.in_file->ToValue()));
		args.file_requested = true;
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
	return WithErrorHandler(err, [&]() {
		Convert(function)->single_file_function = duckdb::Identifier(Convert(name, name_length));
		Convert(function)->single_file_table.reset();
	});
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_set_single_file_table_function(duckdb_v2_multi_file_function_handle function,
                                                             duckdb_v2_table_function_handle table_function,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(table_function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &source = *Convert(table_function);
		CheckRegistrationTarget(source.db, self.db, "single-file function");
		self.single_file_table = duckdb::make_uniq<CV2TableFunction>(source);
		self.single_file_function = duckdb::Identifier();
	});
}

DUCKDB_V2_ERROR duckdb_v2_multi_file_function_set_user_data(duckdb_v2_multi_file_function_handle function,
                                                            duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(function)->user_data = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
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
			duckdb::optional_ptr<duckdb::CatalogEntry> single_file;
			if (!self.single_file_table) {
				single_file = catalog.GetEntry(context, duckdb::CatalogType::TABLE_FUNCTION_ENTRY,
				                               duckdb::Identifier::DefaultSchema(), self.single_file_function,
				                               duckdb::OnEntryNotFound::RETURN_NULL);
			}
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
		auto single_file = self.single_file_table
		                       ? nullptr
		                       : CopyTableFunctions(loader.TryGetTableFunction(self.single_file_function));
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

//----------------------------------------------------------------------------------------------------------------------
// Expected schema of a bind
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR
duckdb_v2_table_function_bind_get_expected_bind_data(duckdb_v2_table_function_bind_info_handle info, void **data,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_expected_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_get_file_bind_data(duckdb_v2_table_function_bind_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_file_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_is_schema_only(duckdb_v2_table_function_bind_info_handle info,
                                                             bool *schema_only, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema_only);
	return WithErrorHandler(err, [&]() { *schema_only = Convert(info)->in_schema_only; });
}

DUCKDB_V2_ERROR duckdb_v2_table_function_bind_is_multi_file_scan(duckdb_v2_table_function_bind_info_handle info,
                                                                 bool *multi_file_scan,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(multi_file_scan);
	return WithErrorHandler(err, [&]() { *multi_file_scan = Convert(info)->in_multi_file_scan; });
}

//----------------------------------------------------------------------------------------------------------------------
// Combine schema
//----------------------------------------------------------------------------------------------------------------------

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_set_combine_schema_callback(
    duckdb_v2_multi_file_function_handle function, duckdb_v2_multi_file_function_combine_schema_callback_fn callback,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->combine_schema_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_get_user_data(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_get_file_count(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->in_bind_data->size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_get_bind_data(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, idx_t index, void **data,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		auto &files = *Convert(info)->in_bind_data;
		if (index >= files.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_multi_file_function_combine_schema_get_bind_data");
		}
		auto &handle = files[index].get().Cast<CV2TableFunctionData>().handle;
		*data = handle ? handle->GetData() : nullptr;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_get_union_by_name(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, bool *union_by_name,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(union_by_name);
	return WithErrorHandler(err, [&]() { *union_by_name = Convert(info)->in_union_by_name; });
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_get_combined_column_count(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->in_types->size(); });
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_get_combined_column_type(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, idx_t index, duckdb_v2_logical_type_handle *type,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &types = *Convert(info)->in_types;
		if (index >= types.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_multi_file_function_combine_schema_get_combined_column_type");
		}
		*type = Convert(types[index]);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_get_combined_column_name(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, idx_t index, const char **name, idx_t *name_length,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &names = *Convert(info)->in_names;
		if (index >= names.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_multi_file_function_combine_schema_get_combined_column_name");
		}
		SetStringOut(name, name_length, names[index]);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_add_result_column(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, const char *name, idx_t name_length,
    duckdb_v2_logical_type_handle type, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto column_type_ref = Convert(type);
		const auto &column_type = *column_type_ref;
		if (!column_type.IsComplete()) {
			throw duckdb::InvalidInputException("Result column type must be a fully defined concrete type");
		}
		auto &combine_info = *Convert(info);
		combine_info.out_names.emplace_back(ConvertIdentifierName(name, name_length));
		combine_info.out_types.push_back(column_type);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_multi_file_function_combine_schema_set_bind_data(
    duckdb_v2_multi_file_function_combine_schema_info_handle info, duckdb_v2_opaque *data,
    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(info)->out_bind_data =
		    data->ptr ? duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals) : nullptr;
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Multi-file functions
//----------------------------------------------------------------------------------------------------------------------
