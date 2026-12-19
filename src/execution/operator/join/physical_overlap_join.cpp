#include "duckdb/execution/operator/join/physical_overlap_join.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/flat_rtree.hpp"
#include "duckdb/common/types/row/tuple_data_collection.hpp"
#include "duckdb/common/types/row/tuple_data_iterator.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/operator/join/outer_join_marker.hpp"
#include "duckdb/execution/operator/join/physical_comparison_join.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_set.hpp"

#include <cmath>
#include <limits>

namespace duckdb {

using OverlapJoinTree = FlatRTree<data_ptr_t>;

static constexpr idx_t OVERLAP_JOIN_NODE_SIZE = 32;

PhysicalOverlapJoin::PhysicalOverlapJoin(PhysicalPlan &physical_plan, LogicalOperator &op, PhysicalOperator &left,
                                         PhysicalOperator &right, unique_ptr<Expression> condition_p,
                                         JoinType join_type, idx_t estimated_cardinality,
                                         unique_ptr<Expression> probe_box_p, unique_ptr<Expression> build_box_p,
                                         double expand_p, unique_ptr<OverlapJoinPushdownInfo> pushdown_p)
    : PhysicalJoin(physical_plan, op, PhysicalOperatorType::OVERLAP_JOIN, join_type, estimated_cardinality),
      condition(std::move(condition_p)), probe_box(std::move(probe_box_p)), build_box(std::move(build_box_p)),
      expand(expand_p), pushdown(std::move(pushdown_p)) {
	children.push_back(left);
	children.push_back(right);
	D_ASSERT(join_type == JoinType::INNER || join_type == JoinType::LEFT || join_type == JoinType::RIGHT ||
	         join_type == JoinType::OUTER);
	// the output references the build side collection: caching would copy every match
	caching_supported = false;

	const auto valid_box = IsBoxType(build_box->GetReturnType(), dimensions);
	D_ASSERT(valid_box);
	(void)valid_box;

	auto layout_types = right.GetTypes();
	for (idx_t i = 0; i < 2 * dimensions; i++) {
		layout_types.push_back(LogicalType::FLOAT);
	}
	if (PropagatesBuildSide(join_type)) {
		layout_types.push_back(LogicalType::BOOLEAN);
	}
	layout = make_shared_ptr<TupleDataLayout>();
	layout->Initialize(std::move(layout_types), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
}

InsertionOrderPreservingMap<string> PhysicalOverlapJoin::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Join Type"] = EnumUtil::ToString(join_type);
	result["Condition"] = condition->GetName().GetIdentifierName();
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

//===--------------------------------------------------------------------===//
// Matching
//===--------------------------------------------------------------------===//
optional<OverlapJoinMatch> PhysicalOverlapJoin::Match(ClientContext &context, const Expression &conjunct,
                                                      const SideFunction &get_side) {
	if (conjunct.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
	    conjunct.GetReturnType().id() != LogicalTypeId::BOOLEAN) {
		return nullopt;
	}
	auto &predicate = conjunct.Cast<BoundFunctionExpression>();
	auto &definition = predicate.Function().GetDefinition();
	if (!definition || !definition->GetOverlapPredicate()) {
		return nullopt;
	}
	auto &info = definition->GetOverlapPredicate();
	auto &children = predicate.GetChildren();
	if (children.size() < 2) {
		return nullopt;
	}
	const auto first_side = get_side(*children[0]);
	const auto second_side = get_side(*children[1]);
	idx_t probe_argument;
	if (first_side == JoinSide::LEFT && second_side == JoinSide::RIGHT) {
		probe_argument = 0;
	} else if (first_side == JoinSide::RIGHT && second_side == JoinSide::LEFT) {
		probe_argument = 1;
	} else {
		return nullopt;
	}

	double expand = 0;
	if (info->expand_argument.IsValid()) {
		const auto expand_argument = info->expand_argument.GetIndex();
		if (expand_argument < 2 || expand_argument >= children.size() || !children[expand_argument]->IsFoldable()) {
			return nullopt;
		}
		Value value;
		if (!ExpressionExecutor::TryEvaluateScalar(context, *children[expand_argument], value)) {
			return nullopt;
		}
		auto as_double = value.DefaultTryCastAs(LogicalType::DOUBLE);
		if (!as_double || as_double->IsNull()) {
			return nullopt;
		}
		expand = as_double->GetValue<double>();
		if (!std::isfinite(expand) || expand < 0) {
			return nullopt;
		}
	}
	return OverlapJoinMatch {predicate, info, probe_argument, 1 - probe_argument, expand};
}

bool PhysicalOverlapJoin::IsBoxType(const LogicalType &type, idx_t &dimensions) {
	if (type.id() != LogicalTypeId::STRUCT) {
		return false;
	}
	auto &fields = StructType::GetChildTypes(type);
	if (fields.empty() || fields.size() % 2 != 0 || fields.size() / 2 > MAX_DIMENSIONS) {
		return false;
	}
	for (auto &field : fields) {
		if (field.second.id() != LogicalTypeId::FLOAT && field.second.id() != LogicalTypeId::DOUBLE) {
			return false;
		}
	}
	dimensions = fields.size() / 2;
	return true;
}

//! Binds a function declared by an overlap predicate, by object or by name in the schema of the predicate
static unique_ptr<Expression> BindDeclaredFunction(ClientContext &context, const OverlapJoinMatch &match,
                                                   const Identifier &name,
                                                   const shared_ptr<const ScalarFunction> &function,
                                                   vector<unique_ptr<Expression>> children) {
	if (!function && name.empty()) {
		return nullptr;
	}
	FunctionBinder binder(context);
	try {
		if (function) {
			return binder.BindScalarFunction(function, std::move(children));
		}
		auto &definition = *match.predicate.get().Function().GetDefinition();
		auto schema = definition.GetSchemaName().empty() ? Identifier::DefaultSchema() : definition.GetSchemaName();
		ErrorData error;
		return binder.BindScalarFunction(schema, name, std::move(children), error);
	} catch (std::exception &) {
		// the function does not exist or does not take the arguments: there is nothing to bind
		return nullptr;
	}
}

unique_ptr<Expression> PhysicalOverlapJoin::BindBox(ClientContext &context, const OverlapJoinMatch &match,
                                                    unique_ptr<Expression> key) {
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(key));
	auto result = BindDeclaredFunction(context, match, match.info->box_function_name, match.info->box_function,
	                                   std::move(children));
	idx_t dimensions;
	if (!result || !IsBoxType(result->GetReturnType(), dimensions) || result->IsVolatile()) {
		return nullptr;
	}
	return result;
}

//! A box of type `box_type` with the given coordinates
static Value MakeBox(const LogicalType &box_type, const vector<double> &coordinates) {
	auto &fields = StructType::GetChildTypes(box_type);
	vector<Value> values;
	for (idx_t c = 0; c < fields.size(); c++) {
		values.push_back(Value::DOUBLE(coordinates[c]).DefaultCastAs(fields[c].second));
	}
	return Value::STRUCT(box_type, std::move(values));
}

unique_ptr<Expression> PhysicalOverlapJoin::BindFilter(ClientContext &context, const OverlapJoinMatch &match,
                                                       unique_ptr<Expression> key, const LogicalType &box_type) {
	// bound with a placeholder box: a NULL constant would fold the call
	auto placeholder = MakeBox(box_type, vector<double>(StructType::GetChildCount(box_type), 0));
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(key));
	children.push_back(make_uniq<BoundConstantExpression>(std::move(placeholder)));
	auto result = BindDeclaredFunction(context, match, match.info->filter_function_name, match.info->filter_function,
	                                   std::move(children));
	if (!result || result->GetReturnType().id() != LogicalTypeId::BOOLEAN || result->IsVolatile() ||
	    result->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
	    result->Cast<BoundFunctionExpression>().GetChildren().size() != 2) {
		return nullptr;
	}
	return result;
}

