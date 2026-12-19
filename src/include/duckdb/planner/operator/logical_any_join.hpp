//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_any_join.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/projection_index.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/planner/operator/logical_join.hpp"

namespace duckdb {
class DynamicTableFilterSet;

//! A probe-side scan an overlap join pushes the box around its build side into
struct OverlapJoinPushdownTarget {
	shared_ptr<DynamicTableFilterSet> dynamic_filters;
	ProjectionIndex column_index;
	LogicalType column_type;
	//! filter(key, box) over BoundReference(0) of the column; the box argument is filled in with the bounds of the
	//! build side
	unique_ptr<Expression> filter;
};

//! Set by the join filter pushdown when the join is planned as an overlap join on the conjunct of its condition at
//! `conjunct_index`, with the probe key at `probe_argument`
struct OverlapJoinPushdownInfo {
	idx_t conjunct_index;
	idx_t probe_argument;
	vector<OverlapJoinPushdownTarget> targets;
};

//! LogicalAnyJoin represents a join with an arbitrary expression as JoinCondition
class LogicalAnyJoin : public LogicalJoin {
public:
	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_ANY_JOIN;

public:
	explicit LogicalAnyJoin(JoinType type);
	//! Convert a stable, non-volatile ANY join into a comparison join when possible.
	static void TrySpecialize(unique_ptr<LogicalOperator> &op);

	//! The JoinCondition on which this join is performed
	unique_ptr<Expression> condition;
	//! The scans an overlap join pushes its bounds into (not serialized)
	unique_ptr<OverlapJoinPushdownInfo> overlap_pushdown;

public:
	InsertionOrderPreservingMap<string> ParamsToString() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<LogicalOperator> Deserialize(Deserializer &deserializer);
};

} // namespace duckdb
