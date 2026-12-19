//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/join/physical_overlap_join.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/execution/operator/join/physical_join.hpp"
#include "duckdb/function/overlap_predicate_info.hpp"
#include "duckdb/planner/joinside.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"

#include <functional>

namespace duckdb {
class BoundFunctionExpression;

//! A conjunct of a join condition that calls a declared overlap predicate with one key from each side
struct OverlapJoinMatch {
	reference<const BoundFunctionExpression> predicate;
	shared_ptr<const OverlapPredicateInfo> info;
	//! The argument computed from the left (probe) side, and the one computed from the right (build) side
	idx_t probe_argument;
	idx_t build_argument;
	//! The amount the boxes are widened by on every side
	double expand;
};

//! The conjunct of a join condition an overlap join is planned on, and the boxes of its keys
struct OverlapJoinPlan {
	OverlapJoinPlan(OverlapJoinMatch match, idx_t conjunct_index, unique_ptr<Expression> probe_box,
	                unique_ptr<Expression> build_box)
	    : match(std::move(match)), conjunct_index(conjunct_index), probe_box(std::move(probe_box)),
	      build_box(std::move(build_box)) {
	}

	OverlapJoinMatch match;
	idx_t conjunct_index;
	unique_ptr<Expression> probe_box;
	unique_ptr<Expression> build_box;
};

//! PhysicalOverlapJoin joins on a condition whose first conjunct is an overlap predicate f(x(left), y(right), ...):
//! f is only true where box(x) intersects box(y), widened by `expand`. The build side is indexed by its boxes in an
//! R-tree, each probe row looks up the boxes its own box intersects, and the condition is evaluated on those pairs.
//! The join emits the full layouts of both children.
class PhysicalOverlapJoin : public PhysicalJoin {
public:
	static constexpr const PhysicalOperatorType TYPE = PhysicalOperatorType::OVERLAP_JOIN;

public:
	PhysicalOverlapJoin(PhysicalPlan &physical_plan, LogicalOperator &op, PhysicalOperator &left,
	                    PhysicalOperator &right, unique_ptr<Expression> condition, JoinType join_type,
	                    idx_t estimated_cardinality, unique_ptr<Expression> probe_box, unique_ptr<Expression> build_box,
	                    double expand, unique_ptr<OverlapJoinPushdownInfo> pushdown);

	//! The join condition, over the columns of the left child followed by those of the right child
	unique_ptr<Expression> condition;
	//! The box of the probe key, over the columns of the left child
	unique_ptr<Expression> probe_box;
	//! The box of the build key, over the columns of the right child
	unique_ptr<Expression> build_box;
	//! The number of dimensions of a box
	idx_t dimensions;
	//! The amount the build boxes are widened by on every side
	double expand;
	//! The layout of the build side: its columns, then the box (2 * dimensions FLOAT), then a match flag for
	//! RIGHT and FULL OUTER joins
	shared_ptr<TupleDataLayout> layout;
	//! The probe-side scans the bounds of the build side are pushed into
	unique_ptr<OverlapJoinPushdownInfo> pushdown;

public:
	//! The column of the build layout where the box starts
	idx_t BoxColumn() const {
		return children[1].get().GetTypes().size();
	}
	//! The column of the build layout with the match flag
	idx_t MatchColumn() const {
		return BoxColumn() + 2 * dimensions;
	}

public:
	// Operator Interface
	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &context) const override;

	bool ParallelOperator() const override {
		return true;
	}

protected:
	OperatorResultType ExecuteInternal(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
	                                   GlobalOperatorState &gstate, OperatorState &state) const override;

public:
	// Source interface
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override;
	unique_ptr<LocalSourceState> GetLocalSourceState(ExecutionContext &context,
	                                                 GlobalSourceState &gstate) const override;
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override;
	ProgressData GetProgress(ClientContext &context, GlobalSourceState &gstate) const override;

	bool IsSource() const override {
		return PropagatesBuildSide(join_type);
	}
	bool ParallelSource() const override {
		return true;
	}

public:
	// Sink interface
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override;
	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &context) const override;
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;
	SinkCombineResultType Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const override;
	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override;

	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return true;
	}

public:
	InsertionOrderPreservingMap<string> ParamsToString() const override;

	using SideFunction = std::function<JoinSide(const Expression &)>;
	using KeyFunction = std::function<unique_ptr<Expression>(const Expression &)>;
	//! Matches a conjunct of a join condition against the declared overlap predicates
	static optional<OverlapJoinMatch> Match(ClientContext &context, const Expression &conjunct,
	                                        const SideFunction &get_side);
	//! Finds the first conjunct of a condition an overlap join can be planned on. `build_key` turns the build key of
	//! the conjunct into an expression over the build side.
	static unique_ptr<OverlapJoinPlan> PlanCondition(ClientContext &context, const Expression &condition,
	                                                 const SideFunction &get_side, const KeyFunction &build_key);
	//! Binds filter(key, box) for the predicate of a match, with a NULL box. Returns nullptr if the predicate declares
	//! no valid filter function for the key.
	static unique_ptr<Expression> BindFilter(ClientContext &context, const OverlapJoinMatch &match,
	                                         unique_ptr<Expression> key, const LogicalType &box_type);
	//! Binds box(key) for the predicate of a match. Returns nullptr if there is no valid box function for the key.
	static unique_ptr<Expression> BindBox(ClientContext &context, const OverlapJoinMatch &match,
	                                      unique_ptr<Expression> key);
	//! Whether a type is a box: STRUCT(min_1, ..., min_k, max_1, ..., max_k) of FLOAT or DOUBLE. Sets the dimensions.
	static bool IsBoxType(const LogicalType &type, idx_t &dimensions);
	//! The largest number of dimensions of a box
	static constexpr idx_t MAX_DIMENSIONS = 16;

	//! Reads `count` boxes into `out` (2 * dimensions floats per row), rounding outwards and widening them by `expand`.
	//! A NULL box is written as NaN, which intersects nothing.
	static void ReadBoxes(Vector &boxes, idx_t count, idx_t dimensions, double expand, float *out);

private:
	//! Pushes filter(key, bounds) into the probe-side scans
	void PushBounds(ClientContext &context, const float *bounds) const;
};

} // namespace duckdb