static void GetConjuncts(const Expression &condition, vector<reference<const Expression>> &conjuncts) {
	if (condition.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		for (auto &child : condition.Cast<BoundConjunctionExpression>().GetChildren()) {
			GetConjuncts(*child, conjuncts);
		}
		return;
	}
	conjuncts.push_back(condition);
}

unique_ptr<OverlapJoinPlan> PhysicalOverlapJoin::PlanCondition(ClientContext &context, const Expression &condition,
                                                               const SideFunction &get_side,
                                                               const KeyFunction &build_key) {
	vector<reference<const Expression>> conjuncts;
	GetConjuncts(condition, conjuncts);
	for (idx_t conjunct_index = 0; conjunct_index < conjuncts.size(); conjunct_index++) {
		auto match = Match(context, conjuncts[conjunct_index].get(), get_side);
		if (!match) {
			continue;
		}
		auto &arguments = match->predicate.get().GetChildren();
		auto probe_box = BindBox(context, *match, arguments[match->probe_argument]->Copy());
		auto build_box = BindBox(context, *match, build_key(*arguments[match->build_argument]));
		idx_t probe_dimensions = 0;
		idx_t build_dimensions = 0;
		if (!probe_box || !build_box || !IsBoxType(probe_box->GetReturnType(), probe_dimensions) ||
		    !IsBoxType(build_box->GetReturnType(), build_dimensions) || probe_dimensions != build_dimensions) {
			continue;
		}
		return make_uniq<OverlapJoinPlan>(*match, conjunct_index, std::move(probe_box), std::move(build_box));
	}
	return nullptr;
}

