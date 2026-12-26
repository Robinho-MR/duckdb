#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

TEST_CASE("ExtensionLoader adds an aggregate overload under an existing name", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	ExtensionInfo extension_info {};
	ExtensionActiveLoad load_info {*db.instance, extension_info, "aggregate_overload_test", ""};
	ExtensionLoader loader {load_info};

	// loader_count(x) and loader_count(), registered one at a time
	const auto count = CountFun::GetFunctions();
	auto overload = [&](idx_t index) {
		AggregateFunction function = *count.functions[index];
		function.SetName("loader_count");
		return function;
	};
	REQUIRE(count.functions.size() == 2);
	REQUIRE(count.functions[0]->GetSignature().GetParameterCount() == 1);
	loader.RegisterFunction(overload(0));
	loader.RegisterFunction(overload(1));

	const char *both = "SELECT loader_count(x), loader_count() FROM (VALUES (1), (NULL), (3)) t(x)";
	auto result = con.Query(both);
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(CHECK_COLUMN(result, 1, {3}));

	// a signature that is already registered is refused, and both overloads stay
	REQUIRE_THROWS_WITH(loader.RegisterFunction(overload(1)),
	                    Catch::Contains("loader_count") && Catch::Contains("already exists"));

	// both overloads bind again from a serialized plan
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_serializer = true"));
	result = con.Query(both);
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(CHECK_COLUMN(result, 1, {3}));
}
