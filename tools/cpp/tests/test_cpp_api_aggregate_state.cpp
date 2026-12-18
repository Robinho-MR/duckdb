#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <string>
#include <utility>

// ---------------------------------------------------------------------------
// Stable C++ API tests: aggregate state types. Ports of core_functions
// aggregates (avg, covar_pop, bool_and, sum, string_agg) declare their state
// type, so that EXPORT_STATE, finalize, combine and combine_aggr work on them.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

// The first cell of the result, as text.
std::string QueryText(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	REQUIRE(chunk.GetRowCount() >= 1);
	return chunk.GetVector(0).GetValue(0).ToText();
}

// Flattens a vector whose layout has no view.
void EnsureViewable(const Vector &vector) {
	if (vector.GetVectorType() == VectorType::OTHER) {
		vector.Flatten();
	}
}

// ---------------------------------------------------------------------------
// v2_avg(DOUBLE) -> DOUBLE, state STRUCT(count UBIGINT, value DOUBLE) laid out
// as the C struct below.
// ---------------------------------------------------------------------------

struct AvgState {
	uint64_t count;
	double value;
};

void AvgSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(AvgState));
}

void AvgInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<AvgState *>(states[i]) = {0, 0};
	}
}

void AvgUpdate(AggregateFunction::UpdateInput &input) {
	auto arg = input.GetArg(0);
	EnsureViewable(arg);
	const auto view = arg.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			continue;
		}
		auto &state = *static_cast<AvgState *>(states[i]);
		state.count++;
		state.value += view.Data<double>()[view.SelAt(i)];
	}
}

void AvgCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const AvgState *>(sources[i]);
		auto &target = *static_cast<AvgState *>(targets[i]);
		target.count += source.count;
		target.value += source.value;
	}
}

void AvgFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<double>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const AvgState *>(states[i]);
		if (state.count == 0) {
			result.SetNull(offset + i);
			continue;
		}
		out[offset + i] = state.value / static_cast<double>(state.count);
	}
}

void RegisterAvg(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName("v2_avg")
	    .SetSizeCallback(AvgSize)
	    .SetInitCallback(AvgInit)
	    .SetUpdateCallback(AvgUpdate)
	    .SetCombineCallback(AvgCombine)
	    .SetFinalizeCallback(AvgFinalize)
	    .SetStateType(factory.ParseType("STRUCT(count UBIGINT, value DOUBLE)"), AggregateFunction::StateLayout::VALUE);
	function.GetSignature().AddParameter("x", factory.ParseType("DOUBLE")).SetReturnType(factory.ParseType("DOUBLE"));
	conn.Register(function);
}

// ---------------------------------------------------------------------------
// v2_covar_pop(DOUBLE, DOUBLE) -> DOUBLE, the online algorithm of covar_pop,
// with a nested struct to check the C struct layout of nested STRUCT types.
// ---------------------------------------------------------------------------

struct CovarMeans {
	double meanx;
	double meany;
};

struct CovarState {
	uint64_t count;
	CovarMeans means;
	double co_moment;
};

void CovarSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(CovarState));
}

void CovarInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<CovarState *>(states[i]) = {0, {0, 0}, 0};
	}
}

void CovarUpdate(AggregateFunction::UpdateInput &input) {
	auto x_arg = input.GetArg(0);
	auto y_arg = input.GetArg(1);
	EnsureViewable(x_arg);
	EnsureViewable(y_arg);
	const auto x_view = x_arg.GetView();
	const auto y_view = y_arg.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!x_view.IsValid(i) || !y_view.IsValid(i)) {
			continue;
		}
		const auto x = x_view.Data<double>()[x_view.SelAt(i)];
		const auto y = y_view.Data<double>()[y_view.SelAt(i)];
		auto &state = *static_cast<CovarState *>(states[i]);
		const auto n = static_cast<double>(++state.count);
		const auto dx = x - state.means.meanx;
		const auto meanx = state.means.meanx + dx / n;
		const auto meany = state.means.meany + (y - state.means.meany) / n;
		state.co_moment += dx * (y - meany);
		state.means = {meanx, meany};
	}
}

void CovarCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const CovarState *>(sources[i]);
		auto &target = *static_cast<CovarState *>(targets[i]);
		if (source.count == 0) {
			continue;
		}
		if (target.count == 0) {
			target = source;
			continue;
		}
		const auto count = target.count + source.count;
		const auto n = static_cast<double>(count);
		const auto source_n = static_cast<double>(source.count);
		const auto target_n = static_cast<double>(target.count);
		const auto meanx = (source_n * source.means.meanx + target_n * target.means.meanx) / n;
		const auto meany = (source_n * source.means.meany + target_n * target.means.meany) / n;
		const auto deltax = target.means.meanx - source.means.meanx;
		const auto deltay = target.means.meany - source.means.meany;
		target.co_moment = source.co_moment + target.co_moment + deltax * deltay * source_n * target_n / n;
		target.means = {meanx, meany};
		target.count = count;
	}
}

void CovarFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<double>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const CovarState *>(states[i]);
		if (state.count == 0) {
			result.SetNull(offset + i);
			continue;
		}
		out[offset + i] = state.co_moment / static_cast<double>(state.count);
	}
}

void RegisterCovar(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName("v2_covar_pop")
	    .SetSizeCallback(CovarSize)
	    .SetInitCallback(CovarInit)
	    .SetUpdateCallback(CovarUpdate)
	    .SetCombineCallback(CovarCombine)
	    .SetFinalizeCallback(CovarFinalize)
	    .SetStateType(
	        factory.ParseType("STRUCT(count UBIGINT, means STRUCT(meanx DOUBLE, meany DOUBLE), co_moment DOUBLE)"),
	        AggregateFunction::StateLayout::VALUE);
	function.GetSignature()
	    .AddParameter("y", factory.ParseType("DOUBLE"))
	    .AddParameter("x", factory.ParseType("DOUBLE"))
	    .SetReturnType(factory.ParseType("DOUBLE"));
	conn.Register(function);
}

// ---------------------------------------------------------------------------
// v2_bool_and(BOOLEAN) -> BOOLEAN, an OPTIONAL_VALUE state: NULL until a row
// arrives, as bool_and's.
// ---------------------------------------------------------------------------

struct BoolState {
	bool value;
	bool is_set;
};

void BoolSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(BoolState));
}

void BoolInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<BoolState *>(states[i]) = {false, false};
	}
}

void BoolUpdate(AggregateFunction::UpdateInput &input) {
	auto arg = input.GetArg(0);
	EnsureViewable(arg);
	const auto view = arg.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			continue;
		}
		auto &state = *static_cast<BoolState *>(states[i]);
		const auto value = view.Data<bool>()[view.SelAt(i)];
		state.value = state.is_set ? state.value && value : value;
		state.is_set = true;
	}
}

void BoolCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const BoolState *>(sources[i]);
		auto &target = *static_cast<BoolState *>(targets[i]);
		if (!source.is_set) {
			continue;
		}
		target.value = target.is_set ? target.value && source.value : source.value;
		target.is_set = true;
	}
}

void BoolFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<bool>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const BoolState *>(states[i]);
		if (!state.is_set) {
			result.SetNull(offset + i);
			continue;
		}
		out[offset + i] = state.value;
	}
}

void RegisterBoolAnd(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName("v2_bool_and")
	    .SetSizeCallback(BoolSize)
	    .SetInitCallback(BoolInit)
	    .SetUpdateCallback(BoolUpdate)
	    .SetCombineCallback(BoolCombine)
	    .SetFinalizeCallback(BoolFinalize)
	    .SetStateType(factory.ParseType("BOOLEAN"), AggregateFunction::StateLayout::OPTIONAL_VALUE);
	function.GetSignature().AddParameter("x", factory.ParseType("BOOLEAN")).SetReturnType(factory.ParseType("BOOLEAN"));
	conn.Register(function);
}

// ---------------------------------------------------------------------------
// v2_sum(BIGINT) and v2_fsum(DOUBLE) share their callbacks: the bind callback
// sets the state type from the argument type, as the state of sum depends on it.
// ---------------------------------------------------------------------------

enum class SumKind : uint8_t { BIGINT, DOUBLE };

struct SumBindData {
	SumKind kind;
	bool operator==(const SumBindData &other) const {
		return kind == other.kind;
	}
};

template <class T>
struct SumState {
	T value;
	bool is_set;
};

void SumBind(AggregateFunction::BindInput &input) {
	const auto type = input.GetArgType(0);
	if (type.GetTypeId() == LogicalTypeId::BIGINT) {
		input.SetBindData<SumBindData>(SumBindData {SumKind::BIGINT});
	} else if (type.GetTypeId() == LogicalTypeId::DOUBLE) {
		input.SetBindData<SumBindData>(SumBindData {SumKind::DOUBLE});
	} else {
		throw InvalidInputException("v2_sum takes BIGINT or DOUBLE");
	}
	input.SetReturnType(type);
	input.SetStateType(type, AggregateFunction::StateLayout::OPTIONAL_VALUE);
}

void SumSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(input.GetBindData<SumBindData>().kind == SumKind::BIGINT ? sizeof(SumState<int64_t>)
	                                                                            : sizeof(SumState<double>));
}

template <class T>
void SumInitT(void **states, idx_t count) {
	for (idx_t i = 0; i < count; i++) {
		*static_cast<SumState<T> *>(states[i]) = {0, false};
	}
}

void SumInit(AggregateFunction::InitInput &input) {
	if (input.GetBindData<SumBindData>().kind == SumKind::BIGINT) {
		SumInitT<int64_t>(input.GetStates(), input.GetStateCount());
	} else {
		SumInitT<double>(input.GetStates(), input.GetStateCount());
	}
}

template <class T>
void SumUpdateT(AggregateFunction::UpdateInput &input) {
	auto arg = input.GetArg(0);
	EnsureViewable(arg);
	const auto view = arg.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			continue;
		}
		auto &state = *static_cast<SumState<T> *>(states[i]);
		state.value += view.Data<T>()[view.SelAt(i)];
		state.is_set = true;
	}
}