//===--------------------------------------------------------------------===//
// Boxes
//===--------------------------------------------------------------------===//
static float RoundDown(double value) {
	if (std::isnan(value)) {
		return std::numeric_limits<float>::quiet_NaN();
	}
	if (value > static_cast<double>(NumericLimits<float>::Maximum())) {
		return NumericLimits<float>::Maximum();
	}
	if (value < static_cast<double>(NumericLimits<float>::Minimum())) {
		return -std::numeric_limits<float>::infinity();
	}
	auto result = static_cast<float>(value);
	if (static_cast<double>(result) > value) {
		result = std::nextafter(result, -std::numeric_limits<float>::infinity());
	}
	return result;
}

static float RoundUp(double value) {
	return -RoundDown(-value);
}

template <class T>
static void ReadBoxCoordinates(Vector &coordinates, const ValidityMask &box_validity, idx_t count, idx_t stride,
                               idx_t offset, bool is_min, double expand, float *out) {
	const auto widen = is_min ? -expand : expand;
	auto values = coordinates.Values<T>();
	for (idx_t i = 0; i < count; i++) {
		auto &target = out[i * stride + offset];
		auto entry = values[i];
		if (!box_validity.RowIsValid(i) || !entry.IsValid()) {
			target = std::numeric_limits<float>::quiet_NaN();
			continue;
		}
		const auto value = static_cast<double>(entry.GetValue()) + widen;
		target = is_min ? RoundDown(value) : RoundUp(value);
	}
}

