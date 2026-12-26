#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/capi_v2/capi_v2_function_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/function/aggregate_function_input.hpp"
#include "duckdb/function/aggregate_state.hpp"
#include "duckdb/function/aggregate_state_layout.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/optimizer/aggregate_rewrite.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb::capiv2 {

static auto StateConstantsEqual(const map<idx_t, Value> &a, const map<idx_t, Value> &b) -> bool {
	if (a.size() != b.size()) {
		return false;
	}
	for (auto a_it = a.begin(), b_it = b.begin(); a_it != a.end(); ++a_it, ++b_it) {
		if (a_it->first != b_it->first || a_it->second.type() != b_it->second.type() ||
		    !Value::NotDistinctFrom(a_it->second, b_it->second)) {
			return false;
		}
	}
	return true;
}

class CV2AggregateFunctionData final : public FunctionData {
public:
	// The function this call binds to. All V2 aggregates share the same C++ callbacks, so the bind data
	// must tell them apart, or different aggregates over the same arguments are merged.
	const AggregateFunctionInfo *function = nullptr;
	// The bind data set by the user
	shared_ptr<CV2UserData> handle;
	// The state type of the call site, and how the states relate to it
	LogicalType state_type;
	DUCKDB_V2_AGGREGATE_STATE_LAYOUT state_layout = DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE;
	// The values the arguments are rebound with when an exported state is read back, by argument index
	map<idx_t, Value> state_constants;
	// Whether the call is computed from the frequencies of its argument's values, and the SQL that computes it
	bool has_frequency_expression = false;
	string frequency_expression;
	// The SQL for calls with an ORDER BY, empty when the frequencies do not depend on the order
	string ordered_frequency_expression;

	auto Copy() const -> unique_ptr<FunctionData> override {
		auto copy = make_uniq<CV2AggregateFunctionData>();
		copy->function = function;
		copy->handle = handle;
		copy->state_type = state_type;
		copy->state_layout = state_layout;
		copy->state_constants = state_constants;
		copy->has_frequency_expression = has_frequency_expression;
		copy->frequency_expression = frequency_expression;
		copy->ordered_frequency_expression = ordered_frequency_expression;
		return std::move(copy);
	}

	auto Equals(const FunctionData &other) const -> bool override {
		const auto &other_data = other.Cast<CV2AggregateFunctionData>();
		if (function != other_data.function || state_layout != other_data.state_layout ||
		    state_type != other_data.state_type || !StateConstantsEqual(state_constants, other_data.state_constants) ||
		    has_frequency_expression != other_data.has_frequency_expression ||
		    frequency_expression != other_data.frequency_expression ||
		    ordered_frequency_expression != other_data.ordered_frequency_expression) {
			return false;
		}
		if (!handle && !other_data.handle) {
			return true;
		}
		return handle && other_data.handle && handle->Equals(*other_data.handle);
	}
};

class CV2AggregateBindInfo {
public:
	BindAggregateFunctionInput *in_input = nullptr;
	//! The bind data of the call site being bound, which carries its state type
	CV2AggregateFunctionData *out_data = nullptr;
};

static auto Convert(duckdb_v2_aggregate_function_bind_info_handle info) -> CV2AggregateBindInfo * {
	return reinterpret_cast<CV2AggregateBindInfo *>(info);
}
static auto Convert(CV2AggregateBindInfo *info) -> duckdb_v2_aggregate_function_bind_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_bind_info_handle>(info);
}

class CV2AggregateSizeInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	idx_t out_size = 0;
};

static auto Convert(duckdb_v2_aggregate_function_size_info_handle info) -> CV2AggregateSizeInfo * {
	return reinterpret_cast<CV2AggregateSizeInfo *>(info);
}
static auto Convert(CV2AggregateSizeInfo *info) -> duckdb_v2_aggregate_function_size_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_size_info_handle>(info);
}

class CV2AggregateInitInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	void **states = nullptr;
	idx_t state_count = 0;
};

static auto Convert(duckdb_v2_aggregate_function_init_info_handle info) -> CV2AggregateInitInfo * {
	return reinterpret_cast<CV2AggregateInitInfo *>(info);
}
static auto Convert(CV2AggregateInitInfo *info) -> duckdb_v2_aggregate_function_init_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_init_info_handle>(info);
}

class CV2AggregateUpdateInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	Vector *inputs = nullptr;
	idx_t input_count = 0;
	//! Tells the four parts of the argument list apart
	const BoundAggregateFunction *function = nullptr;
	idx_t row_count = 0;
	void **states = nullptr;
	//! Owns the memory of the states
	ArenaAllocator *arena = nullptr;
	optional_ptr<CV2Factory> factory;
};

static auto Convert(duckdb_v2_aggregate_function_update_info_handle info) -> CV2AggregateUpdateInfo * {
	return reinterpret_cast<CV2AggregateUpdateInfo *>(info);
}
static auto Convert(CV2AggregateUpdateInfo *info) -> duckdb_v2_aggregate_function_update_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_update_info_handle>(info);
}

class CV2AggregateCombineInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	void **sources = nullptr;
	void **targets = nullptr;
	idx_t state_count = 0;
	//! Owns the memory of the target states
	ArenaAllocator *arena = nullptr;
	optional_ptr<CV2Factory> factory;
};

static auto Convert(duckdb_v2_aggregate_function_combine_info_handle info) -> CV2AggregateCombineInfo * {
	return reinterpret_cast<CV2AggregateCombineInfo *>(info);
}
static auto Convert(CV2AggregateCombineInfo *info) -> duckdb_v2_aggregate_function_combine_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_combine_info_handle>(info);
}

class CV2AggregateFinalizeInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	void **states = nullptr;
	idx_t state_count = 0;
	Vector *result = nullptr;
	idx_t result_offset = 0;
	//! Set for the finalize callback only, not for the export callback
	optional_ptr<CV2Factory> factory;
};

static auto Convert(duckdb_v2_aggregate_function_finalize_info_handle info) -> CV2AggregateFinalizeInfo * {
	return reinterpret_cast<CV2AggregateFinalizeInfo *>(info);
}
static auto Convert(CV2AggregateFinalizeInfo *info) -> duckdb_v2_aggregate_function_finalize_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_finalize_info_handle>(info);
}

class CV2AggregateDestroyInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	void **states = nullptr;
	idx_t state_count = 0;
};

static auto Convert(duckdb_v2_aggregate_function_destroy_info_handle info) -> CV2AggregateDestroyInfo * {
	return reinterpret_cast<CV2AggregateDestroyInfo *>(info);
}
static auto Convert(CV2AggregateDestroyInfo *info) -> duckdb_v2_aggregate_function_destroy_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_destroy_info_handle>(info);
}

class CV2AggregateImportInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	Vector *input = nullptr;
	void **states = nullptr;
	idx_t state_count = 0;
	//! Owns the memory of the states
	ArenaAllocator *arena = nullptr;
};

static auto Convert(duckdb_v2_aggregate_function_import_info_handle info) -> CV2AggregateImportInfo * {
	return reinterpret_cast<CV2AggregateImportInfo *>(info);
}
static auto Convert(CV2AggregateImportInfo *info) -> duckdb_v2_aggregate_function_import_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_import_info_handle>(info);
}

class CV2AggregateStatsInfo {
public:
	CV2AggregateStatsInfo(const BoundAggregateFunction &function, BaseStatistics &result)
	    : function(function), result_stats(CV2Stats::Writable(result)) {
	}

	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	//! Tells the four parts of the argument list apart
	const BoundAggregateFunction &function;
	vector<CV2Stats> arg_stats;
	CV2Stats result_stats;
	//! The call site's bind data and the cardinality of its input
	optional_ptr<AggregateStatisticsInput> input;
	//! The fallibility the callback set for the call site, if any
	optional<FunctionErrors> error_mode;
	//! The aggregate the callback replaced the call site with, if any
	optional<string> replacement_name;
};

static auto Convert(duckdb_v2_aggregate_function_stats_info_handle info) -> CV2AggregateStatsInfo * {
	return reinterpret_cast<CV2AggregateStatsInfo *>(info);
}
static auto Convert(CV2AggregateStatsInfo *info) -> duckdb_v2_aggregate_function_stats_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_stats_info_handle>(info);
}

//! The state the window callbacks of one thread and partition run on. The engine creates one more per partition,
//! which holds the shared state the window init callback sets.
class CV2WindowState final : public FunctionLocalState {
public:
	//! One cursor per argument: a scan over the partition and the chunk it last read
	struct Cursor {
		ColumnDataScanState scan;
		DataChunk page;
		bool loaded = false;
	};

	//! Set by the window callbacks, or by the window init callback for the partition's state
	unique_ptr<CV2UserData> local;
	unique_ptr<CV2UserData> shared;
	//! The frames of the current window call, `frames_per_row` per row
	vector<duckdb_v2_window_frame> frames;

	auto GetCursor(const WindowPartitionInput &partition, idx_t arg_index) -> Cursor & {
		D_ASSERT(partition.inputs);
		if (partition.inputs != collection.get()) {
			cursors.clear();
			collection = partition.inputs;
		}
		if (cursors.size() <= arg_index) {
			cursors.resize(partition.column_ids.size());
		}
		auto &cursor = cursors[arg_index];
		if (!cursor) {
			cursor = make_uniq<Cursor>();
			collection->InitializeScan(cursor->scan, {partition.column_ids[arg_index]});
			collection->InitializeScanChunk(cursor->scan, cursor->page);
		}
		return *cursor;
	}

private:
	optional_ptr<const ColumnDataCollection> collection;
	vector<unique_ptr<Cursor>> cursors;
};