void SumUpdate(AggregateFunction::UpdateInput &input) {
	if (input.GetBindData<SumBindData>().kind == SumKind::BIGINT) {
		SumUpdateT<int64_t>(input);
	} else {
		SumUpdateT<double>(input);
	}
}

template <class T>
void SumCombineT(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const SumState<T> *>(sources[i]);
		auto &target = *static_cast<SumState<T> *>(targets[i]);
		target.value += source.value;
		target.is_set = target.is_set || source.is_set;
	}
}

void SumCombine(AggregateFunction::CombineInput &input) {
	if (input.GetBindData<SumBindData>().kind == SumKind::BIGINT) {
		SumCombineT<int64_t>(input);
	} else {
		SumCombineT<double>(input);
	}
}

template <class T>
void SumFinalizeT(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<T>();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const SumState<T> *>(states[i]);
		if (!state.is_set) {
			result.SetNull(offset + i);
			continue;
		}
		out[offset + i] = state.value;
	}
}

void SumFinalize(AggregateFunction::FinalizeInput &input) {
	if (input.GetBindData<SumBindData>().kind == SumKind::BIGINT) {
		SumFinalizeT<int64_t>(input);
	} else {
		SumFinalizeT<double>(input);
	}
}

void RegisterSum(Connection &conn) {
	auto &factory = conn.GetFactory();
	// the bind callback reads the argument type to pick the state type
	for (auto entry : {std::make_pair("v2_sum", "BIGINT"), std::make_pair("v2_fsum", "DOUBLE")}) {
		auto function = AggregateFunction::Create(factory);
		function.SetName(entry.first)
		    .SetBindCallback(SumBind)
		    .SetSizeCallback(SumSize)
		    .SetInitCallback(SumInit)
		    .SetUpdateCallback(SumUpdate)
		    .SetCombineCallback(SumCombine)
		    .SetFinalizeCallback(SumFinalize);
		function.GetSignature()
		    .AddParameter("x", factory.ParseType(entry.second))
		    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
		conn.Register(function);
	}
}

// ---------------------------------------------------------------------------
// v2_string_agg(VARCHAR) -> VARCHAR, comma separated: a CUSTOM state (a heap
// string the destroy callback frees) exported as a nullable VARCHAR.
// ---------------------------------------------------------------------------

struct StringAggState {
	std::string *value;
};

void StringAggSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(StringAggState));
}

void StringAggInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		static_cast<StringAggState *>(states[i])->value = nullptr;
	}
}

void StringAggAppend(StringAggState &state, std::string_view value) {
	if (!state.value) {
		state.value = new std::string(value);
		return;
	}
	state.value->append(",");
	state.value->append(value);
}

void StringAggUpdate(AggregateFunction::UpdateInput &input) {
	auto arg = input.GetArg(0);
	EnsureViewable(arg);
	const auto view = arg.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			continue;
		}
		StringAggAppend(*static_cast<StringAggState *>(states[i]), view.Data<varchar_t>()[view.SelAt(i)].view());
	}
}

void StringAggCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const StringAggState *>(sources[i]);
		if (source.value) {
			StringAggAppend(*static_cast<StringAggState *>(targets[i]), *source.value);
		}
	}
}

// The finalize and the export write the same VARCHAR: the state type is the result type
void StringAggFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const StringAggState *>(states[i]);
		if (!state.value) {
			result.SetNull(offset + i);
			continue;
		}
		result.AssignString(offset + i, *state.value);
	}
}

void StringAggImport(AggregateFunction::ImportInput &input) {
	auto vector = input.GetInput();
	EnsureViewable(vector);
	const auto view = vector.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		if (!view.IsValid(i)) {
			continue;
		}
		// the input is only valid during the callback: copy the string
		StringAggAppend(*static_cast<StringAggState *>(states[i]), view.Data<varchar_t>()[view.SelAt(i)].view());
	}
}

void StringAggDestroy(AggregateFunction::DestroyInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		auto &state = *static_cast<StringAggState *>(states[i]);
		delete state.value;
		state.value = nullptr;
	}
}

void RegisterStringAgg(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName("v2_string_agg")
	    .SetSizeCallback(StringAggSize)
	    .SetInitCallback(StringAggInit)
	    .SetUpdateCallback(StringAggUpdate)
	    .SetCombineCallback(StringAggCombine)
	    .SetFinalizeCallback(StringAggFinalize)
	    .SetDestroyCallback(StringAggDestroy)
	    .SetStateExportCallback(StringAggFinalize)
	    .SetStateImportCallback(StringAggImport)
	    .SetStateType(factory.ParseType("VARCHAR"), AggregateFunction::StateLayout::CUSTOM);
	function.GetSignature().AddParameter("x", factory.ParseType("VARCHAR")).SetReturnType(factory.ParseType("VARCHAR"));
	conn.Register(function);
}

