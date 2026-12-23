#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: a scalar function that binds a catalog aggregate by name with
// FunctionBindInput::CreateAggregate and runs it over its lists with BoundExpressionExecutor::ExecuteAggregate.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct AggregateData {
	BoundExpression aggregate;
	bool operator==(const AggregateData &other) const {
		return aggregate == other.aggregate;
	}
};

//! The element type of a list; any other type stands for itself, e.g. that of an unresolved parameter
LogicalType ElementType(const LogicalType &type) {
	if (type.GetTypeId() == LogicalTypeId::LIST) {
		return type.GetListChildType();
	}
	return type.Copy();
}

BoundExpression CreateListAggregate(const FunctionBindInput &input) {
	auto name = std::string(input.GetConstantArgument(1).Get<varchar_t>().view());
	std::vector<idx_t> extra;
	for (idx_t i = 2; i < input.GetArgCount(); i++) {
		extra.push_back(i);
	}
	std::vector<LogicalType> input_types;
	input_types.push_back(ElementType(input.GetArgType(0)));
	return input.CreateAggregate(name, input_types, extra);
}

void ListAggrResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	input.SetReturnType(CreateListAggregate(input).GetReturnType());
}

void ListAggrBind(ScalarFunction::BindInput &input) {
	input.SetBindData<AggregateData>(AggregateData {CreateListAggregate(input)});
}

void ListAggrInit(ScalarFunction::InitInput &input) {
	input.SetInitData<BoundExpressionExecutor>(input.GetBindData<AggregateData>().aggregate, input.GetContext());
}

void ListAggrExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	input.GetInitData<BoundExpressionExecutor>().ExecuteAggregateOverLists(input.GetArg(0), input.GetRowCount(),
	                                                                       result);
}

// The aggregate of the elements [offset, offset + length) of a list: cpp_list_window_aggr(l ANY, name VARCHAR,
// offset BIGINT, length BIGINT), through ExecuteAggregate with groups built per row
void WindowAggrResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	std::vector<LogicalType> input_types;
	input_types.push_back(ElementType(input.GetArgType(0)));
	auto name = std::string(input.GetConstantArgument(1).Get<varchar_t>().view());
	input.SetReturnType(input.CreateAggregate(name, input_types).GetReturnType());
}

void WindowAggrBind(ScalarFunction::BindInput &input) {
	std::vector<LogicalType> input_types;
	input_types.push_back(ElementType(input.GetArgType(0)));
	auto name = std::string(input.GetConstantArgument(1).Get<varchar_t>().view());
	input.SetBindData<AggregateData>(AggregateData {input.CreateAggregate(name, input_types)});
}

void WindowAggrExec(ScalarFunction::ExecInput &input) {
	auto lists = input.GetArg(0);
	lists.Flatten();
	auto offsets = input.GetArg(2);
	auto lengths = input.GetArg(3);
	offsets.Flatten();
	lengths.Flatten();
	const auto list_view = lists.GetView();
	const auto offset_view = offsets.GetView();
	const auto length_view = lengths.GetView();
	std::vector<list_entry_t> groups;
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		const auto &entry = list_view.Data<list_entry_t>()[list_view.SelAt(row)];
		list_entry_t group;
		group.offset = entry.offset + static_cast<idx_t>(offset_view.Data<int64_t>()[offset_view.SelAt(row)]);
		group.length = static_cast<idx_t>(length_view.Data<int64_t>()[length_view.SelAt(row)]);
		groups.push_back(group);
	}
	auto elements = lists.GetChild(0);
	auto result = input.GetResult();
	input.GetInitData<BoundExpressionExecutor>().ExecuteAggregate({&elements}, groups.data(), groups.size(), result);
}

void Register(Connection &conn) {
	auto &factory = conn.GetFactory();
	const auto any = factory.CreateType(LogicalTypeId::ANY);
	const auto varchar = factory.CreateType(LogicalTypeId::VARCHAR);
	const auto bigint = factory.CreateType(LogicalTypeId::BIGINT);

	auto list_aggr = ScalarFunction::Create(factory);
	list_aggr.SetName("cpp_list_aggr").SetResolveTypesCallback(ListAggrResolveTypes).SetBindCallback(ListAggrBind);
	list_aggr.SetInitCallback(ListAggrInit).SetExecCallback(ListAggrExec);
	list_aggr.SetNullHandling(FunctionNullHandling::SPECIAL);
	list_aggr.GetSignature()
	    .AddParameter("l", any)
	    .AddParameter("name", varchar)
	    .AddParameter("extra", any, FunctionParameterKind::POSITIONAL_VARIADIC)
	    .SetReturnType(any);
	conn.Register(list_aggr);

	auto window_aggr = ScalarFunction::Create(factory);
	window_aggr.SetName("cpp_list_window_aggr").SetResolveTypesCallback(WindowAggrResolveTypes);
	window_aggr.SetBindCallback(WindowAggrBind).SetInitCallback(ListAggrInit).SetExecCallback(WindowAggrExec);
	window_aggr.GetSignature()
	    .AddParameter("l", any)
	    .AddParameter("name", varchar)
	    .AddParameter("offset", bigint)
	    .AddParameter("length", bigint)
	    .SetReturnType(any);
	conn.Register(window_aggr);
}