void PhysicalOverlapJoin::ReadBoxes(Vector &boxes, idx_t count, idx_t dimensions, double expand, float *out) {
	boxes.Flatten();
	auto &box_validity = FlatVector::Validity(boxes);
	auto &coordinates = StructVector::GetEntries(boxes);
	D_ASSERT(coordinates.size() == 2 * dimensions);
	const auto stride = 2 * dimensions;
	for (idx_t c = 0; c < stride; c++) {
		const bool is_min = c < dimensions;
		if (coordinates[c].GetType().id() == LogicalTypeId::FLOAT) {
			ReadBoxCoordinates<float>(coordinates[c], box_validity, count, stride, c, is_min, expand, out);
		} else {
			ReadBoxCoordinates<double>(coordinates[c], box_validity, count, stride, c, is_min, expand, out);
		}
	}
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
class OverlapJoinGlobalSinkState : public GlobalSinkState {
public:
	OverlapJoinGlobalSinkState(ClientContext &context, const PhysicalOverlapJoin &op)
	    : collection(make_uniq<TupleDataCollection>(context, op.layout, MemoryTag::HASH_TABLE)) {
	}

	mutex lock;
	unique_ptr<TupleDataCollection> collection;
	unique_ptr<OverlapJoinTree> tree;
};

class OverlapJoinLocalSinkState : public LocalSinkState {
public:
	OverlapJoinLocalSinkState(ClientContext &context, const PhysicalOverlapJoin &op)
	    : box_executor(context, *op.build_box) {
		collection = make_uniq<TupleDataCollection>(context, op.layout, MemoryTag::HASH_TABLE);
		collection->InitializeAppend(append_state, TupleDataPinProperties::UNPIN_AFTER_DONE);
		box_chunk.Initialize(context, {op.build_box->GetReturnType()});
		coordinate_chunk.Initialize(context, vector<LogicalType>(2 * op.dimensions, LogicalType::FLOAT));
		row_chunk.InitializeEmpty(op.layout->GetTypes());
		boxes.resize(2 * op.dimensions * STANDARD_VECTOR_SIZE);
	}

	unique_ptr<TupleDataCollection> collection;
	TupleDataAppendState append_state;
	ExpressionExecutor box_executor;
	DataChunk box_chunk;
	DataChunk coordinate_chunk;
	DataChunk row_chunk;
	unsafe_vector<float> boxes;
};

unique_ptr<GlobalSinkState> PhysicalOverlapJoin::GetGlobalSinkState(ClientContext &context) const {
	if (pushdown) {
		// a previous execution, e.g. of a recursive CTE, can have pushed filters
		for (auto &target : pushdown->targets) {
			target.dynamic_filters->ClearFilters(*this);
		}
	}
	return make_uniq<OverlapJoinGlobalSinkState>(context, *this);
}

void PhysicalOverlapJoin::PushBounds(ClientContext &context, const float *bounds) const {
	vector<double> coordinates;
	for (idx_t c = 0; c < 2 * dimensions; c++) {
		if (!std::isfinite(bounds[c])) {
			// the bounds are unbounded on a side: they filter almost nothing
			return;
		}
		coordinates.push_back(static_cast<double>(bounds[c]));
	}
	auto box = MakeBox(build_box->GetReturnType(), coordinates);
	for (auto &target : pushdown->targets) {
		auto filter = target.filter->Copy();
		auto &box_argument = filter->Cast<BoundFunctionExpression>().GetChildrenMutable()[1];
		auto value = box.TryCastAs(context, box_argument->GetReturnType());
		if (!value) {
			continue;
		}
		box_argument = make_uniq<BoundConstantExpression>(std::move(*value));
		auto optional_filter = CreateOptionalFilterExpression(std::move(filter), target.column_type);
		target.dynamic_filters->PushFilter(*this, target.column_index,
		                                   make_uniq<ExpressionFilter>(std::move(optional_filter)));
	}
}

unique_ptr<LocalSinkState> PhysicalOverlapJoin::GetLocalSinkState(ExecutionContext &context) const {
	return make_uniq<OverlapJoinLocalSinkState>(context.client, *this);
}

SinkResultType PhysicalOverlapJoin::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &lstate = input.local_state.Cast<OverlapJoinLocalSinkState>();
	const auto count = chunk.size();
	const auto stride = 2 * dimensions;

	lstate.box_chunk.Reset();
	lstate.box_executor.Execute(chunk, lstate.box_chunk);
	ReadBoxes(lstate.box_chunk.data[0], count, dimensions, expand, lstate.boxes.data());

	lstate.coordinate_chunk.Reset();
	for (idx_t c = 0; c < stride; c++) {
		auto writer = FlatVector::Writer<float>(lstate.coordinate_chunk.data[c], count);
		for (idx_t i = 0; i < count; i++) {
			writer.WriteValue(lstate.boxes[i * stride + c]);
		}
	}

	idx_t column = 0;
	for (auto &vector : chunk.data) {
		lstate.row_chunk.data[column++].Reference(vector);
	}
	for (auto &vector : lstate.coordinate_chunk.data) {
		lstate.row_chunk.data[column++].Reference(vector);
	}
	if (PropagatesBuildSide(join_type)) {
		lstate.row_chunk.data[column++].Reference(Value::BOOLEAN(false), count_t(count));
	}
	lstate.row_chunk.SetCardinalityUnsafe(count);
	lstate.collection->Append(lstate.append_state, lstate.row_chunk);
	return SinkResultType::NEED_MORE_INPUT;
}