void RegisterAll(Connection &conn) {
	RegisterAvg(conn);
	RegisterCovar(conn);
	RegisterBoolAnd(conn);
	RegisterSum(conn);
	RegisterStringAgg(conn);
	conn.Execute("CREATE TABLE t AS SELECT (r % 4)::INTEGER g, r::DOUBLE x, (r * 3 % 7)::DOUBLE y, r % 5 <> 0 b, "
	             "r::BIGINT i, ('s' || (r % 3)) s FROM range(5000) t(r)")
	    .Drain();
}

} // namespace

TEST_CASE("Stable C++API: aggregate state types export as their declared type", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterAll(conn);

	REQUIRE(QueryText(conn, "SELECT (v2_avg(x) EXPORT_STATE)::STRUCT(count UBIGINT, value DOUBLE) FROM t "
	                        "WHERE x < 4") == "{'count': 4, 'value': 6.0}");
	REQUIRE(QueryText(conn, "SELECT (v2_covar_pop(y, x) EXPORT_STATE)::STRUCT(count UBIGINT, means STRUCT(meanx "
	                        "DOUBLE, meany DOUBLE), co_moment DOUBLE) FROM t WHERE x < 3") ==
	        "{'count': 3, 'means': {'meanx': 3.0, 'meany': 1.0}, 'co_moment': 6.0}");
	// An OPTIONAL_VALUE state that was never set exports as NULL.
	REQUIRE(QueryText(conn, "SELECT (v2_bool_and(b) EXPORT_STATE)::BOOLEAN IS NULL FROM t WHERE x < 0") == "true");
	REQUIRE(QueryText(conn, "SELECT (v2_bool_and(b) EXPORT_STATE)::BOOLEAN FROM t WHERE x < 3") == "false");
	// The bind callback picks the state type per call site.
	REQUIRE(QueryText(conn, "SELECT (v2_sum(i) EXPORT_STATE)::VARCHAR FROM t") == "12497500");
	REQUIRE(QueryText(conn, "SELECT (v2_fsum(x) EXPORT_STATE)::VARCHAR FROM t") == "12497500.0");
	REQUIRE(QueryText(conn, "SELECT list_sort(string_split((v2_string_agg(s) EXPORT_STATE)::VARCHAR, ',')) FROM t "
	                        "WHERE x < 4") == "[s0, s0, s1, s2]");
}

TEST_CASE("Stable C++API: aggregate state types finalize and combine", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterAll(conn);

	// finalize of the exported state is the aggregate itself, grouped and ungrouped
	REQUIRE(QueryText(conn, "SELECT bool_and(a = b) FROM (SELECT g, v2_avg(x) a, finalize(v2_avg(x) EXPORT_STATE) "
	                        "b FROM t GROUP BY g)") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(v2_avg(x) EXPORT_STATE) = avg(x) FROM t") == "true");
	REQUIRE(QueryText(conn, "SELECT abs(finalize(v2_covar_pop(y, x) EXPORT_STATE) - covar_pop(y, x)) < 1e-6 "
	                        "FROM t") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(v2_bool_and(b) EXPORT_STATE) = bool_and(b) FROM t") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(v2_sum(i) EXPORT_STATE) = sum(i) FROM t") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(v2_fsum(x) EXPORT_STATE) = sum(x) FROM t") == "true");
	REQUIRE(QueryText(conn, "SELECT list_sort(string_split(finalize(v2_string_agg(s) EXPORT_STATE), ',')) FROM t "
	                        "WHERE x < 3") == "[s0, s1, s2]");

	// combine_aggr merges the states of the groups, combine two states
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(st)) = (SELECT avg(x) FROM t) FROM (SELECT g, v2_avg(x) "
	                        "EXPORT_STATE st FROM t GROUP BY g)") == "true");
	REQUIRE(QueryText(conn, "SELECT abs(finalize(combine_aggr(st)) - (SELECT covar_pop(y, x) FROM t)) < 1e-6 FROM "
	                        "(SELECT g, v2_covar_pop(y, x) EXPORT_STATE st FROM t GROUP BY g)") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(st)) FROM (SELECT g, v2_bool_and(b) EXPORT_STATE st FROM "
	                        "t GROUP BY g)") == "false");
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(st)) = (SELECT sum(i) FROM t) FROM (SELECT g, v2_sum(i) "
	                        "EXPORT_STATE st FROM t GROUP BY g)") == "true");
	REQUIRE(QueryText(conn,
	                  "SELECT list_sort(string_split(finalize(combine_aggr(st)), ',')) FROM (SELECT g, "
	                  "v2_string_agg(s) EXPORT_STATE st FROM t WHERE x < 6 GROUP BY g)") == "[s0, s0, s1, s1, s2, s2]");
	REQUIRE(QueryText(conn,
	                  "SELECT finalize(combine(a.st, b.st)) FROM (SELECT v2_avg(x) EXPORT_STATE st FROM t "
	                  "WHERE x < 2) a, (SELECT v2_avg(x) EXPORT_STATE st FROM t WHERE x >= 2 AND x < 4) b") == "1.5");
	REQUIRE(QueryText(conn, "SELECT list_sort(string_split(finalize(combine(a.st, b.st)), ',')) FROM (SELECT "
	                        "v2_string_agg(s) EXPORT_STATE st FROM t WHERE x < 1) a, (SELECT v2_string_agg(s) "
	                        "EXPORT_STATE st FROM t WHERE x = 1) b") == "[s0, s1]");

	// a state of no rows exports as NULL, and a NULL state finalizes to NULL
	REQUIRE(QueryText(conn, "SELECT (v2_string_agg(s) EXPORT_STATE)::VARCHAR IS NULL FROM t WHERE x < 0") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(v2_string_agg(s) EXPORT_STATE) IS NULL FROM t WHERE x < 0") == "true");
	REQUIRE(QueryText(conn, "SELECT v2_avg(x) IS NULL FROM t WHERE x < 0") == "true");

	// exported states survive in a table, and are read back by rebinding the function
	conn.Execute("CREATE TABLE states AS SELECT g, v2_avg(x) EXPORT_STATE a, v2_sum(i) EXPORT_STATE s, "
	             "v2_string_agg(s) EXPORT_STATE c FROM t GROUP BY g")
	    .Drain();
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(a)) = (SELECT avg(x) FROM t) AND finalize(combine_aggr(s)) "
	                        "= (SELECT sum(i) FROM t) FROM states") == "true");
	REQUIRE(QueryText(conn, "SELECT sum(length(finalize(c))) FROM states") ==
	        QueryText(conn, "SELECT sum(l) FROM (SELECT length(string_agg(s, ',')) l FROM t GROUP BY g)"));
}