//! A partition as the window callbacks see it: the engine's input, read through the cursors of one state
class CV2WindowPartition {
public:
	CV2WindowPartition(const WindowPartitionInput &input, CV2WindowState &state) : input(input), state(state) {
	}

	const WindowPartitionInput &input;
	CV2WindowState &state;
};

static auto Convert(duckdb_v2_window_partition_handle partition) -> CV2WindowPartition * {
	return reinterpret_cast<CV2WindowPartition *>(partition);
}
static auto Convert(CV2WindowPartition *partition) -> duckdb_v2_window_partition_handle {
	return reinterpret_cast<duckdb_v2_window_partition_handle>(partition);
}

class CV2AggregateWindowInitInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	CV2WindowPartition *partition = nullptr;
	ArenaAllocator *arena = nullptr;
	CV2WindowState *state = nullptr;
};

static auto Convert(duckdb_v2_aggregate_function_window_init_info_handle info) -> CV2AggregateWindowInitInfo * {
	return reinterpret_cast<CV2AggregateWindowInitInfo *>(info);
}
static auto Convert(CV2AggregateWindowInitInfo *info) -> duckdb_v2_aggregate_function_window_init_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_window_init_info_handle>(info);
}

class CV2AggregateWindowInfo {
public:
	void *in_user_data = nullptr;
	void *in_bind_data = nullptr;

	CV2WindowPartition *partition = nullptr;
	ArenaAllocator *arena = nullptr;
	const CV2WindowState *shared = nullptr;
	CV2WindowState *local = nullptr;
	idx_t first_row = 0;
	idx_t row_count = 0;
	idx_t frames_per_row = 0;
	Vector *result = nullptr;
};

static auto Convert(duckdb_v2_aggregate_function_window_info_handle info) -> CV2AggregateWindowInfo * {
	return reinterpret_cast<CV2AggregateWindowInfo *>(info);
}
static auto Convert(CV2AggregateWindowInfo *info) -> duckdb_v2_aggregate_function_window_info_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_window_info_handle>(info);
}

//! The factory of a database: built-in types and casts and the casts registered on it, no catalog.
class CV2DatabaseFactory final : public CV2Factory {
public:
	explicit CV2DatabaseFactory(DatabaseInstance &db) : db(db) {
	}

	DatabaseInstance &GetDatabase() override {
		return db;
	}
	optional_ptr<ClientContext> TryGetClientContext() override {
		return nullptr;
	}
	void WithTransaction(const std::function<void(ClientContext &)> &fn) override {
		throw InvalidInputException("this requires a catalog: the factory of an aggregate callback has none");
	}

private:
	DatabaseInstance &db;
};

class CV2AggregateFunctionInfo : public AggregateFunctionInfo {
public:
	duckdb_v2_aggregate_function_bind_callback_fn bind_cb = nullptr;
	duckdb_v2_aggregate_function_size_callback_fn size_cb = nullptr;
	duckdb_v2_aggregate_function_init_callback_fn init_cb = nullptr;
	duckdb_v2_aggregate_function_update_callback_fn update_cb = nullptr;
	duckdb_v2_aggregate_function_combine_callback_fn combine_cb = nullptr;
	duckdb_v2_aggregate_function_finalize_callback_fn finalize_cb = nullptr;
	duckdb_v2_aggregate_function_destroy_callback_fn destroy_cb = nullptr;
	duckdb_v2_aggregate_function_stats_callback_fn stats_cb = nullptr;
	duckdb_v2_aggregate_function_finalize_callback_fn export_cb = nullptr;
	duckdb_v2_aggregate_function_import_callback_fn import_cb = nullptr;
	duckdb_v2_aggregate_function_window_callback_fn window_cb = nullptr;
	duckdb_v2_aggregate_function_window_init_callback_fn window_init_cb = nullptr;
	shared_ptr<CV2UserData> user_data = nullptr;
	//! The state type of every call site, unless the bind callback replaces it
	LogicalType state_type;
	DUCKDB_V2_AGGREGATE_STATE_LAYOUT state_layout = DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE;
	//! The factory of the database the function is registered on, handed to the update, combine and finalize callbacks
	shared_ptr<CV2Factory> factory;
};

static auto CheckStateLayout(DUCKDB_V2_AGGREGATE_STATE_LAYOUT layout) -> void {
	switch (layout) {
	case DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE:
	case DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE:
	case DUCKDB_V2_AGGREGATE_STATE_LAYOUT_OPTIONAL_VALUE:
	case DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM:
		return;
	default:
		throw InvalidInputException("Unknown aggregate state layout %d", static_cast<int>(layout));
	}
}

static auto BuildValueField(const LogicalType &type) -> AggregateStateField;

//! The state type to store for the layout; validates it unless the layout is NONE
static auto CheckStateType(duckdb_v2_logical_type_handle state_type, DUCKDB_V2_AGGREGATE_STATE_LAYOUT layout)
    -> LogicalType {
	if (layout == DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE) {
		return LogicalType();
	}
	if (!state_type) {
		throw InvalidInputException("A state type is required unless the state layout is NONE");
	}
	auto type_ref = Convert(state_type);
	LogicalType type = *type_ref;
	if (!type.IsComplete()) {
		throw InvalidInputException("The state type must be a fully defined concrete type, got %s", type.ToString());
	}
	if (layout != DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM) {
		BuildValueField(type);
	}
	return type;
}

//! Describes a value of the given constant-size type, laid out like the corresponding C struct
static auto BuildValueField(const LogicalType &type) -> AggregateStateField {
	AggregateStateField field;
	if (type.id() == LogicalTypeId::STRUCT) {
		field.kind = AggregateFieldKind::STRUCT;
		idx_t offset = 0;
		idx_t alignment = 1;
		for (const auto &child_type : StructType::GetChildTypes(type)) {
			auto child = BuildValueField(child_type.second);
			offset = AlignValue<idx_t>(offset, child.field_alignment);
			child.field_offset = offset;
			offset += child.field_size;
			alignment = MaxValue<idx_t>(alignment, child.field_alignment);
			field.children.push_back(std::move(child));
		}
		field.field_size = AlignValue<idx_t>(offset, alignment);
		field.field_alignment = alignment;
		return field;
	}
	if (type.InternalType() == PhysicalType::STRUCT || !TypeIsConstantSize(type.InternalType())) {
		throw InvalidInputException("The state type %s of a VALUE or OPTIONAL_VALUE state layout must have a constant "
		                            "size: use the CUSTOM layout",
		                            type.ToString());
	}
	field.field_size = GetTypeIdSize(type.InternalType());
	field.field_alignment = AggregateStateField::GetPhysicalAlignment(type);
	return field;
}

//! The field describing the states of the given layout, and the size of the C struct it describes
static auto BuildStateField(const LogicalType &type, DUCKDB_V2_AGGREGATE_STATE_LAYOUT layout, idx_t &size)
    -> AggregateStateField {
	auto value = BuildValueField(type);
	if (layout == DUCKDB_V2_AGGREGATE_STATE_LAYOUT_VALUE) {
		size = value.field_size;
		return value;
	}
	D_ASSERT(layout == DUCKDB_V2_AGGREGATE_STATE_LAYOUT_OPTIONAL_VALUE);
	// struct { T value; bool is_set; }: the flag directly follows the value
	AggregateStateField field;
	field.kind = AggregateFieldKind::OPTIONAL_VALUE;
	field.field_offset = value.field_size;
	field.field_size = value.field_size + sizeof(bool);
	size = AlignValue<idx_t>(field.field_size, value.field_alignment);
	field.children.push_back(std::move(value));
	return field;
}

static auto CV2AggregateGetStateType(AggregateLayoutInput &input) -> AggregateStateLayout {
	const auto &data = input.bind_data->Cast<CV2AggregateFunctionData>();
	D_ASSERT(data.state_layout != DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE);
	const auto state_size = AlignValue(input.function.GetStateSize(input.bind_data));
	AggregateStateLayout result;
	result.type = data.state_type;
	result.total_state_size = state_size;
	for (const auto &entry : data.state_constants) {
		result.constant_parameters.emplace(entry.first, entry.second);
	}
	if (data.state_layout == DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM) {
		// the export and import callbacks convert the states, the fields are not read
		return result;
	}
	idx_t value_size = 0;
	result.field = BuildStateField(data.state_type, data.state_layout, value_size);
	return result;
}

static auto CV2AggregateExport(Vector &state, AggregateFinalizeInputData &finalize_input_data, Vector &result,
                               idx_t count, idx_t offset) -> void;
static auto CV2AggregateImport(AggregateImportInputData &input) -> void;