SinkCombineResultType PhysicalOverlapJoin::Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const {
	auto &gstate = input.global_state.Cast<OverlapJoinGlobalSinkState>();
	auto &lstate = input.local_state.Cast<OverlapJoinLocalSinkState>();
	lstate.collection->FinalizePinState(lstate.append_state.pin_state);
	lock_guard<mutex> guard(gstate.lock);
	gstate.collection->Combine(*lstate.collection);
	return SinkCombineResultType::FINISHED;
}

SinkFinalizeType PhysicalOverlapJoin::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                               OperatorSinkFinalizeInput &input) const {
	auto &gstate = input.global_state.Cast<OverlapJoinGlobalSinkState>();
	auto &collection = *gstate.collection;
	if (collection.Count() == 0) {
		return EmptyResultIfRHSIsEmpty() ? SinkFinalizeType::NO_OUTPUT_POSSIBLE : SinkFinalizeType::READY;
	}

	// the probe reads the build rows through their pointers: keep everything pinned
	gstate.tree = make_uniq<OverlapJoinTree>(dimensions, collection.Count(), OVERLAP_JOIN_NODE_SIZE);
	auto &tree = *gstate.tree;
	const auto stride = 2 * dimensions;
	const auto &offsets = layout->GetOffsets();
	const auto box_column = BoxColumn();
	unsafe_vector<float> box(stride);
	idx_t slot = 0;
	TupleDataChunkIterator iterator(collection, TupleDataPinProperties::KEEP_EVERYTHING_PINNED, true);
	do {
		const auto rows = FlatVector::GetData<data_ptr_t>(iterator.GetChunkState().row_locations);
		for (idx_t i = 0; i < iterator.GetCurrentChunkCount(); i++) {
			bool empty = false;
			for (idx_t c = 0; c < stride; c++) {
				box[c] = Load<float>(rows[i] + offsets[box_column + c]);
			}
			for (idx_t d = 0; d < dimensions; d++) {
				empty = empty || !(box[d] <= box[dimensions + d]);
			}
			if (!empty) {
				tree.Set(slot++, box.data(), rows[i]);
			}
		}
	} while (iterator.Next());
	tree.Build(slot);
	if (pushdown && slot > 0) {
		PushBounds(context, tree.Bounds());
	}

	if (slot == 0 && join_type == JoinType::INNER) {
		// no build row has a box: nothing can match
		return SinkFinalizeType::NO_OUTPUT_POSSIBLE;
	}
	return SinkFinalizeType::READY;
}

//===--------------------------------------------------------------------===//
// Operator
//===--------------------------------------------------------------------===//
class OverlapJoinOperatorState : public CachingOperatorState {
public:
	OverlapJoinOperatorState(ExecutionContext &context, const PhysicalOverlapJoin &op)
	    : probe_box_executor(context.client, *op.probe_box), condition_executor(context.client, *op.condition),
	      left_outer(IsLeftOuterJoin(op.join_type)), probe_sel(STANDARD_VECTOR_SIZE), match_sel(STANDARD_VECTOR_SIZE),
	      candidates(LogicalType::POINTER) {
		probe_box_chunk.Initialize(context.client, {op.probe_box->GetReturnType()});
		probe_boxes.resize(2 * op.dimensions * STANDARD_VECTOR_SIZE);
		left_outer.Initialize(STANDARD_VECTOR_SIZE);
	}

	ExpressionExecutor probe_box_executor;
	ExpressionExecutor condition_executor;
	OuterJoinMarker left_outer;
	DataChunk probe_box_chunk;
	unsafe_vector<float> probe_boxes;
	//! The probe row and the build row of each candidate pair
	SelectionVector probe_sel;
	SelectionVector match_sel;
	Vector candidates;

