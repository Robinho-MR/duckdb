#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/main/database.hpp"
#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "test_capi_v2.hpp"

//! Defined by test/api/capi/v2/static_extension/cpp_api_static_demo.cpp, built as a static V2 C API extension.
extern "C" void cpp_api_static_demo_init_c_api_v2(struct duckdb_v2_extension_input *input);

using namespace duckdb;

TEST_CASE("Test loading a statically linked V2 C API extension", "[capi_v2]") {
	DuckDB db(nullptr);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CALL enable_logging()"));
	REQUIRE_NO_FAIL(con.Query("SET logging_level='info'"));

	db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);

	auto loaded = con.Query("SELECT count(*) FROM duckdb_extensions() WHERE extension_name = 'cpp_api_static_demo' AND "
	                        "loaded");
	REQUIRE(CHECK_COLUMN(loaded, 0, {1}));

	// The entrypoint bound a type and logged through the context DuckDB opened for it, which is what proves the static
	// path hands out a usable context even though no client connection was involved in the load.
	auto logs = con.Query("SELECT message FROM duckdb_logs WHERE type = 'CppApiStaticDemo'");
	REQUIRE(CHECK_COLUMN(logs, 0, {"cpp_api_static_demo loaded, parsed DECIMAL(18,3)"}));

	// The entrypoint registered a scalar function through the C++ wrapper. It reads all three data slots:
	// 5 * factor(3) + 2 + offset(3 + 7) = 27.
	auto madd = con.Query("SELECT cpp_demo_madd(5, 2)");
	REQUIRE(CHECK_COLUMN(madd, 0, {27}));

	// And it runs vectorized over a table, with the bind/init data recomputed per query.
	auto vectorized = con.Query("SELECT sum(cpp_demo_madd(r::INTEGER, 1)) FROM range(100) t(r)");
	REQUIRE(CHECK_COLUMN(vectorized, 0, {3 * 4950 + 100 * 11}));

	// Loading it a second time is a no-op rather than an error
	db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);
}

namespace {

struct LoadedProbe {
	std::vector<std::string> names;
	bool ran_query = false;
	bool fail = false;
	int destroyed = 0;
};

void RecordLoadedExtension(duckdb_v2_connection_handle conn, const char *name, idx_t name_length, void *user_data,
                           duckdb_v2_error_info_handle *err) {
	auto &probe = *static_cast<LoadedProbe *>(user_data);
	probe.names.emplace_back(name, name_length);
	// The connection runs SQL, e.g. a function of the loaded extension
	probe.ran_query = test_capi_v2::RunSql(conn, "SELECT cpp_demo_madd(5, 2)") == DUCKDB_V2_ERROR_NONE;
	if (probe.fail) {
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	}
}

void DestroyLoadedProbe(void *data) {
	static_cast<LoadedProbe *>(data)->destroyed++;
}

} // namespace

TEST_CASE("V2 extension: a callback runs after each extension that loads", "[capi_v2]") {
	LoadedProbe probe;
	{
		test_capi_v2::EnvFixture fx;
		duckdb_v2_opaque user_data = {&probe, DestroyLoadedProbe, nullptr};
		REQUIRE(duckdb_v2_instance_register_extension_loaded_callback(fx.instance, RecordLoadedExtension, &user_data,
		                                                              nullptr) == DUCKDB_V2_ERROR_NONE);
		auto &db = duckdb::capiv2::Convert(fx.instance)->GetDatabase();
		db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);
		REQUIRE(probe.names == std::vector<std::string> {"cpp_api_static_demo"});
		REQUIRE(probe.ran_query);
		// Loading it again does not finish another load
		db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);
		REQUIRE(probe.names.size() == 1);
		REQUIRE(probe.destroyed == 0);

		REQUIRE(duckdb_v2_instance_register_extension_loaded_callback(fx.instance, nullptr, nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_instance_register_extension_loaded_callback(nullptr, RecordLoadedExtension, nullptr,
		                                                              nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_extension_register_extension_loaded_callback(nullptr, RecordLoadedExtension, nullptr,
		                                                               nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	// The instance destroys the user data
	REQUIRE(probe.destroyed == 1);
}

TEST_CASE("V2 extension: a failing loaded callback does not fail the load", "[capi_v2]") {
	LoadedProbe probe;
	probe.fail = true;
	test_capi_v2::EnvFixture fx;
	duckdb_v2_opaque user_data = {&probe, nullptr, nullptr};
	REQUIRE(duckdb_v2_instance_register_extension_loaded_callback(fx.instance, RecordLoadedExtension, &user_data,
	                                                              nullptr) == DUCKDB_V2_ERROR_NONE);
	auto &db = duckdb::capiv2::Convert(fx.instance)->GetDatabase();
	db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);
	REQUIRE(probe.names.size() == 1);
	REQUIRE(test_capi_v2::RunSql(fx.conn, "SELECT cpp_demo_madd(5, 2)") == DUCKDB_V2_ERROR_NONE);
}