//! Configures the state type of the call site on the bound function
static auto ApplyStateType(BoundAggregateFunction &function, const CV2AggregateFunctionInfo &info,
                           const CV2AggregateFunctionData &data) -> void {
	auto &callbacks = function.GetCallbacks();
	callbacks.get_state_type = nullptr;
	callbacks.export_aggregate_state = nullptr;
	callbacks.import_aggregate_state = nullptr;
	if (data.state_layout == DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE && !data.state_constants.empty()) {
		throw InvalidInputException("State constants require a state type of the call site");
	}
	switch (data.state_layout) {
	case DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE:
		return;
	case DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM:
		if (!info.export_cb || !info.import_cb) {
			throw InvalidInputException(
			    "The CUSTOM state layout requires the state export and import callbacks of the function");
		}
		callbacks.export_aggregate_state = CV2AggregateExport;
		callbacks.import_aggregate_state = CV2AggregateImport;
		break;
	default: {
		idx_t value_size = 0;
		BuildStateField(data.state_type, data.state_layout, value_size);
		const auto state_size = function.GetStateSize(&data);
		if (value_size > state_size) {
			throw InvalidInputException("The state type %s needs %llu bytes, but the state size is %llu bytes",
			                            data.state_type.ToString(), value_size, state_size);
		}
		break;
	}
	}
	callbacks.get_state_type = CV2AggregateGetStateType;
}

static auto GetUserBindData(const FunctionData *bind_data) -> void * {
	if (!bind_data) {
		return nullptr;
	}
	const auto &handle = bind_data->Cast<CV2AggregateFunctionData>().handle;
	return handle ? handle->GetData() : nullptr;
}

//! Resolves every canonical ANY parameter to the type of its argument, as the binds of core aggregates do. No cast is
//! added, and an exported state then records `f(T)`, which rebinds the ANY overload with a NULL of type T.
static auto ResolveAnyArguments(BindAggregateFunctionInput &input) -> void {
	auto &argument_types = input.GetBoundFunction().GetArguments();
	const auto &arguments = input.GetArguments();
	for (idx_t i = 0; i < argument_types.size() && i < arguments.size(); i++) {
		auto &type = argument_types[i];
		if (type.id() != LogicalTypeId::ANY || AnyType::GetTargetType(type) != LogicalType::ANY) {
			continue;
		}
		const auto &argument_type = arguments[i]->GetReturnType();
		switch (argument_type.id()) {
		case LogicalTypeId::ANY:
		case LogicalTypeId::UNKNOWN:
		case LogicalTypeId::LAMBDA:
			// an unresolved prepared parameter still fails in the argument casts, as before
			continue;
		default:
			type = argument_type;
		}
	}
}

//! Resolves the wildcard parameters to their arguments, casting an argument that resolves to another type, so that the
//! bind callback sees the arguments as the function receives them
static auto ResolveWildcardArguments(BindAggregateFunctionInput &input) -> void {
	auto &bound_function = input.GetBoundFunction();
	auto &arguments = input.GetArguments();
	auto converted = ResolveWildcardParameters(bound_function.GetName(), bound_function.GetArguments(), arguments);
	for (idx_t i = 0; i < converted.size(); i++) {
		if (converted[i]) {
			arguments[i] = BoundCastExpression::AddCastToType(input.GetClientContext(), std::move(arguments[i]),
			                                                  bound_function.GetArguments()[i]);
		}
	}
}

//! Casts the arguments of templated parameters to the types the binder bound the templates to. The engine casts the
//! arguments of an aggregate only after its bind, while the bind callback of a V2 aggregate reads the argument types
static auto CastTemplateArguments(BindAggregateFunctionInput &input) -> void {
	auto &bound_function = input.GetBoundFunction();
	auto &signature = bound_function.GetDefinition()->GetSignature();
	auto &arguments = input.GetArguments();
	auto &argument_types = bound_function.GetArguments();
	for (idx_t i = 0; i < arguments.size() && i < argument_types.size(); i++) {
		if (!GetDeclaredArgumentType(bound_function, signature, i).IsTemplated()) {
			continue;
		}
		const auto &source_type = arguments[i]->GetReturnType();
		const auto &target_type = argument_types[i];
		if (source_type.id() == LogicalTypeId::LAMBDA || source_type == target_type) {
			continue;
		}
		if (!target_type.IsComplete()) {
			if (source_type.id() == LogicalTypeId::UNKNOWN) {
				// an unresolved prepared statement parameter: the binder binds the call again once it is known
				throw ParameterNotResolvedException();
			}
			continue;
		}
		arguments[i] =
		    BoundCastExpression::AddCastToType(input.GetClientContext(), std::move(arguments[i]), target_type);
	}
}

//! Throws when the return type of the bound call is still the wildcard of the signature
static auto CheckConcreteReturnType(const BoundAggregateFunction &bound_function) -> void {
	if (IsWildcardType(bound_function.GetReturnType())) {
		throw InvalidInputException("The bind callback of %s must set a concrete return type in place of its wildcard "
		                            "return type %s",
		                            bound_function.GetName(), bound_function.GetReturnType().ToString());
	}
}

//===--------------------------------------------------------------------===//
// Frequency expressions
//===--------------------------------------------------------------------===//

//! The columns a frequency expression reads, by placeholder: the value, its frequency and, for an ordered call, its
//! smallest sort key
struct CV2FrequencyColumns {
	unique_ptr<Expression> value;
	unique_ptr<Expression> frequency;
	unique_ptr<Expression> order_key;
};

//! Binds a frequency expression. The outer binder collects its aggregates and binds the scalar functions that combine
//! them; the arguments of each aggregate are bound by an inner binder, which reads the placeholders.
class CV2FrequencyBinder final : public ExpressionBinder {
public:
	CV2FrequencyBinder(Binder &binder, ClientContext &context, const CV2FrequencyColumns &columns,
	                   optional_ptr<vector<unique_ptr<Expression>>> aggregates, TableIndex aggregate_index,
	                   optional_ptr<const Expression> filter)
	    : ExpressionBinder(binder, context), columns(columns), aggregates(aggregates), aggregate_index(aggregate_index),
	      filter(filter) {
	}

	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) override {
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::PARAMETER:
			return BindPlaceholder(expr.Cast<ParameterExpression>());
		case ExpressionClass::SUBQUERY:
			return BindResult(BinderException("a frequency expression cannot contain a subquery"));
		case ExpressionClass::WINDOW:
			return BindResult(BinderException("a frequency expression cannot contain a window function"));
		default:
			return ExpressionBinder::BindExpression(expr, depth, root_expression);
		}
	}

protected:
	BindResult BindAggregate(const FunctionExpression &expr, AggregateFunctionCatalogEntry &function,
	                         idx_t depth) override {
		if (!aggregates) {
			return BindResult(BinderException("aggregates cannot be nested in a frequency expression"));
		}
		if (expr.Distinct() || expr.Filter() || (expr.OrderBy() && !expr.OrderBy()->orders.empty()) ||
		    expr.ExportState()) {
			return BindResult(BinderException("the aggregate %s in a frequency expression cannot have DISTINCT, "
			                                  "FILTER, ORDER BY or EXPORT_STATE",
			                                  expr.FunctionName()));
		}
		CV2FrequencyBinder argument_binder(binder, context, columns, nullptr, aggregate_index, nullptr);
		vector<unique_ptr<Expression>> children;
		for (auto &argument : expr.GetArguments()) {
			if (argument.HasName()) {
				return BindResult(BinderException("the aggregate %s in a frequency expression cannot take named "
				                                  "arguments",
				                                  expr.FunctionName()));
			}
			children.push_back(argument_binder.Bind(argument.GetExpression()));
		}
		FunctionBinder function_binder(binder);
		ErrorData error;
		auto aggregate = function_binder.BindAggregateFunction(function, std::move(children), error,
		                                                       filter ? filter->Copy() : nullptr);
		if (!aggregate) {
			return BindResult(std::move(error));
		}
		// an aggregate that occurs more than once is computed once
		optional_idx index;
		for (idx_t i = 0; i < aggregates->size(); i++) {
			if ((*aggregates)[i]->Equals(*aggregate)) {
				index = i;
				break;
			}
		}
		if (!index.IsValid()) {
			index = aggregates->size();
			aggregates->push_back(std::move(aggregate));
		}
		auto &bound = *(*aggregates)[index.GetIndex()];
		return BindResult(make_uniq<BoundColumnRefExpression>(
		    bound.GetReturnType(), ColumnBinding(aggregate_index, ProjectionIndex(index.GetIndex()))));
	}

private:
	BindResult BindPlaceholder(const ParameterExpression &expr) {
		const auto &name = expr.Identifier();
		optional_ptr<const Expression> column;
		if (name == "value") {
			column = columns.value.get();
		} else if (name == "frequency") {
			column = columns.frequency.get();
		} else if (name == "order_key") {
			if (!columns.order_key) {
				return BindResult(BinderException("$order_key can only be read by the ordered frequency expression"));
			}
			column = columns.order_key.get();
		} else {
			return BindResult(BinderException("a frequency expression reads $value, $frequency and $order_key, not $%s",
			                                  name.GetIdentifierName()));
		}
		if (aggregates) {
			return BindResult(BinderException("$%s can only be read inside an aggregate", name.GetIdentifierName()));
		}
		return BindResult(column->Copy());
	}

	const CV2FrequencyColumns &columns;
	//! The aggregates of the expression, or null while binding the arguments of one of them
	optional_ptr<vector<unique_ptr<Expression>>> aggregates;
	TableIndex aggregate_index;
	//! The filter every aggregate gets
	optional_ptr<const Expression> filter;
};