	//! Whether the boxes of the current input chunk were computed
	bool initialized = false;
	//! The probe row being looked up, and whether its lookup is in progress
	idx_t input_row = 0;
	bool scanning = false;
	FlatRTreeScanState scan;
};

unique_ptr<OperatorState> PhysicalOverlapJoin::GetOperatorState(ExecutionContext &context) const {
	return make_uniq<OverlapJoinOperatorState>(context, *this);
}

OperatorResultType PhysicalOverlapJoin::ExecuteInternal(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                                        GlobalOperatorState &gstate_p, OperatorState &state_p) const {
	auto &gstate = sink_state->Cast<OverlapJoinGlobalSinkState>();
	auto &state = state_p.Cast<OverlapJoinOperatorState>();

	if (gstate.collection->Count() == 0) {
		if (EmptyResultIfRHSIsEmpty()) {
			return OperatorResultType::FINISHED;
		}
		PhysicalComparisonJoin::ConstructEmptyJoinResult(join_type, false, input, chunk);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto &tree = *gstate.tree;
	if (tree.Count() == 0) {
		// no build row has a box: no probe row matches
		if (state.left_outer.Enabled()) {
			state.left_outer.ConstructLeftJoinResult(input, chunk);
			state.left_outer.Reset();
		}
		return OperatorResultType::NEED_MORE_INPUT;
	}

	const auto stride = 2 * dimensions;
	if (!state.initialized) {
		state.probe_box_chunk.Reset();
		state.probe_box_executor.Execute(input, state.probe_box_chunk);
		ReadBoxes(state.probe_box_chunk.data[0], input.size(), dimensions, 0, state.probe_boxes.data());
		state.input_row = 0;
		state.scanning = false;
		state.initialized = true;
	}

	// collect the next batch of candidate pairs
	auto pointers = FlatVector::GetDataMutable<data_ptr_t>(state.candidates);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (!state.scanning) {
			if (state.input_row >= input.size()) {
				break;
			}
			tree.InitScan(state.scan, state.probe_boxes.data() + state.input_row * stride);
			state.scanning = true;
		}
		const auto row = state.input_row;
		tree.Lookup(state.scan, [&](const data_ptr_t &pointer) {
			state.probe_sel.set_index(count, row);
			pointers[count] = pointer;
			count++;
			return count == STANDARD_VECTOR_SIZE;
		});
		if (state.scan.IsExhausted()) {
			state.scanning = false;
			state.input_row++;
		}
	}

	if (count > 0) {
		chunk.Reset();
		const auto left_columns = input.ColumnCount();
		for (idx_t i = 0; i < left_columns; i++) {
			chunk.data[i].Slice(input.data[i], state.probe_sel, count);
		}
		auto &collection = *gstate.collection;
		const auto &incremental = *FlatVector::IncrementalSelectionVector();
		for (idx_t i = 0; i < children[1].get().GetTypes().size(); i++) {
			auto &target = chunk.data[left_columns + i];
			collection.Gather(state.candidates, incremental, count, i, target, incremental, nullptr);
			FlatVector::SetSize(target, count_t(count));
		}
		chunk.SetCardinalityUnsafe(count);

		const auto match_count = state.condition_executor.SelectExpression(chunk, state.match_sel);
		for (idx_t i = 0; i < match_count; i++) {
			const auto candidate = state.match_sel.get_index(i);
			if (state.left_outer.Enabled()) {
				state.left_outer.SetMatch(state.probe_sel.get_index(candidate));
			}
			if (PropagatesBuildSide(join_type)) {
				Store<bool>(true, pointers[candidate] + layout->GetOffsets()[MatchColumn()]);
			}
		}
		if (match_count < count) {
			chunk.Slice(state.match_sel, match_count);
		}
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}

	// the input chunk is done
	state.initialized = false;
	if (state.left_outer.Enabled()) {
		state.left_outer.ConstructLeftJoinResult(input, chunk);
		state.left_outer.Reset();
	}
	return OperatorResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
static vector<column_t> GetOuterScanColumns(const PhysicalOverlapJoin &op) {
	vector<column_t> column_ids;
	for (idx_t i = 0; i < op.children[1].get().GetTypes().size(); i++) {
		column_ids.push_back(i);
	}
	column_ids.push_back(op.MatchColumn());
	return column_ids;
}

class OverlapJoinGlobalSourceState : public GlobalSourceState {
public:
	explicit OverlapJoinGlobalSourceState(const PhysicalOverlapJoin &op) : op(op) {
		auto &collection = *op.sink_state->Cast<OverlapJoinGlobalSinkState>().collection;
		collection.InitializeScan(scan_state, GetOuterScanColumns(op), TupleDataPinProperties::UNPIN_AFTER_DONE);
		total = collection.Count();
	}

	const PhysicalOverlapJoin &op;
	TupleDataParallelScanState scan_state;
	idx_t total = 0;
	atomic<idx_t> scanned {0};

public:
	idx_t MaxThreads() override {
		return op.sink_state->Cast<OverlapJoinGlobalSinkState>().collection->ChunkCount();
	}
};

class OverlapJoinLocalSourceState : public LocalSourceState {
public:
	explicit OverlapJoinLocalSourceState(const PhysicalOverlapJoin &op) : match_sel(STANDARD_VECTOR_SIZE) {
		auto &collection = *op.sink_state->Cast<OverlapJoinGlobalSinkState>().collection;
		collection.InitializeScan(scan_state, GetOuterScanColumns(op));
		collection.InitializeScanChunk(scan_state, scan_chunk);
	}

	TupleDataLocalScanState scan_state;
	DataChunk scan_chunk;
	SelectionVector match_sel;
};

unique_ptr<GlobalSourceState> PhysicalOverlapJoin::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<OverlapJoinGlobalSourceState>(*this);
}