TEST_CASE("Stable C++API: aggregate state types in grouping sets", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterAll(conn);

	// grouping sets may combine the states of the finer sets into the coarser ones
	REQUIRE(QueryText(conn,
	                  "SELECT count(*) FROM ((SELECT g, b, v2_avg(x) a, v2_sum(i) s, v2_bool_and(b) o FROM t "
	                  "GROUP BY GROUPING SETS ((g, b), (g), ())) EXCEPT (SELECT g, b, avg(x), sum(i), bool_and(b) "
	                  "FROM t GROUP BY GROUPING SETS ((g, b), (g), ())))") == "0");
	REQUIRE(QueryText(conn,
	                  "SELECT count(*) FROM ((SELECT g, list_sort(string_split(v2_string_agg(s), ',')) l FROM t "
	                  "GROUP BY ROLLUP (g)) EXCEPT (SELECT g, list_sort(list(s)) FROM t GROUP BY ROLLUP (g)))") == "0");
}

TEST_CASE("Stable C++API: aggregate state type validation", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	auto make = [&](const char *name) {
		auto function = AggregateFunction::Create(factory);
		function.SetName(name)
		    .SetSizeCallback(BoolSize)
		    .SetInitCallback(BoolInit)
		    .SetUpdateCallback(BoolUpdate)
		    .SetCombineCallback(BoolCombine)
		    .SetFinalizeCallback(BoolFinalize);
		function.GetSignature()
		    .AddParameter("x", factory.ParseType("BOOLEAN"))
		    .SetReturnType(factory.ParseType("BOOLEAN"));
		return function;
	};

	// The engine reads a VALUE state itself, so its type must have a constant size.
	{
		auto function = make("v2_bad_varchar");
		REQUIRE_THROWS_MATCHES(
		    function.SetStateType(factory.ParseType("VARCHAR"), AggregateFunction::StateLayout::VALUE),
		    InvalidInputException, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
		REQUIRE_THROWS_MATCHES(function.SetStateType(factory.ParseType("STRUCT(a INTEGER, b INTEGER[])"),
		                                             AggregateFunction::StateLayout::OPTIONAL_VALUE),
		                       InvalidInputException, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// The CUSTOM layout needs the export and import callbacks.
	{
		auto function = make("v2_custom_without_callbacks");
		function.SetStateType(factory.ParseType("VARCHAR"), AggregateFunction::StateLayout::CUSTOM);
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// The export and import callbacks are set together.
	{
		auto function = make("v2_export_without_import");
		function.SetStateExportCallback(BoolFinalize);
		REQUIRE_THROWS_MATCHES(conn.Register(function), InvalidInputException,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// A state type larger than the state fails the bind of a call site.
	{
		auto function = make("v2_state_too_small");
		function.SetStateType(factory.ParseType("STRUCT(a BIGINT, b BIGINT)"), AggregateFunction::StateLayout::VALUE);
		conn.Register(function);
		REQUIRE_THROWS_MATCHES(conn.Execute("SELECT v2_state_too_small(true)").Drain(), Exception,
		                       HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// Without a state type, the states cannot be exported.
	{
		auto function = make("v2_no_state_type");
		conn.Register(function);
		REQUIRE(QueryText(conn, "SELECT v2_no_state_type(true)") == "true");
		REQUIRE_THROWS(conn.Execute("SELECT v2_no_state_type(true) EXPORT_STATE").Drain());
	}
}

// ---------------------------------------------------------------------------
// v2_arena_max(VARCHAR) -> VARCHAR: the greatest string, a CUSTOM VARCHAR state
// whose bytes live in the state arena (also when imported), so there is no
// destroy callback.
// ---------------------------------------------------------------------------

namespace {

struct ArenaMaxState {
	varchar_t value;
	bool is_set;
};

void ArenaMaxSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(ArenaMaxState));
}

void ArenaMaxInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		new (states[i]) ArenaMaxState {varchar_t(), false};
	}
}

// Keeps `value` in the state when it is greater, copying its bytes into `arena`
void ArenaMaxAdd(ArenaMaxState &state, std::string_view value, Arena &arena) {
	if (!state.is_set || value.compare(state.value.view()) > 0) {
		state.value = arena.AddStringUnsafe(value);
		state.is_set = true;
	}
}

// Adds the valid rows of `vector` to state i, for row i
void ArenaMaxAddRows(const Vector &vector, void **states, idx_t count, Arena &arena) {
	EnsureViewable(vector);
	const auto view = vector.GetView();
	for (idx_t i = 0; i < count; i++) {
		if (view.IsValid(i)) {
			ArenaMaxAdd(*static_cast<ArenaMaxState *>(states[i]), view.Data<varchar_t>()[view.SelAt(i)].view(), arena);
		}
	}
}

void ArenaMaxUpdate(AggregateFunction::UpdateInput &input) {
	auto arena = input.GetArena();
	ArenaMaxAddRows(input.GetArg(0), input.GetStates(), input.GetRowCount(), arena);
}

void ArenaMaxCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	auto arena = input.GetArena();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const ArenaMaxState *>(sources[i]);
		if (source.is_set) {
			ArenaMaxAdd(*static_cast<ArenaMaxState *>(targets[i]), source.value.view(), arena);
		}
	}
}

// The finalize and the export write the same VARCHAR, NULL for an empty state
void ArenaMaxFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &state = *static_cast<const ArenaMaxState *>(states[i]);
		if (!state.is_set) {
			result.SetNull(offset + i);
			continue;
		}
		result.AssignStringUnsafe(offset + i, state.value.view());
	}
}

// The input is only valid during the callback: the state copies the bytes into its arena
void ArenaMaxImport(AggregateFunction::ImportInput &input) {
	auto arena = input.GetArena();
	ArenaMaxAddRows(input.GetInput(), input.GetStates(), input.GetStateCount(), arena);
}

} // namespace