//! Binds a frequency expression into the aggregates it computes and the expression that combines their results
static auto BindFrequencyExpression(ClientContext &context, const string &sql, const CV2FrequencyColumns &columns,
                                    optional_ptr<const Expression> filter, TableIndex aggregate_index,
                                    vector<unique_ptr<Expression>> &aggregates) -> unique_ptr<Expression> {
	auto parser = Parser::GetBuiltinParser();
	auto expressions = parser.ParseExpressionList(sql);
	if (expressions.size() != 1) {
		throw BinderException("a frequency expression must be a single expression");
	}
	// a binder of its own: the expression cannot see the columns of the query the call is in
	auto binder = Binder::CreateBinder(context);
	CV2FrequencyBinder expression_binder(*binder, context, columns, &aggregates, aggregate_index, filter);
	auto result = expression_binder.Bind(*expressions[0]);
	if (aggregates.empty()) {
		throw BinderException("a frequency expression must contain an aggregate");
	}
	return result;
}

//! Binds the frequency expressions of a call site against columns of the types the rewrite gives them, so that an
//! error in them fails the bind
static auto ValidateFrequencyExpressions(BindAggregateFunctionInput &input, const CV2AggregateFunctionData &data)
    -> void {
	auto &bound_function = input.GetBoundFunction();
	auto &arguments = input.GetArguments();
	try {
		if (arguments.size() != 1) {
			throw BinderException("a call with a frequency expression takes exactly one argument, not %llu",
			                      arguments.size());
		}
		// the argument is cast to the declared type after the bind
		auto value_type = bound_function.GetArguments()[0];
		if (value_type.id() == LogicalTypeId::ANY) {
			value_type = arguments[0]->GetReturnType();
		}
		const TableIndex placeholder_index(0);
		for (const bool ordered : {false, true}) {
			const auto &sql = ordered ? data.ordered_frequency_expression : data.frequency_expression;
			if (sql.empty()) {
				continue;
			}
			CV2FrequencyColumns columns;
			columns.value =
			    make_uniq<BoundColumnRefExpression>(value_type, ColumnBinding(placeholder_index, ProjectionIndex(0)));
			columns.frequency = make_uniq<BoundColumnRefExpression>(
			    LogicalType::BIGINT, ColumnBinding(placeholder_index, ProjectionIndex(1)));
			if (ordered) {
				columns.order_key = make_uniq<BoundColumnRefExpression>(
				    LogicalType::BLOB, ColumnBinding(placeholder_index, ProjectionIndex(2)));
			}
			vector<unique_ptr<Expression>> aggregates;
			auto result =
			    BindFrequencyExpression(input.GetClientContext(), sql, columns, nullptr, TableIndex(1), aggregates);
			if (result->GetReturnType() != bound_function.GetReturnType()) {
				throw BinderException("the %sfrequency expression returns %s, but the call returns %s",
				                      ordered ? "ordered " : "", result->GetReturnType().ToString(),
				                      bound_function.GetReturnType().ToString());
			}
		}
	} catch (std::exception &ex) {
		ErrorData error(ex);
		switch (error.Type()) {
		case ExceptionType::INTERRUPT:
		case ExceptionType::OUT_OF_MEMORY:
		case ExceptionType::FATAL:
		case ExceptionType::INTERNAL:
			throw;
		default:
			break;
		}
		throw BinderException("Frequency expression of aggregate %s: %s", bound_function.GetName(), error.RawMessage());
	}
}

//! Computes a call as the frequency expression over the counts of its argument's values
static auto CV2FrequencyFinalize(FrequencyAggregateFinalizeInput &input) -> FrequencyAggregateFinalizeResult {
	auto &aggregate = input.rewrite_input.aggregate;
	const auto &data = aggregate.BindInfo()->Cast<CV2AggregateFunctionData>();
	const bool ordered = input.order_key != nullptr;
	CV2FrequencyColumns columns;
	columns.value = std::move(input.value);
	columns.frequency = std::move(input.frequency);
	columns.order_key = std::move(input.order_key);
	FrequencyAggregateFinalizeResult result;
	result.result = BindFrequencyExpression(input.rewrite_input.context,
	                                        ordered ? data.ordered_frequency_expression : data.frequency_expression,
	                                        columns, input.filter.get(), input.aggregate_index, result.aggregates);
	if (result.result->GetReturnType() != aggregate.GetReturnType()) {
		throw InternalException("The frequency expression of %s returns %s, but the call returns %s",
		                        aggregate.Function().GetName(), result.result->GetReturnType().ToString(),
		                        aggregate.GetReturnType().ToString());
	}
	return result;
}

static auto CV2FrequencyRewrite(AggregateRewriteInput &input) -> unique_ptr<AggregateRewritePlan> {
	const auto &data = input.aggregate.BindInfo()->Cast<CV2AggregateFunctionData>();
	const bool retain_order = !data.ordered_frequency_expression.empty();
	return FrequencyAggregateRewrite::Create(input, true, retain_order, CV2FrequencyFinalize);
}

static auto CV2AggregateBind(BindAggregateFunctionInput &input) -> unique_ptr<FunctionData> {
	const auto &info = input.GetBoundFunction().GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	auto result = make_uniq<CV2AggregateFunctionData>();
	result->function = &info;
	result->state_type = info.state_type;
	result->state_layout = info.state_layout;
	auto &bound_function = input.GetBoundFunction();
	ResolveWildcardArguments(input);
	CastTemplateArguments(input);
	if (!info.bind_cb) {
		ResolveAnyArguments(input);
		ApplyStateType(bound_function, info, *result);
		return std::move(result);
	}

	CV2ExpressionBindInfo bind_info(bound_function, info.user_data ? info.user_data->GetData() : nullptr, input);
	CV2AggregateBindInfo result_info = {};
	result_info.in_input = &input;
	result_info.out_data = result.get();

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(input.GetClientContext());
	info.bind_cb(Convert(&bind_info), Convert(&result_info), Convert(&callback_context), &err_ptr);

	if (bind_info.out_bind_data) {
		result->handle = std::move(bind_info.out_bind_data);
	}

	if (err.HasError()) {
		err.ThrowAsException();
	}
	CheckConcreteReturnType(bound_function);
	if (result->has_frequency_expression) {
		ValidateFrequencyExpressions(input, *result);
		bound_function.SetRewriteCallback(CV2FrequencyRewrite, AggregateRewritePolicy::MANDATORY);
	}

	ResolveAnyArguments(input);
	ApplyStateType(bound_function, info, *result);
	return std::move(result);
}

static auto CV2AggregateSize(AggregateStateInput &input) -> idx_t {
	const auto &info = input.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	CV2AggregateSizeInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(input.bind_data.get());

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.size_cb(Convert(&args), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}

	return args.out_size;
}

