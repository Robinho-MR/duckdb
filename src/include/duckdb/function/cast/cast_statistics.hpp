//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/cast/cast_statistics.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/cast/default_casts.hpp"

namespace duckdb {

struct CastStatistics {
	static bool CanPropagate(const LogicalType &source, const LogicalType &target);
	static unique_ptr<BaseStatistics> TryPropagate(const BaseStatistics &stats, const LogicalType &source,
	                                               const LogicalType &target);
	//! The generic statistics callback of the built-in casts - based on the source and target types only
	static unique_ptr<BaseStatistics> Propagate(optional_ptr<ClientContext> context, FunctionStatisticsInput &input);
	//! The statistics callback of a LIST -> LIST cast - propagates the element statistics through the child cast
	static unique_ptr<BaseStatistics> PropagateListToList(optional_ptr<ClientContext> context,
	                                                      FunctionStatisticsInput &input);
	//! The source and target types of a cast that propagates statistics
	static const LogicalType &SourceType(FunctionStatisticsInput &input);
	static const LogicalType &TargetType(FunctionStatisticsInput &input);
};

} // namespace duckdb