TEST_CASE("Stable C++API: imported aggregate states keep their strings in the state arena", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName("v2_arena_max")
	    .SetSizeCallback(ArenaMaxSize)
	    .SetInitCallback(ArenaMaxInit)
	    .SetUpdateCallback(ArenaMaxUpdate)
	    .SetCombineCallback(ArenaMaxCombine)
	    .SetFinalizeCallback(ArenaMaxFinalize)
	    .SetStateExportCallback(ArenaMaxFinalize)
	    .SetStateImportCallback(ArenaMaxImport)
	    .SetStateType(factory.ParseType("VARCHAR"), AggregateFunction::StateLayout::CUSTOM);
	function.GetSignature().AddParameter("x", factory.ParseType("VARCHAR")).SetReturnType(factory.ParseType("VARCHAR"));
	conn.Register(function);
	conn.Execute("CREATE TABLE strs AS SELECT r % 100 AS g, repeat('z', (r % 29)::INTEGER) || "
	             "((r * 7919) % 10007)::VARCHAR AS s FROM range(20000) t(r)")
	    .Drain();

	// finalize and combine_aggr import the exported states
	REQUIRE(QueryText(conn, "SELECT finalize(v2_arena_max(s) EXPORT_STATE) = max(s) FROM strs") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(st)) = (SELECT max(s) FROM strs) FROM "
	                        "(SELECT g, v2_arena_max(s) EXPORT_STATE st FROM strs GROUP BY g)") == "true");
	REQUIRE(QueryText(conn, "SELECT bool_and(a = m) FROM (SELECT g % 10 AS h, finalize(combine_aggr(st)) AS a, "
	                        "max(m) AS m FROM (SELECT g, v2_arena_max(s) EXPORT_STATE st, max(s) m FROM strs "
	                        "GROUP BY g) GROUP BY h)") == "true");
}

// ---------------------------------------------------------------------------
// ANY parameters: v2_any_sum(ANY) shares the callbacks of v2_sum, whose bind
// picks the state type from the argument type. v2_any_count(ANY) counts the
// non-NULL values of any type into a BIGINT state.
// ---------------------------------------------------------------------------

namespace {

void CountSize(AggregateFunction::SizeInput &input) {
	input.SetStateSize(sizeof(int64_t));
}

void CountInit(AggregateFunction::InitInput &input) {
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(states[i]) = 0;
	}
}

void CountUpdate(AggregateFunction::UpdateInput &input) {
	auto arg = input.GetArg(0);
	EnsureViewable(arg);
	const auto view = arg.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (view.IsValid(i)) {
			(*static_cast<int64_t *>(states[i]))++;
		}
	}
}