static auto CV2AggregateInit(AggregateStateInput &input, data_ptr_t *states, idx_t count) -> void {
	const auto &info = input.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	CV2AggregateInitInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(input.bind_data.get());
	args.states = reinterpret_cast<void **>(states);
	args.state_count = count;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.init_cb(Convert(&args), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
}

static auto CV2AggregateUpdate(Vector inputs[], AggregateInputData &aggr_input_data, idx_t input_count, Vector &state,
                               idx_t count) -> void {
	const auto &info = aggr_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	// the callback expects one state per row - flatten a reference, as callers may hold on to the state buffer
	auto states = Vector::Ref(state);
	if (states.GetVectorType() != VectorType::FLAT_VECTOR) {
		states.Flatten(*FlatVector::IncrementalSelectionVector(), count);
	}

	CV2AggregateUpdateInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(aggr_input_data.bind_data.get());
	args.inputs = inputs;
	args.input_count = input_count;
	args.function = &aggr_input_data.function;
	args.row_count = count;
	args.states = FlatVector::GetDataMutableUnsafe<void *>(states);
	args.arena = &aggr_input_data.allocator;
	args.factory = info.factory.get();

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.update_cb(Convert(&args), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
}

static auto CV2AggregateCombine(Vector &state, Vector &combined, AggregateInputData &aggr_input_data, idx_t count)
    -> void {
	const auto &info = aggr_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	state.Flatten();

	CV2AggregateCombineInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(aggr_input_data.bind_data.get());
	args.sources = FlatVector::GetDataMutableUnsafe<void *>(state);
	args.targets = FlatVector::GetDataMutableUnsafe<void *>(combined);
	args.state_count = count;
	args.arena = &aggr_input_data.allocator;
	args.factory = info.factory.get();

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.combine_cb(Convert(&args), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
}

//! Callers such as the ungrouped aggregate size the result only after the finalize, but the callback writes rows
//! [offset, offset + count) through functions that check them against the vector's size
static auto SizeFinalizeResult(Vector &result, idx_t size) -> void {
	if (result.GetVectorType() != VectorType::FLAT_VECTOR || result.size() >= size ||
	    FlatVector::GetCapacity(result) < size) {
		return;
	}
	FlatVector::SetSize(result, size);
}

static auto RunFinalizeCallback(duckdb_v2_aggregate_function_finalize_callback_fn callback, Vector &state,
                                AggregateFinalizeInputData &finalize_input_data, Vector &result, idx_t count,
                                idx_t offset, bool with_factory) -> void {
	const auto &info = finalize_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	state.Flatten();
	SizeFinalizeResult(result, offset + count);

	CV2AggregateFinalizeInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(finalize_input_data.bind_data.get());
	args.states = FlatVector::GetDataMutableUnsafe<void *>(state);
	args.state_count = count;
	args.result = &result;
	args.result_offset = offset;
	if (with_factory) {
		args.factory = info.factory.get();
	}

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	callback(Convert(&args), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
}

static auto CV2AggregateFinalize(Vector &state, AggregateFinalizeInputData &finalize_input_data, Vector &result,
                                 idx_t count, idx_t offset) -> void {
	const auto &info = finalize_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();
	RunFinalizeCallback(info.finalize_cb, state, finalize_input_data, result, count, offset, true);
}

static auto CV2AggregateExport(Vector &state, AggregateFinalizeInputData &finalize_input_data, Vector &result,
                               idx_t count, idx_t offset) -> void {
	const auto &info = finalize_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();
	RunFinalizeCallback(info.export_cb, state, finalize_input_data, result, count, offset, false);
}

static auto CV2AggregateImport(AggregateImportInputData &input) -> void {
	// the import input carries no function: the bind data tells which function it belongs to
	D_ASSERT(input.bind_data);
	const auto &info = input.bind_data->Cast<CV2AggregateFunctionData>().function->Cast<CV2AggregateFunctionInfo>();

	const auto count = input.input_vec.size();
	vector<void *> states(count);
	for (idx_t i = 0; i < count; i++) {
		states[i] = input.dest_buffer + i * input.layout.total_state_size;
	}
	auto input_vector = Vector::Ref(input.input_vec);

	CV2AggregateImportInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(input.bind_data.get());
	args.input = &input_vector;
	args.states = states.data();
	args.state_count = count;
	args.arena = &input.allocator;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.import_cb(Convert(&args), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
}

static auto CV2AggregateDestroy(Vector &state, AggregateInputData &aggr_input_data, idx_t count) -> void {
	const auto &info = aggr_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	state.Flatten();

	CV2AggregateDestroyInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(aggr_input_data.bind_data.get());
	args.states = FlatVector::GetDataMutableUnsafe<void *>(state);
	args.state_count = count;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	info.destroy_cb(Convert(&args), &err_ptr);

	// The destructor path may not throw: an error reported through the slot is dropped.
}

//! Binds the aggregate `name` of the function's schema to the arguments of the call site, and swaps it in. The
//! DISTINCT, FILTER and ORDER BY of the call site stay.
static auto CV2AggregateReplaceCall(ClientContext &context, BoundAggregateExpression &expr, const string &name)
    -> void {
	auto &catalog = Catalog::GetSystemCatalog(context);
	QualifiedName qualified_name(catalog.GetName(), Identifier::DefaultSchema(), Identifier(name));
	auto &entry = catalog.GetEntry<AggregateFunctionCatalogEntry>(context, qualified_name);
	vector<unique_ptr<Expression>> children;
	for (auto &child : expr.GetChildren()) {
		children.push_back(child->Copy());
	}
	FunctionBinder binder(context);
	ErrorData error;
	auto replacement =
	    binder.BindAggregateFunction(entry, std::move(children), error, nullptr, expr.GetAggregateType());
	if (!replacement) {
		error.Throw();
	}
	if (replacement->GetReturnType() != expr.GetReturnType()) {
		throw InvalidInputException("The replacement %s of aggregate %s returns %s, but the call returns %s", name,
		                            expr.Function().GetName(), replacement->GetReturnType().ToString(),
		                            expr.GetReturnType().ToString());
	}
	expr.FunctionMutable() = replacement->Function();
	expr.BindInfoMutable() = replacement->BindInfo();
	expr.GetChildrenMutable() = std::move(replacement->GetChildrenMutable());
}

static auto CV2AggregateStats(ClientContext &context, BoundAggregateExpression &expr, AggregateStatisticsInput &input)
    -> unique_ptr<BaseStatistics> {
	const auto &function = expr.Function();
	const auto &info = function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();

	auto result = BaseStatistics::CreateUnknown(expr.GetReturnType());
	CV2AggregateStatsInfo args(function, result);
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(input.bind_data.get());
	args.input = &input;
	args.arg_stats.reserve(input.child_stats.size());
	for (const auto &child_stats : input.child_stats) {
		args.arg_stats.emplace_back(child_stats);
	}

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	info.stats_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (args.replacement_name) {
		CV2AggregateReplaceCall(context, expr, *args.replacement_name);
	}
	// the fallibility set from the statistics applies to the replacement too
	if (args.error_mode) {
		expr.FunctionMutable().SetErrorMode(*args.error_mode);
	}

	return result.ToUnique();
}

static auto CV2WindowStateInit(AggregateStateInput &) -> unique_ptr<FunctionLocalState> {
	return make_uniq<CV2WindowState>();
}

static auto CV2WindowInit(AggregateInputData &aggr_input_data, const WindowPartitionInput &partition,
                          data_ptr_t g_state) -> void {
	const auto &info = aggr_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();
	auto &state = *reinterpret_cast<CV2WindowState *>(g_state);
	CV2WindowPartition window_partition(partition, state);

	CV2AggregateWindowInitInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(aggr_input_data.bind_data.get());
	args.partition = &window_partition;
	args.arena = &aggr_input_data.allocator;
	args.state = &state;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(partition.context.client);
	info.window_init_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
}

static auto CV2WindowBatch(AggregateInputData &aggr_input_data, const WindowPartitionInput &partition,
                           const_data_ptr_t g_state, data_ptr_t l_state, const SubFrames *subframes_per_row,
                           idx_t count, Vector &result, idx_t row_idx) -> void {
	const auto &info = aggr_input_data.function.GetExtraFunctionInfo().Cast<CV2AggregateFunctionInfo>();
	auto &local = *reinterpret_cast<CV2WindowState *>(l_state);

	// Every row has as many subframes as the EXCLUDE clause asks for
	const idx_t frames_per_row = count ? subframes_per_row[0].size() : 0;
	local.frames.resize(count * frames_per_row);
	for (idx_t row = 0; row < count; row++) {
		const auto &subframes = subframes_per_row[row];
		D_ASSERT(subframes.size() == frames_per_row);
		for (idx_t frame = 0; frame < frames_per_row; frame++) {
			local.frames[row * frames_per_row + frame] = {subframes[frame].start, subframes[frame].end};
		}
	}

	// The window executor sizes the result only after the callback, which writes rows [0, count) through functions
	// that check them against the vector's size
	if (result.GetVectorType() == VectorType::FLAT_VECTOR && result.size() < count &&
	    FlatVector::GetCapacity(result) >= count) {
		FlatVector::SetSize(result, count);
	}

	CV2WindowPartition window_partition(partition, local);
	CV2AggregateWindowInfo args = {};
	args.in_user_data = info.user_data ? info.user_data->GetData() : nullptr;
	args.in_bind_data = GetUserBindData(aggr_input_data.bind_data.get());
	args.partition = &window_partition;
	args.arena = &aggr_input_data.allocator;
	args.shared = reinterpret_cast<const CV2WindowState *>(g_state);
	args.local = &local;
	args.first_row = row_idx;
	args.row_count = count;
	args.frames_per_row = frames_per_row;
	args.result = &result;

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(partition.context.client);
	info.window_cb(Convert(&args), Convert(&callback_context), &err_ptr);

	if (err.HasError()) {
		err.ThrowAsException();
	}
}

class CV2AggregateFunction {
public:
	explicit CV2AggregateFunction(DatabaseInstance &db) : db(db) {
		// The callbacks' error slots make failure part of the API contract, so the function defaults to fallible:
		// an infallible call site must never report an error, as the engine may compute it on rows it would skip.
		properties.SetFallible();
	}

	//! Validates the configuration and builds the aggregate function to register on `target`.
	AggregateFunction Build(DatabaseInstance &target) {
		CheckRegistrationTarget(db, target, "aggregate function");
		if (name.empty()) {
			throw InvalidInputException("Function name cannot be empty.");
		}
		if (!info.size_cb) {
			throw InvalidInputException("Size callback must be set for the function.");
		}
		if (!info.init_cb) {
			throw InvalidInputException("Init callback must be set for the function.");
		}
		if (!info.update_cb) {
			throw InvalidInputException("Update callback must be set for the function.");
		}
		if (!info.combine_cb) {
			throw InvalidInputException("Combine callback must be set for the function.");
		}
		if (!info.finalize_cb) {
			throw InvalidInputException("Finalize callback must be set for the function.");
		}
		if (info.window_init_cb && !info.window_cb) {
			throw InvalidInputException("A window init callback requires a window callback.");
		}

		const auto &return_type = signature.GetReturnType();

		// ANY is allowed as a placeholder return type only when a bind callback is present to resolve the actual type.
		if (return_type.id() == LogicalTypeId::ANY) {
			if (info.bind_cb == nullptr) {
				throw InvalidInputException(
				    "An ANY return type requires a bind callback to set the concrete return type.");
			}
		} else if (IsWildcardType(return_type)) {
			if (info.bind_cb == nullptr) {
				throw InvalidInputException(
				    "A wildcard return type requires a bind callback to set the concrete return type.");
			}
		} else {
			if (return_type.id() == LogicalTypeId::INVALID) {
				throw InvalidInputException("Return type must be set for the function.");
			}
			// a template is concrete once a call binds it: the parameters it occurs in determine it
			if (!IsConcreteExceptTemplates(return_type)) {
				throw InvalidInputException("Return type must be a fully defined concrete type");
			}
		}

		signature.Verify();
		RejectLambdaParameters(signature, "aggregate function");
		CheckTemplateSignature(signature);

		AggregateFunction function(name, {}, return_type, CV2AggregateSize, CV2AggregateInit, CV2AggregateUpdate,
		                           CV2AggregateCombine, CV2AggregateFinalize,
		                           FunctionNullHandling::DEFAULT_NULL_HANDLING);
		function.SetProperties(properties);
		function.GetSignature() = signature;

		// Always bound, even without a user bind callback: the bind data identifies the function (see
		// CV2AggregateFunctionData).
		function.SetBindCallback(CV2AggregateBind);
		if (info.destroy_cb) {
			function.SetStateDestructorCallback(CV2AggregateDestroy);
		}
		if (info.stats_cb) {
			function.SetStatisticsCallback(CV2AggregateStats);
		}
		if (!info.export_cb != !info.import_cb) {
			throw InvalidInputException("The state export and import callbacks must be set together.");
		}
		if (info.state_layout == DUCKDB_V2_AGGREGATE_STATE_LAYOUT_CUSTOM && !info.export_cb) {
			throw InvalidInputException("The CUSTOM state layout requires the state export and import callbacks.");
		}
		if (info.state_layout != DUCKDB_V2_AGGREGATE_STATE_LAYOUT_NONE || info.export_cb) {
			// each bound call site keeps the callback only when it has a state type, see ApplyStateType
			function.SetStructStateExport(CV2AggregateGetStateType);
		}
		if (info.window_cb) {
			function.SetInitWindowStateCallback(CV2WindowStateInit);
			function.SetWindowBatchCallback(CV2WindowBatch);
			if (info.window_init_cb) {
				function.SetWindowInitCallback(CV2WindowInit);
			}
		}
		info.factory = make_shared_ptr<CV2DatabaseFactory>(target);
		function.SetExtraFunctionInfo<CV2AggregateFunctionInfo>(std::move(info));

		return function;
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	FunctionSignature signature;
	CV2FunctionDocs docs;
	CV2AggregateFunctionInfo info;
	Identifier name;
	//! The function this one is an alias of, empty if none
	Identifier alias_of;
	AggregateFunctionProperties properties;
};

static auto Convert(duckdb_v2_aggregate_function_handle func) -> CV2AggregateFunction * {
	return reinterpret_cast<CV2AggregateFunction *>(func);
}
static auto Convert(CV2AggregateFunction *func) -> duckdb_v2_aggregate_function_handle {
	return reinterpret_cast<duckdb_v2_aggregate_function_handle>(func);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_create(duckdb_v2_factory_handle factory,
                                                    duckdb_v2_aggregate_function_handle *function,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(function);
	*function = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2AggregateFunction>(Convert(factory)->GetDatabase());
		*function = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_name(duckdb_v2_aggregate_function_handle function, const char *name,
                                                      idx_t name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(function)->name = duckdb::Identifier(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_alias_of(duckdb_v2_aggregate_function_handle function,
                                                          const char *name, idx_t name_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() {
		auto alias_of = ConvertIdentifierName(name, name_length);
		Convert(function)->alias_of = alias_of.empty() ? duckdb::Identifier() : duckdb::Identifier(alias_of);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_get_docs(duckdb_v2_aggregate_function_handle function,
                                                      duckdb_v2_function_docs_handle *docs,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(docs);
	return WithErrorHandler(err, [&]() { *docs = Convert(&Convert(function)->docs); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_get_signature(duckdb_v2_aggregate_function_handle function,
                                                           duckdb_v2_function_signature_handle *sig,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(sig);
	return WithErrorHandler(err, [&]() { *sig = Convert(&Convert(function)->signature); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_user_data(duckdb_v2_aggregate_function_handle function,
                                                           duckdb_v2_opaque *user_data,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_ARG(user_data);
	return WithErrorHandler(err, [&]() {
		Convert(function)->info.user_data =
		    duckdb::make_shared_ptr<CV2UserData>(user_data->ptr, user_data->destroy, user_data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_property(duckdb_v2_aggregate_function_handle function,
                                                          DUCKDB_V2_FUNCTION_PROPERTY_KEY key,
                                                          DUCKDB_V2_FUNCTION_PROPERTY_VALUE value,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { SetAggregateFunctionProperty(Convert(function)->properties, key, value); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_generic_property(duckdb_v2_aggregate_function_handle function,
                                                                  const char *name, idx_t name_length,
                                                                  duckdb_v2_value_handle value,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(
	    err, [&]() { SetGenericFunctionProperty(Convert(function)->properties, name, name_length, *Convert(value)); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_get_generic_property(duckdb_v2_aggregate_function_handle function,
                                                                  const char *name, idx_t name_length,
                                                                  duckdb_v2_value_handle *out_value,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(out_value);
	*out_value = nullptr;
	return WithErrorHandler(
	    err, [&]() { *out_value = GetGenericFunctionProperty(Convert(function)->properties, name, name_length); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_bind_callback(duckdb_v2_aggregate_function_handle function,
                                                               duckdb_v2_aggregate_function_bind_callback_fn callback,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.bind_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_size_callback(duckdb_v2_aggregate_function_handle function,
                                                               duckdb_v2_aggregate_function_size_callback_fn callback,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.size_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_init_callback(duckdb_v2_aggregate_function_handle function,
                                                               duckdb_v2_aggregate_function_init_callback_fn callback,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.init_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_update_callback(duckdb_v2_aggregate_function_handle function,
                                                 duckdb_v2_aggregate_function_update_callback_fn callback,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.update_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_combine_callback(duckdb_v2_aggregate_function_handle function,
                                                  duckdb_v2_aggregate_function_combine_callback_fn callback,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.combine_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_finalize_callback(duckdb_v2_aggregate_function_handle function,
                                                   duckdb_v2_aggregate_function_finalize_callback_fn callback,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.finalize_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_destroy_callback(duckdb_v2_aggregate_function_handle function,
                                                  duckdb_v2_aggregate_function_destroy_callback_fn callback,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.destroy_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_stats_callback(duckdb_v2_aggregate_function_handle function,
                                                                duckdb_v2_aggregate_function_stats_callback_fn callback,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.stats_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_set_state_type(duckdb_v2_aggregate_function_handle function,
                                                            duckdb_v2_logical_type_handle state_type,
                                                            DUCKDB_V2_AGGREGATE_STATE_LAYOUT layout,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &info = Convert(function)->info;
		CheckStateLayout(layout);
		info.state_type = CheckStateType(state_type, layout);
		info.state_layout = layout;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_state_export_callback(duckdb_v2_aggregate_function_handle function,
                                                       duckdb_v2_aggregate_function_finalize_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.export_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_state_import_callback(duckdb_v2_aggregate_function_handle function,
                                                       duckdb_v2_aggregate_function_import_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.import_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_bind_set_state_type(duckdb_v2_aggregate_function_bind_info_handle info,
                                                                 duckdb_v2_logical_type_handle state_type,
                                                                 DUCKDB_V2_AGGREGATE_STATE_LAYOUT layout,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &data = *Convert(info)->out_data;
		CheckStateLayout(layout);
		data.state_type = CheckStateType(state_type, layout);
		data.state_layout = layout;
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_bind_set_state_constant(duckdb_v2_aggregate_function_bind_info_handle info,
                                                                     idx_t index, duckdb_v2_value_handle value,
                                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &bind_info = *Convert(info);
		const auto argument_count = bind_info.in_input->GetBoundFunction().GetArguments().size();
		if (index >= argument_count) {
			throw duckdb::InvalidInputException("Argument index %llu is out of range: the call has %llu arguments",
			                                    index, argument_count);
		}
		bind_info.out_data->state_constants[index] = *Convert(value);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_bind_set_return_type(duckdb_v2_aggregate_function_bind_info_handle info,
                                                                  duckdb_v2_logical_type_handle return_type,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(return_type);
	return WithErrorHandler(err, [&]() {
		auto type = Convert(return_type);
		CheckNoWildcardType(*type, "the return type of a call");
		Convert(info)->in_input->GetBoundFunction().SetReturnType(*type);
	});
}

//! The fallibility a (key, value) pair sets, for the property setters of a call site
static auto GetCallSiteErrorMode(DUCKDB_V2_FUNCTION_PROPERTY_KEY key, DUCKDB_V2_FUNCTION_PROPERTY_VALUE value,
                                 const char *phase) -> duckdb::FunctionErrors {
	if (key != DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY) {
		throw duckdb::InvalidInputException("Only the fallibility of an aggregate function call can be set at %s time",
		                                    phase);
	}
	duckdb::AggregateFunctionProperties props;
	SetAggregateFunctionProperty(props, key, value);
	return props.GetErrorMode();
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_bind_set_property(duckdb_v2_aggregate_function_bind_info_handle info,
                                                               DUCKDB_V2_FUNCTION_PROPERTY_KEY key,
                                                               DUCKDB_V2_FUNCTION_PROPERTY_VALUE value,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto error_mode = GetCallSiteErrorMode(key, value, "bind");
		Convert(info)->in_input->GetBoundFunction().SetErrorMode(error_mode);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_bind_set_frequency_expression(
    duckdb_v2_aggregate_function_bind_info_handle info, const char *expression, idx_t expression_length,
    const char *ordered_expression, idx_t ordered_expression_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(expression, expression_length);
	DUCKDB_CHECK_STR_ARG(ordered_expression, ordered_expression_length);
	return WithErrorHandler(err, [&]() {
		auto &data = *Convert(info)->out_data;
		if (expression_length == 0) {
			throw duckdb::InvalidInputException("The frequency expression cannot be empty");
		}
		if (data.has_frequency_expression) {
			throw duckdb::InvalidInputException("The frequency expression of the call site was already set");
		}
		data.has_frequency_expression = true;
		data.frequency_expression = duckdb::string(expression, expression_length);
		data.ordered_frequency_expression =
		    duckdb::string(ordered_expression ? ordered_expression : "", ordered_expression_length);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_size_get_user_data(duckdb_v2_aggregate_function_size_info_handle info,
                                                                void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_size_get_bind_data(duckdb_v2_aggregate_function_size_info_handle info,
                                                                void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_size_set_state_size(duckdb_v2_aggregate_function_size_info_handle info,
                                                                 idx_t size, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->out_size = size; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_init_get_user_data(duckdb_v2_aggregate_function_init_info_handle info,
                                                                void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_init_get_bind_data(duckdb_v2_aggregate_function_init_info_handle info,
                                                                void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_init_get_state_count(duckdb_v2_aggregate_function_init_info_handle info,
                                                                  idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->state_count; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_init_get_states(duckdb_v2_aggregate_function_init_info_handle info,
                                                             void ***states, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(states);
	return WithErrorHandler(err, [&]() { *states = Convert(info)->states; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_update_get_user_data(duckdb_v2_aggregate_function_update_info_handle info,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_update_get_bind_data(duckdb_v2_aggregate_function_update_info_handle info,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_update_get_row_count(duckdb_v2_aggregate_function_update_info_handle info,
                                                                  idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->row_count; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_update_get_arg_count(duckdb_v2_aggregate_function_update_info_handle info,
                                                                  idx_t *positional_fixed, idx_t *positional_variadic,
                                                                  idx_t *named_fixed, idx_t *named_variadic,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &function = *Convert(info)->function;
		if (positional_fixed) {
			*positional_fixed = function.GetStandardArgumentCount();
		}
		if (positional_variadic) {
			*positional_variadic = function.GetVarArgsCount();
		}
		if (named_fixed) {
			*named_fixed = function.GetKeywordOnlyArgumentCount();
		}
		if (named_variadic) {
			*named_variadic = function.GetKwargsCount();
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_update_get_arg(duckdb_v2_aggregate_function_update_info_handle info,
                                                            idx_t index, duckdb_v2_vector_handle *vector,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(vector);
	return WithErrorHandler(err, [&]() {
		auto &update_info = *Convert(info);
		if (index >= update_info.input_count) {
			throw duckdb::InvalidInputException("Index out of bounds in duckdb_v2_aggregate_function_update_get_arg");
		}
		*vector = Convert(&update_info.inputs[index]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_update_get_states(duckdb_v2_aggregate_function_update_info_handle info,
                                                               void ***states, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(states);
	return WithErrorHandler(err, [&]() { *states = Convert(info)->states; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_update_get_factory(duckdb_v2_aggregate_function_update_info_handle info,
                                                duckdb_v2_factory_handle *out_factory,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(out_factory);
	*out_factory = nullptr;
	return WithErrorHandler(err, [&]() { *out_factory = Convert(Convert(info)->factory.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_update_get_arena(duckdb_v2_aggregate_function_update_info_handle info,
                                                              duckdb_v2_arena_handle *arena,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(arena);
	*arena = nullptr;
	return WithErrorHandler(err, [&]() { *arena = reinterpret_cast<duckdb_v2_arena_handle>(Convert(info)->arena); });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_combine_get_user_data(duckdb_v2_aggregate_function_combine_info_handle info, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_combine_get_bind_data(duckdb_v2_aggregate_function_combine_info_handle info, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_combine_get_state_count(duckdb_v2_aggregate_function_combine_info_handle info,
                                                     idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->state_count; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_combine_get_sources(duckdb_v2_aggregate_function_combine_info_handle info,
                                                                 void ***states, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(states);
	return WithErrorHandler(err, [&]() { *states = Convert(info)->sources; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_combine_get_targets(duckdb_v2_aggregate_function_combine_info_handle info,
                                                                 void ***states, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(states);
	return WithErrorHandler(err, [&]() { *states = Convert(info)->targets; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_combine_get_factory(duckdb_v2_aggregate_function_combine_info_handle info,
                                                 duckdb_v2_factory_handle *out_factory,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(out_factory);
	*out_factory = nullptr;
	return WithErrorHandler(err, [&]() { *out_factory = Convert(Convert(info)->factory.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_combine_get_arena(duckdb_v2_aggregate_function_combine_info_handle info,
                                                               duckdb_v2_arena_handle *arena,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(arena);
	*arena = nullptr;
	return WithErrorHandler(err, [&]() { *arena = reinterpret_cast<duckdb_v2_arena_handle>(Convert(info)->arena); });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_finalize_get_user_data(duckdb_v2_aggregate_function_finalize_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_finalize_get_bind_data(duckdb_v2_aggregate_function_finalize_info_handle info, void **data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_finalize_get_state_count(duckdb_v2_aggregate_function_finalize_info_handle info,
                                                      idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->state_count; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_finalize_get_states(duckdb_v2_aggregate_function_finalize_info_handle info, void ***states,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(states);
	return WithErrorHandler(err, [&]() { *states = Convert(info)->states; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_finalize_get_result(duckdb_v2_aggregate_function_finalize_info_handle info,
                                                 duckdb_v2_vector_handle *vector, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(vector);
	return WithErrorHandler(err, [&]() { *vector = Convert(Convert(info)->result); });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_finalize_get_result_offset(duckdb_v2_aggregate_function_finalize_info_handle info,
                                                        idx_t *offset, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(offset);
	return WithErrorHandler(err, [&]() { *offset = Convert(info)->result_offset; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_finalize_get_factory(duckdb_v2_aggregate_function_finalize_info_handle info,
                                                  duckdb_v2_factory_handle *out_factory,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(out_factory);
	*out_factory = nullptr;
	return WithErrorHandler(err, [&]() {
		auto factory = Convert(info)->factory;
		if (!factory) {
			throw duckdb::InvalidInputException("a factory is only available to the finalize callback, not to export");
		}
		*out_factory = Convert(factory.get());
	});
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_destroy_get_user_data(duckdb_v2_aggregate_function_destroy_info_handle info, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_destroy_get_bind_data(duckdb_v2_aggregate_function_destroy_info_handle info, void **data,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_destroy_get_state_count(duckdb_v2_aggregate_function_destroy_info_handle info,
                                                     idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->state_count; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_destroy_get_states(duckdb_v2_aggregate_function_destroy_info_handle info,
                                                                void ***states, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(states);
	return WithErrorHandler(err, [&]() { *states = Convert(info)->states; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_import_get_user_data(duckdb_v2_aggregate_function_import_info_handle info,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_import_get_bind_data(duckdb_v2_aggregate_function_import_info_handle info,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_import_get_state_count(duckdb_v2_aggregate_function_import_info_handle info, idx_t *count,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->state_count; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_import_get_states(duckdb_v2_aggregate_function_import_info_handle info,
                                                               void ***states, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(states);
	return WithErrorHandler(err, [&]() { *states = Convert(info)->states; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_import_get_input(duckdb_v2_aggregate_function_import_info_handle info,
                                                              duckdb_v2_vector_handle *vector,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(vector);
	return WithErrorHandler(err, [&]() { *vector = Convert(Convert(info)->input); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_import_get_arena(duckdb_v2_aggregate_function_import_info_handle info,
                                                              duckdb_v2_arena_handle *arena,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(arena);
	*arena = nullptr;
	return WithErrorHandler(err, [&]() { *arena = reinterpret_cast<duckdb_v2_arena_handle>(Convert(info)->arena); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_get_user_data(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_get_bind_data(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                 void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_get_arg_count(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                 idx_t *positional_fixed, idx_t *positional_variadic,
                                                                 idx_t *named_fixed, idx_t *named_variadic,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		auto &function = Convert(info)->function;
		if (positional_fixed) {
			*positional_fixed = function.GetStandardArgumentCount();
		}
		if (positional_variadic) {
			*positional_variadic = function.GetVarArgsCount();
		}
		if (named_fixed) {
			*named_fixed = function.GetKeywordOnlyArgumentCount();
		}
		if (named_variadic) {
			*named_variadic = function.GetKwargsCount();
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_get_arg_stats(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                 idx_t index, duckdb_v2_stats_handle *stats,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(stats);
	return WithErrorHandler(err, [&]() {
		auto &stats_info = *Convert(info);
		if (index >= stats_info.arg_stats.size()) {
			throw duckdb::InvalidInputException(
			    "Index out of bounds in duckdb_v2_aggregate_function_stats_get_arg_stats");
		}
		*stats = Convert(&stats_info.arg_stats[index]);
	});
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_stats_get_max_cardinality(duckdb_v2_aggregate_function_stats_info_handle info,
                                                       bool *has_max_cardinality, idx_t *max_cardinality,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(has_max_cardinality);
	DUCKDB_CHECK_ARG(max_cardinality);
	return WithErrorHandler(err, [&]() {
		auto node_stats = Convert(info)->input->node_stats;
		*has_max_cardinality = node_stats && node_stats->has_max_cardinality;
		if (*has_max_cardinality) {
			*max_cardinality = node_stats->max_cardinality;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_set_bind_data(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                 duckdb_v2_opaque *data,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		auto &stats_info = *Convert(info);
		// Every V2 call site carries bind data, which tells the aggregates apart; only the user's part is replaced
		auto &bind_data = stats_info.input->bind_data.write().Cast<CV2AggregateFunctionData>();
		bind_data.handle =
		    data->ptr ? duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals) : nullptr;
		stats_info.in_bind_data = data->ptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_get_result_stats(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                    duckdb_v2_stats_handle *stats,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(stats);
	return WithErrorHandler(err, [&]() { *stats = Convert(&Convert(info)->result_stats); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_replace_call(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                const char *name, idx_t name_length,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() {
		auto function_name = ConvertIdentifierName(name, name_length);
		if (function_name.empty()) {
			throw duckdb::InvalidInputException("The name of the replacement aggregate cannot be empty");
		}
		auto &stats_info = *Convert(info);
		if (stats_info.replacement_name) {
			throw duckdb::InvalidInputException("The call site is already replaced with %s",
			                                    *stats_info.replacement_name);
		}
		stats_info.replacement_name = duckdb::string(function_name);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_stats_set_property(duckdb_v2_aggregate_function_stats_info_handle info,
                                                                DUCKDB_V2_FUNCTION_PROPERTY_KEY key,
                                                                DUCKDB_V2_FUNCTION_PROPERTY_VALUE value,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() { Convert(info)->error_mode = GetCallSiteErrorMode(key, value, "statistics"); });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_window_callback(duckdb_v2_aggregate_function_handle function,
                                                 duckdb_v2_aggregate_function_window_callback_fn callback,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.window_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_set_window_init_callback(duckdb_v2_aggregate_function_handle function,
                                                      duckdb_v2_aggregate_function_window_init_callback_fn callback,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() { Convert(function)->info.window_init_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_init_get_user_data(duckdb_v2_aggregate_function_window_init_info_handle info,
                                                       void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_init_get_bind_data(duckdb_v2_aggregate_function_window_init_info_handle info,
                                                       void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_init_get_partition(duckdb_v2_aggregate_function_window_init_info_handle info,
                                                       duckdb_v2_window_partition_handle *partition,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(partition);
	*partition = nullptr;
	return WithErrorHandler(err, [&]() { *partition = Convert(Convert(info)->partition); });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_init_get_arena(duckdb_v2_aggregate_function_window_init_info_handle info,
                                                   duckdb_v2_arena_handle *arena, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(arena);
	*arena = nullptr;
	return WithErrorHandler(err, [&]() { *arena = reinterpret_cast<duckdb_v2_arena_handle>(Convert(info)->arena); });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_init_set_shared_state(duckdb_v2_aggregate_function_window_init_info_handle info,
                                                          duckdb_v2_opaque *state, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		Convert(info)->state->shared = duckdb::make_uniq<CV2UserData>(state->ptr, state->destroy, state->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_window_get_user_data(duckdb_v2_aggregate_function_window_info_handle info,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_user_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_window_get_bind_data(duckdb_v2_aggregate_function_window_info_handle info,
                                                                  void **data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->in_bind_data; });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_window_get_partition(duckdb_v2_aggregate_function_window_info_handle info,
                                                                  duckdb_v2_window_partition_handle *partition,
                                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(partition);
	*partition = nullptr;
	return WithErrorHandler(err, [&]() { *partition = Convert(Convert(info)->partition); });
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_get_shared_state(duckdb_v2_aggregate_function_window_info_handle info,
                                                     const void **state, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		auto shared = Convert(info)->shared;
		*state = shared && shared->shared ? shared->shared->GetData() : nullptr;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_get_local_state(duckdb_v2_aggregate_function_window_info_handle info, void **state,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		auto &local = Convert(info)->local->local;
		*state = local ? local->GetData() : nullptr;
	});
}

DUCKDB_V2_ERROR
duckdb_v2_aggregate_function_window_set_local_state(duckdb_v2_aggregate_function_window_info_handle info,
                                                    duckdb_v2_opaque *state, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		Convert(info)->local->local = duckdb::make_uniq<CV2UserData>(state->ptr, state->destroy, state->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_window_get_arena(duckdb_v2_aggregate_function_window_info_handle info,
                                                              duckdb_v2_arena_handle *arena,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(arena);
	*arena = nullptr;
	return WithErrorHandler(err, [&]() { *arena = reinterpret_cast<duckdb_v2_arena_handle>(Convert(info)->arena); });
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_window_get_rows(duckdb_v2_aggregate_function_window_info_handle info,
                                                             idx_t *first_row, idx_t *row_count,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		if (first_row) {
			*first_row = Convert(info)->first_row;
		}
		if (row_count) {
			*row_count = Convert(info)->row_count;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_window_get_frames(duckdb_v2_aggregate_function_window_info_handle info,
                                                               const duckdb_v2_window_frame **frames,
                                                               idx_t *frames_per_row,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(frames);
	DUCKDB_CHECK_ARG(frames_per_row);
	return WithErrorHandler(err, [&]() {
		auto &window_info = *Convert(info);
		*frames = window_info.local->frames.data();
		*frames_per_row = window_info.frames_per_row;
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_window_get_result(duckdb_v2_aggregate_function_window_info_handle info,
                                                               duckdb_v2_vector_handle *vector,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(vector);
	return WithErrorHandler(err, [&]() { *vector = Convert(Convert(info)->result); });
}

DUCKDB_V2_ERROR duckdb_v2_window_partition_get_info(duckdb_v2_window_partition_handle partition,
                                                    duckdb_v2_window_partition_info *out_info,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(partition);
	DUCKDB_CHECK_ARG(out_info);
	return WithErrorHandler(err, [&]() {
		const auto &input = Convert(partition)->input;
		out_info->row_count = input.count;
		out_info->frame_begin_min = input.stats[0].begin;
		out_info->frame_begin_max = input.stats[0].end;
		out_info->frame_end_min = input.stats[1].begin;
		out_info->frame_end_max = input.stats[1].end;
		out_info->filter = input.filter_mask.GetData();
	});
}

DUCKDB_V2_ERROR duckdb_v2_window_partition_get_input(duckdb_v2_window_partition_handle partition, idx_t arg_index,
                                                     idx_t row, duckdb_v2_vector_handle *vector, idx_t *chunk_start,
                                                     idx_t *chunk_count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(partition);
	DUCKDB_CHECK_ARG(vector);
	*vector = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &window_partition = *Convert(partition);
		const auto &input = window_partition.input;
		if (arg_index >= input.column_ids.size()) {
			throw duckdb::InvalidInputException("Argument index %llu is out of range: the aggregate has %llu arguments",
			                                    arg_index, input.column_ids.size());
		}
		if (row >= input.count) {
			throw duckdb::InvalidInputException("Row %llu is out of range: the partition has %llu rows", row,
			                                    input.count);
		}
		auto &cursor = window_partition.state.GetCursor(input, arg_index);
		if (!cursor.loaded || row < cursor.scan.current_row_index || row >= cursor.scan.next_row_index) {
			input.inputs->Seek(row, cursor.scan, cursor.page);
			cursor.loaded = true;
		}
		*vector = Convert(&cursor.page.data[0]);
		if (chunk_start) {
			*chunk_start = cursor.scan.current_row_index;
		}
		if (chunk_count) {
			*chunk_count = cursor.scan.next_row_index - cursor.scan.current_row_index;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_register_aggregate_function(duckdb_v2_connection_handle conn,
                                                                 duckdb_v2_aggregate_function_handle function,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &context = *Convert(conn)->context;
		context.RunFunctionInTransaction([&]() {
			auto &self = *Convert(function);
			auto info = duckdb::CreateAggregateFunctionInfo(self.Build(*context.db));
			self.docs.AddTo(self.signature, info);
			info.alias_of = self.alias_of;
			info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
			auto &catalog = duckdb::Catalog::GetSystemCatalog(context);
			catalog.CreateFunction(context, info);
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_aggregate_function(duckdb_v2_extension_handle extension,
                                                                duckdb_v2_aggregate_function_handle function,
                                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(function);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(function);
		auto &loader = GetExtensionLoader(extension);
		duckdb::CreateAggregateFunctionInfo info(self.Build(loader.GetDatabaseInstance()));
		self.docs.AddTo(self.signature, info);
		info.alias_of = self.alias_of;
		info.on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
		loader.RegisterFunction(std::move(info));
	});
}

DUCKDB_V2_ERROR duckdb_v2_aggregate_function_destroy(duckdb_v2_aggregate_function_handle *function) {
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