std::string FirstText(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto value = chunk.GetVector(0).GetValue(0);
	if (value.IsNull()) {
		return "NULL";
	}
	return std::string(value.Get<varchar_t>().view());
}

} // namespace

TEST_CASE("Stable C++API: a catalog aggregate over the elements of each list", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	Register(conn);

	REQUIRE(FirstText(conn, "SELECT cpp_list_aggr([1, 2, 3], 'sum')::VARCHAR") == "6");
	REQUIRE(FirstText(conn, "SELECT cpp_list_aggr(['b', 'a'], 'max')") == "b");
	REQUIRE(FirstText(conn, "SELECT cpp_list_aggr(['a', 'b'], 'string_agg', '-')") == "a-b");
	REQUIRE(FirstText(conn, "SELECT cpp_list_aggr([]::INTEGER[], 'count')::VARCHAR") == "0");
	REQUIRE(FirstText(conn, "SELECT cpp_list_aggr(NULL::INTEGER[], 'count')::VARCHAR") == "NULL");
	REQUIRE(FirstText(conn, "SELECT string_agg(coalesce(cpp_list_aggr(l, 'sum')::VARCHAR, 'N'), ',' ORDER BY i) FROM "
	                        "(VALUES (1, [1, 2]), (2, NULL), (3, []), (4, [5])) t(i, l)") == "3,N,N,5");
	REQUIRE(FirstText(conn, "SELECT (cpp_list_aggr(list(i::VARCHAR ORDER BY i), 'string_agg', ',') = "
	                        "string_agg(i::VARCHAR, ',' ORDER BY i))::VARCHAR FROM range(3000) t(i)") == "true");
	REQUIRE(FirstText(conn, "SELECT cpp_list_aggr(list(i), 'median')::VARCHAR FROM range(11) t(i)") == "5.0");
	// a dictionary list vector is read too
	REQUIRE(FirstText(conn, "SELECT string_agg(cpp_list_aggr(l, 'sum')::VARCHAR, ',' ORDER BY i) FROM (SELECT i, "
	                        "CASE WHEN i % 2 = 0 THEN [1, 2] ELSE [3] END l FROM range(4) t(i))") == "3,3,3,3");

	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_list_aggr([1], 'nosuch_aggregate')").Drain(),
	                    Catch::Contains("does not exist"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_list_aggr([1], 'abs')").Drain(),
	                    Catch::Contains("is not an aggregate function"));
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_list_aggr([1, 2], 'arg_min', i) FROM range(2) t(i)").Drain(),
	                    Catch::Contains("extra arguments must be constant"));
	REQUIRE_THROWS_WITH(conn.Execute("PREPARE cpp_nosuch AS SELECT cpp_list_aggr(?, 'nosuch_aggregate')").Drain(),
	                    Catch::Contains("does not exist"));
	conn.Execute("PREPARE cpp_sum AS SELECT cpp_list_aggr(?, 'sum')::VARCHAR").Drain();
	REQUIRE(FirstText(conn, "EXECUTE cpp_sum([4, 5])") == "9");
}

TEST_CASE("Stable C++API: a catalog aggregate over groups of rows", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	Register(conn);

	REQUIRE(FirstText(conn, "SELECT cpp_list_window_aggr([1, 2, 3, 4], 'sum', 1, 2)::VARCHAR") == "5");
	REQUIRE(FirstText(conn, "SELECT cpp_list_window_aggr(['a', 'b', 'c'], 'string_agg', 1, 2)") == "b,c");
	REQUIRE(FirstText(conn, "SELECT cpp_list_window_aggr([1, 2, 3], 'sum', 1, 0)::VARCHAR") == "NULL");
	REQUIRE(FirstText(conn, "SELECT string_agg(cpp_list_window_aggr(l, 'sum', 1, 2)::VARCHAR, ',' ORDER BY i) FROM "
	                        "(VALUES (1, [1, 2, 3]), (2, [4, 5, 6, 7])) t(i, l)") == "5,11");
}