void CountCombine(AggregateFunction::CombineInput &input) {
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		*static_cast<int64_t *>(targets[i]) += *static_cast<const int64_t *>(sources[i]);
	}
}

void CountFinalize(AggregateFunction::FinalizeInput &input) {
	auto states = input.GetStates();
	auto result = input.GetResult();
	const auto offset = input.GetResultOffset();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		result.GetDataMutable<int64_t>()[offset + i] = *static_cast<const int64_t *>(states[i]);
	}
}

void RegisterAnyAggregates(Connection &conn) {
	auto &factory = conn.GetFactory();
	auto sum = AggregateFunction::Create(factory);
	sum.SetName("v2_any_sum")
	    .SetBindCallback(SumBind)
	    .SetSizeCallback(SumSize)
	    .SetInitCallback(SumInit)
	    .SetUpdateCallback(SumUpdate)
	    .SetCombineCallback(SumCombine)
	    .SetFinalizeCallback(SumFinalize);
	sum.GetSignature()
	    .AddParameter("x", factory.CreateType(LogicalTypeId::ANY))
	    .SetReturnType(factory.CreateType(LogicalTypeId::ANY));
	conn.Register(sum);

	auto count = AggregateFunction::Create(factory);
	count.SetName("v2_any_count")
	    .SetSizeCallback(CountSize)
	    .SetInitCallback(CountInit)
	    .SetUpdateCallback(CountUpdate)
	    .SetCombineCallback(CountCombine)
	    .SetFinalizeCallback(CountFinalize)
	    .SetStateType(factory.ParseType("BIGINT"), AggregateFunction::StateLayout::VALUE);
	count.GetSignature()
	    .AddParameter("x", factory.CreateType(LogicalTypeId::ANY))
	    .SetReturnType(factory.ParseType("BIGINT"));
	conn.Register(count);
}

} // namespace

TEST_CASE("Stable C++API: aggregate states of ANY parameters record the argument type", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterAll(conn);
	RegisterAnyAggregates(conn);

	// The state type depends on the argument type, which the rebind of finalize and combine_aggr sees again
	REQUIRE(QueryText(conn, "SELECT typeof(v2_any_sum(i) EXPORT_STATE) FROM t").find("v2_any_sum(BIGINT)") !=
	        std::string::npos);
	REQUIRE(QueryText(conn, "SELECT finalize(v2_any_sum(i) EXPORT_STATE) = sum(i) FROM t") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(v2_any_sum(x) EXPORT_STATE) = sum(x) FROM t") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(st)) = (SELECT sum(i) FROM t) FROM (SELECT g, "
	                        "v2_any_sum(i) EXPORT_STATE st FROM t GROUP BY g)") == "true");
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(st)) = (SELECT sum(x) FROM t) FROM (SELECT g, "
	                        "v2_any_sum(x) EXPORT_STATE st FROM t GROUP BY g)") == "true");
	conn.Execute("CREATE TABLE any_states AS SELECT g, v2_any_sum(i) EXPORT_STATE s FROM t GROUP BY g").Drain();
	REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(s)) = (SELECT sum(i) FROM t) FROM any_states") == "true");
	// The bind still sees the type it rejects
	REQUIRE_THROWS_WITH(conn.Execute("SELECT v2_any_sum(s) FROM t").Drain(), Catch::Contains("takes BIGINT or DOUBLE"));

	// Integer, string and nested arguments
	for (auto arg : {std::make_pair("g", "INTEGER"), std::make_pair("s", "VARCHAR"),
	                 std::make_pair("{'a': g, 'b': s}", "STRUCT(a INTEGER, b VARCHAR)")}) {
		INFO(arg.first);
		const std::string call = std::string("v2_any_count(") + arg.first + ")";
		REQUIRE(QueryText(conn, "SELECT typeof(" + call + " EXPORT_STATE) FROM t")
		            .find(std::string("v2_any_count(") + arg.second + ")") != std::string::npos);
		REQUIRE(QueryText(conn, "SELECT finalize(" + call + " EXPORT_STATE) FROM t") == "5000");
		REQUIRE(QueryText(conn, "SELECT finalize(combine_aggr(st)) FROM (SELECT g, " + call +
		                            " EXPORT_STATE st FROM t GROUP BY g)") == "5000");
	}
}

// ---------------------------------------------------------------------------
// State constants: v2_join(VARCHAR, VARCHAR) is string_agg with a separator
// the bind reads as a constant. It records the separator, so that finalize and
// combine_aggr rebind with it rather than with NULL.
// ---------------------------------------------------------------------------

