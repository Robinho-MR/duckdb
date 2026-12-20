#include "duckdb/function/aggregate/geometry_functions.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/common/vector_operations/aggregate_executor.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/storage/statistics/geometry_stats.hpp"

namespace duckdb {

namespace {

struct GeometryStatsState {
	bool has_value;
	GeometryStatsData stats;
};

template <GeometryModel MODEL>
struct GeometryStatsOperation {
	template <class STATE>
	static void Initialize(STATE &state) {
		state.has_value = false;
		state.stats.SetEmpty();
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.has_value) {
			return;
		}
		target.stats.Merge(source.stats, MODEL);
		target.has_value = true;
	}

	static bool IgnoreNull() {
		return true;
	}
};

using STATE = GeometryStatsState;

LogicalType GeometryStatsType() {
	child_list_t<LogicalType> extent;
	for (auto name : {"x_min", "x_max", "y_min", "y_max", "z_min", "z_max", "m_min", "m_max"}) {
		extent.emplace_back(name, LogicalType::DOUBLE);
	}
	child_list_t<LogicalType> children;
	children.emplace_back("extent", LogicalType::STRUCT(std::move(extent)));
	children.emplace_back("types", LogicalType::LIST(LogicalType::VARCHAR));
	for (auto name : {"has_empty_geom", "has_non_empty_geom", "has_empty_part", "has_non_empty_part"}) {
		children.emplace_back(name, LogicalType::BOOLEAN);
	}
	return LogicalType::STRUCT(std::move(children));
}

Value GeometryStatsValue(const GeometryStatsData &stats) {
	auto &extent = stats.extent;
	child_list_t<Value> extent_values;
	extent_values.emplace_back("x_min", Value::DOUBLE(extent.x_min));
	extent_values.emplace_back("x_max", Value::DOUBLE(extent.x_max));
	extent_values.emplace_back("y_min", Value::DOUBLE(extent.y_min));
	extent_values.emplace_back("y_max", Value::DOUBLE(extent.y_max));
	extent_values.emplace_back("z_min", Value::DOUBLE(extent.z_min));
	extent_values.emplace_back("z_max", Value::DOUBLE(extent.z_max));
	extent_values.emplace_back("m_min", Value::DOUBLE(extent.m_min));
	extent_values.emplace_back("m_max", Value::DOUBLE(extent.m_max));
	vector<Value> types;
	for (auto &name : stats.types.ToString(true)) {
		types.emplace_back(name);
	}
	child_list_t<Value> values;
	values.emplace_back("extent", Value::STRUCT(std::move(extent_values)));
	values.emplace_back("types", Value::LIST(LogicalType::VARCHAR, std::move(types)));
	values.emplace_back("has_empty_geom", Value::BOOLEAN(stats.flags.HasEmptyGeometry()));
	values.emplace_back("has_non_empty_geom", Value::BOOLEAN(stats.flags.HasNonEmptyGeometry()));
	values.emplace_back("has_empty_part", Value::BOOLEAN(stats.flags.HasEmptyPart()));
	values.emplace_back("has_non_empty_part", Value::BOOLEAN(stats.flags.HasNonEmptyPart()));
	return Value::STRUCT(std::move(values));
}

template <GeometryModel MODEL>
void GeometryStatsUpdate(Vector inputs[], AggregateInputData &, idx_t input_count, Vector &states, idx_t count) {
	D_ASSERT(input_count == 1);
	auto state_values = states.Values<STATE *>();
	auto geometries = inputs[0].Values<string_t>();
	for (idx_t i = 0; i < count; i++) {
		auto entry = geometries[i];
		if (!entry.IsValid()) {
			continue;
		}
		auto &state = *state_values[i].GetValueUnsafe();
		state.stats.Update(entry.GetValue(), MODEL);
		state.has_value = true;
	}
}

void GeometryStatsFinalize(Vector &states, AggregateFinalizeInputData &, Vector &result, idx_t count, idx_t offset) {
	auto state_values = states.Values<STATE *>();
	for (idx_t i = 0; i < count; i++) {
		auto &state = *state_values[i].GetValueUnsafe();
		result.SetValue(offset + i, state.has_value ? GeometryStatsValue(state.stats) : Value(result.GetType()));
	}
}

template <GeometryModel MODEL>
AggregateFunction GetGeometryStatsFunction(const LogicalType &type) {
	using OP = GeometryStatsOperation<MODEL>;
	AggregateFunction function({type}, GeometryStatsType(), AggregateFunction::StateSize<STATE>,
	                           AggregateFunction::StateInitialize<STATE, OP>, GeometryStatsUpdate<MODEL>,
	                           AggregateFunction::StateCombine<STATE, OP>, GeometryStatsFinalize,
	                           FunctionNullHandling::DEFAULT_NULL_HANDLING);
	function.GetSignature().GetParameter(0).SetName("geom");
	function.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	return function;
}

} // namespace

AggregateFunctionSet GeometryStatsFun::GetFunctions() {
	AggregateFunctionSet set("geometry_stats");
	set.AddFunction(GetGeometryStatsFunction<GeometryModel::PLANAR>(LogicalType::GEOMETRY()));
	set.AddFunction(GetGeometryStatsFunction<GeometryModel::GEODETIC>(LogicalType::GEOGRAPHY()));
	return set;
}

} // namespace duckdb