unique_ptr<LocalSourceState> PhysicalOverlapJoin::GetLocalSourceState(ExecutionContext &context,
                                                                      GlobalSourceState &gstate) const {
	return make_uniq<OverlapJoinLocalSourceState>(*this);
}

SourceResultType PhysicalOverlapJoin::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                      OperatorSourceInput &input) const {
	D_ASSERT(PropagatesBuildSide(join_type));
	auto &gstate = input.global_state.Cast<OverlapJoinGlobalSourceState>();
	auto &lstate = input.local_state.Cast<OverlapJoinLocalSourceState>();
	auto &collection = *sink_state->Cast<OverlapJoinGlobalSinkState>().collection;

	// emit the build rows without a match
	while (true) {
		lstate.scan_chunk.Reset();
		if (!collection.Scan(gstate.scan_state, lstate.scan_state, lstate.scan_chunk)) {
			return SourceResultType::FINISHED;
		}
		gstate.scanned += lstate.scan_chunk.size();
		auto matches = lstate.scan_chunk.data.back().Values<bool>();
		idx_t result_count = 0;
		for (idx_t i = 0; i < lstate.scan_chunk.size(); i++) {
			if (!matches[i].GetValue()) {
				lstate.match_sel.set_index(result_count++, i);
			}
		}
		if (result_count == 0) {
			continue;
		}
		const auto left_columns = children[0].get().GetTypes().size();
		for (idx_t i = 0; i < left_columns; i++) {
			ConstantVector::SetNull(chunk.data[i], count_t(result_count));
		}
		for (idx_t i = 0; i + 1 < lstate.scan_chunk.ColumnCount(); i++) {
			chunk.data[left_columns + i].Slice(lstate.scan_chunk.data[i], lstate.match_sel, result_count);
		}
		chunk.SetCardinalityUnsafe(result_count);
		return SourceResultType::HAVE_MORE_OUTPUT;
	}
}

ProgressData PhysicalOverlapJoin::GetProgress(ClientContext &context, GlobalSourceState &gstate_p) const {
	auto &gstate = gstate_p.Cast<OverlapJoinGlobalSourceState>();
	ProgressData result;
	if (gstate.total == 0) {
		result.SetInvalid();
		return result;
	}
	result.done = static_cast<double>(gstate.scanned.load());
	result.total = static_cast<double>(gstate.total);
	return result;
}

} // namespace duckdb