namespace {

struct JoinBindData {
	std::string separator;
	bool operator==(const JoinBindData &other) const {
		return separator == other.separator;
	}
};

void JoinBind(AggregateFunction::BindInput &input) {
	auto separator = input.GetConstantArgument(1);
	if (separator.IsNull()) {
		throw InvalidInputException("v2_join needs a separator");
	}
	input.SetBindData<JoinBindData>(JoinBindData {separator.ToText()});
	input.SetStateConstant(1, separator);
}

void JoinAppend(StringAggState &state, std::string_view value, const std::string &separator) {
	if (!state.value) {
		state.value = new std::string(value);
		return;
	}
	state.value->append(separator);
	state.value->append(value);
}

void JoinUpdate(AggregateFunction::UpdateInput &input) {
	const auto &separator = input.GetBindData<JoinBindData>().separator;
	auto arg = input.GetArg(0);
	EnsureViewable(arg);
	const auto view = arg.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (view.IsValid(i)) {
			JoinAppend(*static_cast<StringAggState *>(states[i]), view.Data<varchar_t>()[view.SelAt(i)].view(),
			           separator);
		}
	}
}

void JoinCombine(AggregateFunction::CombineInput &input) {
	const auto &separator = input.GetBindData<JoinBindData>().separator;
	auto sources = input.GetSources();
	auto targets = input.GetTargets();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		const auto &source = *static_cast<const StringAggState *>(sources[i]);
		if (source.value) {
			JoinAppend(*static_cast<StringAggState *>(targets[i]), *source.value, separator);
		}
	}
}

void JoinImport(AggregateFunction::ImportInput &input) {
	auto vector = input.GetInput();
	EnsureViewable(vector);
	const auto view = vector.GetView();
	auto states = input.GetStates();
	for (idx_t i = 0; i < input.GetStateCount(); i++) {
		if (view.IsValid(i)) {
			StringAggAppend(*static_cast<StringAggState *>(states[i]), view.Data<varchar_t>()[view.SelAt(i)].view());
		}
	}
}

// Sets a state constant without a state type, which the bind refuses
void JoinNoStateTypeBind(AggregateFunction::BindInput &input) {
	input.ClearStateType();
	input.SetStateConstant(1, input.GetConstantArgument(1));
}

// Sets a state constant past the last argument
void JoinOutOfRangeBind(AggregateFunction::BindInput &input) {
	input.SetStateConstant(2, input.GetConstantArgument(1));
}

void RegisterJoin(Connection &conn, const std::string &name, AggregateFunction::BindCallback bind) {
	auto &factory = conn.GetFactory();
	auto function = AggregateFunction::Create(factory);
	function.SetName(name)
	    .SetBindCallback(bind)
	    .SetSizeCallback(StringAggSize)
	    .SetInitCallback(StringAggInit)
	    .SetUpdateCallback(JoinUpdate)
	    .SetCombineCallback(JoinCombine)
	    .SetFinalizeCallback(StringAggFinalize)
	    .SetDestroyCallback(StringAggDestroy)
	    .SetStateExportCallback(StringAggFinalize)
	    .SetStateImportCallback(JoinImport)
	    .SetStateType(factory.ParseType("VARCHAR"), AggregateFunction::StateLayout::CUSTOM);
	function.GetSignature()
	    .AddParameter("x", factory.ParseType("VARCHAR"))
	    .AddParameter("sep", factory.ParseType("VARCHAR"))
	    .SetReturnType(factory.ParseType("VARCHAR"));
	conn.Register(function);
}

} // namespace

TEST_CASE("Stable C++API: aggregate state constants survive finalize and combine", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	RegisterAll(conn);
	RegisterJoin(conn, "v2_join", JoinBind);
	RegisterJoin(conn, "v2_join_no_state_type", JoinNoStateTypeBind);
	RegisterJoin(conn, "v2_join_out_of_range", JoinOutOfRangeBind);

	REQUIRE(QueryText(conn, "SELECT finalize(v2_join(s, '-') EXPORT_STATE) FROM t WHERE x < 3") ==
	        QueryText(conn, "SELECT string_agg(s, '-') FROM t WHERE x < 3"));
	// combine_aggr joins the states of the groups with the separator
	REQUIRE(QueryText(conn, "SELECT length(finalize(combine_aggr(st))) FROM (SELECT g, v2_join(s, '; ') "
	                        "EXPORT_STATE st FROM t WHERE x < 20 GROUP BY g)") ==
	        QueryText(conn, "SELECT length(string_agg(s, '; ')) FROM t WHERE x < 20"));
	REQUIRE(QueryText(conn,
	                  "SELECT count(*) FROM (SELECT unnest(string_split(finalize(combine_aggr(st)), '; ')) "
	                  "FROM (SELECT g, v2_join(s, '; ') EXPORT_STATE st FROM t WHERE x < 20 GROUP BY g))") == "20");
	// Different separators are different states
	REQUIRE(QueryText(conn, "SELECT finalize(v2_join(s, '+') EXPORT_STATE) || finalize(v2_join(s, '*') "
	                        "EXPORT_STATE) FROM t WHERE x < 2") == "s0+s1s0*s1");

	REQUIRE_THROWS_WITH(conn.Execute("SELECT v2_join_no_state_type(s, ',') FROM t").Drain(),
	                    Catch::Contains("require a state type"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT v2_join_out_of_range(s, ',') FROM t").Drain(),
	                    Catch::Contains("out of range"));
}
