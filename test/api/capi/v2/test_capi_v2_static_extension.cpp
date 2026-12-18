#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "test_capi_v2.hpp"

#include <string>

//! Defined by test/api/capi/v2/static_extension/cpp_api_static_demo.cpp, built as a static V2 C API extension.
extern "C" void cpp_api_static_demo_init_c_api_v2(struct duckdb_v2_extension_input *input);
//! What registering a second storage under the tie-break offset of the first threw, in the demo.
extern std::string cpp_api_static_demo_storage_offset_error;

//! An extension that registers nothing.
extern "C" void capi_v2_static_noop_init_c_api_v2(struct duckdb_v2_extension_input *) {
}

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

	// The log sink the entrypoint registered through duckdb_v2_extension_register_log_sink is attributed to it
	auto sinks = con.Query("SELECT internal, extension_name FROM duckdb_log_sink_types() WHERE name = 'cpp_demo_sink'");
	REQUIRE(CHECK_COLUMN(sinks, 0, {false}));
	REQUIRE(CHECK_COLUMN(sinks, 1, {"cpp_api_static_demo"}));

	// The replacement scan it registered through duckdb_v2_extension_register_replacement_scan is attributed too.
	// V2 scans carry no name, so the row is found by position, it was registered last.
	auto scans = con.Query("SELECT name, internal, extension_name FROM duckdb_replacement_scans() "
	                       "WHERE position = (SELECT max(position) FROM duckdb_replacement_scans())");
	REQUIRE(CHECK_COLUMN(scans, 0, {Value()}));
	REQUIRE(CHECK_COLUMN(scans, 1, {false}));
	REQUIRE(CHECK_COLUMN(scans, 2, {"cpp_api_static_demo"}));

	// The listed scan is the one the binder consults, it claims cpp_demo_scan_target
	auto claimed = con.Query("SELECT answer FROM cpp_demo_scan_target");
	REQUIRE(CHECK_COLUMN(claimed, 0, {42}));

	// The index type it registered through duckdb_v2_extension_register_index_type is attributed too.
	auto index_types =
	    con.Query("SELECT internal, extension_name FROM duckdb_index_types() WHERE name = 'cpp_demo_index'");
	REQUIRE(CHECK_COLUMN(index_types, 0, {false}));
	REQUIRE(CHECK_COLUMN(index_types, 1, {"cpp_api_static_demo"}));

	// It registered a COPY TO only copy function, and one reading COPY FROM through its table function cpp_demo_rows
	auto copy_path = TestCreatePath("cpp_demo_copy_to.out");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT 1 AS i) TO '" + copy_path + "' (FORMAT cpp_demo_copy_to)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cpp_demo_target(i BIGINT)"));
	auto copied = con.Query("COPY cpp_demo_target FROM '" + copy_path + "' (FORMAT cpp_demo_copy_from)");
	REQUIRE(CHECK_COLUMN(copied, 0, {3}));
	auto copied_rows = con.Query("SELECT sum(i) FROM cpp_demo_target");
	REQUIRE(CHECK_COLUMN(copied_rows, 0, {3}));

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
		// A failed registration destroys the user data right away
		LoadedProbe rejected;
		duckdb_v2_opaque rejected_data = {&rejected, DestroyLoadedProbe, nullptr};
		REQUIRE(duckdb_v2_instance_register_extension_loaded_callback(nullptr, RecordLoadedExtension, &rejected_data,
		                                                              nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(rejected.destroyed == 1);
		rejected_data = {&rejected, DestroyLoadedProbe, nullptr};
		REQUIRE(duckdb_v2_instance_register_extension_loaded_callback(fx.instance, nullptr, &rejected_data, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(rejected.destroyed == 2);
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

TEST_CASE("V2 extension: the C++ API runs a callback after each extension that loads", "[capi_v2]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CALL enable_logging()"));
	REQUIRE_NO_FAIL(con.Query("SET logging_level='info'"));

	// The demo registers its callback through Extension::OnExtensionLoaded, which also sees the demo's own load finish
	db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);
	db.LoadStaticCAPIExtensionV2("capi_v2_static_noop", capi_v2_static_noop_init_c_api_v2);

	auto logs = con.Query("SELECT message FROM duckdb_logs WHERE type = 'CppApiStaticDemo' AND message LIKE '%saw%' "
	                      "ORDER BY message");
	REQUIRE(CHECK_COLUMN(
	    logs, 0,
	    {"cpp_api_static_demo saw capi_v2_static_noop load", "cpp_api_static_demo saw cpp_api_static_demo load"}));
}

TEST_CASE("Test the secret storage of a statically linked V2 C API extension", "[capi_v2]") {
	DuckDB db(nullptr);
	Connection con(db);
	db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);
	auto require_error = [&](const string &sql, const string &expected) {
		auto result = con.Query(sql);
		REQUIRE(result->HasError());
		INFO(result->GetError());
		REQUIRE(StringUtil::Contains(result->GetError(), expected));
	};

	// the storage was given the lowest free tie-break offset, so a second storage asking for it was refused
	REQUIRE(StringUtil::Contains(cpp_api_static_demo_storage_offset_error, "tie break score collides"));

	REQUIRE_NO_FAIL(con.Query("CREATE SECRET t1 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'abc', "
	                          "SCOPE 'demo://a')"));
	REQUIRE_NO_FAIL(con.Query("CREATE SECRET t2 (TYPE cpp_demo_token, TOKEN 'def', SCOPE 'demo://a/b')"));

	auto listed = con.Query("SELECT name, provider, persistent, storage FROM duckdb_secrets() ORDER BY name");
	REQUIRE(CHECK_COLUMN(listed, 0, {"t1", "t2"}));
	REQUIRE(CHECK_COLUMN(listed, 1, {"config", "config"}));
	REQUIRE(CHECK_COLUMN(listed, 2, {false, false}));
	REQUIRE(CHECK_COLUMN(listed, 3, {"cpp_demo_store", "memory"}));
	// the storage saw the secret and its context, and the token stays redacted
	auto stamped = con.Query("SELECT secret_string LIKE '%stored_persist_type=temporary%', secret_string LIKE "
	                         "'%stored_with_context=true%', secret_string LIKE '%token=redacted%' FROM "
	                         "duckdb_secrets() WHERE name = 't1'");
	REQUIRE(CHECK_COLUMN(stamped, 0, {true}));
	REQUIRE(CHECK_COLUMN(stamped, 1, {true}));
	REQUIRE(CHECK_COLUMN(stamped, 2, {true}));

	// lookups pick the best scope across the storages
	auto best = con.Query("SELECT name, storage FROM which_secret('demo://a/b/c', 'cpp_demo_token')");
	REQUIRE(CHECK_COLUMN(best, 0, {"t2"}));
	auto scoped = con.Query("SELECT name, storage FROM which_secret('demo://a/x', 'cpp_demo_token')");
	REQUIRE(CHECK_COLUMN(scoped, 0, {"t1"}));
	REQUIRE(CHECK_COLUMN(scoped, 1, {"cpp_demo_store"}));

	// the storage is temporary, and decides on conflicts itself
	require_error("CREATE PERSISTENT SECRET t3 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x')",
	              "temporary secret storage");
	require_error("CREATE SECRET t1 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x')",
	              "cpp_demo_store already holds t1");
	REQUIRE_NO_FAIL(con.Query("CREATE SECRET IF NOT EXISTS t1 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x')"));
	auto kept = con.Query("SELECT scope FROM duckdb_secrets() WHERE name = 't1'");
	REQUIRE(CHECK_COLUMN(kept, 0, {Value::LIST({Value("demo://a")})}));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE OR REPLACE SECRET t1 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x', SCOPE 'demo://z')"));
	auto replaced = con.Query("SELECT scope FROM duckdb_secrets() WHERE name = 't1'");
	REQUIRE(CHECK_COLUMN(replaced, 0, {Value::LIST({Value("demo://z")})}));

	REQUIRE_NO_FAIL(con.Query("DROP SECRET t1 FROM cpp_demo_store"));
	require_error("DROP SECRET t1 FROM cpp_demo_store", "t1");
	REQUIRE_NO_FAIL(con.Query("DROP SECRET IF EXISTS t1 FROM cpp_demo_store"));
	auto remaining = con.Query("SELECT name FROM duckdb_secrets()");
	REQUIRE(CHECK_COLUMN(remaining, 0, {"t2"}));
}

namespace {

//! What the backend the demo forwards to was last handed
struct BackendAttach {
	string path;
	string options;
};

BackendAttach &LastBackendAttach() {
	static BackendAttach attach;
	return attach;
}

//! A database type standing in for a real backend: it records the attach and attaches an in-memory database
struct RecordingStorageExtension : StorageExtension {
	RecordingStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &options) -> duckdb::unique_ptr<Catalog> {
			auto &last = LastBackendAttach();
			last.path = info.path;
			map<string, string> sorted;
			for (auto &option : options.options) {
				sorted[option.first] = option.second.ToString();
			}
			last.options.clear();
			for (auto &option : sorted) {
				last.options += option.first + "=" + option.second + ";";
			}
			info.path = ":memory:";
			info.options.clear();
			options.options.clear();
			return make_uniq_base<Catalog, DuckCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> duckdb::unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("Test the forwarding database types of a statically linked V2 C API extension", "[capi_v2]") {
	DBConfig config;
	StorageExtension::Register(config, "cpp_demo_backend", make_shared_ptr<RecordingStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	db.LoadStaticCAPIExtensionV2("cpp_api_static_demo", cpp_api_static_demo_init_c_api_v2);
	auto require_error = [&](const string &sql, const string &expected) {
		auto result = con.Query(sql);
		REQUIRE(result->HasError());
		INFO(result->GetError());
		REQUIRE(StringUtil::Contains(result->GetError(), expected));
	};

	// the types are attributed to the extension that registered them
	auto types = con.Query("SELECT name, extension_name FROM duckdb_storage_extensions() WHERE name LIKE 'cpp_demo_%' "
	                       "ORDER BY name");
	REQUIRE(CHECK_COLUMN(types, 0, {"cpp_demo_backend", "cpp_demo_describe", "cpp_demo_forward"}));
	REQUIRE(CHECK_COLUMN(types, 1, {Value(), "cpp_api_static_demo", "cpp_api_static_demo"}));

	REQUIRE_NO_FAIL(con.Query("ATTACH 'p' AS f1 (TYPE cpp_demo_forward, target 'cpp_demo_backend', drop_me 1, "
	                          "keep 'k')"));
	REQUIRE(LastBackendAttach().path == "forwarded:p");
	REQUIRE(LastBackendAttach().options == "added=f1|p;keep=k;");
	// the database the backend attached is usable, through the transaction manager it created
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE f1.t AS SELECT 42 AS answer"));
	auto answer = con.Query("SELECT answer FROM f1.t");
	REQUIRE(CHECK_COLUMN(answer, 0, {42}));
	REQUIRE_NO_FAIL(con.Query("DETACH f1"));

	// a forwarding type can forward to another forwarding type
	require_error("ATTACH 'q' AS f2 (TYPE cpp_demo_forward, target 'cpp_demo_describe', keep 'k')",
	              "path=forwarded:q options=added:f2|q;keep:k; user_data=described");
	require_error("ATTACH 'q' AS f3 (TYPE cpp_demo_forward)", "did not forward the attach");
	require_error("ATTACH 'q' AS f4 (TYPE cpp_demo_forward, target 'cpp_demo_nope')",
	              "the 'cpp_demo_nope' storage type is required");
	require_error("ATTACH 'q' AS f5 (TYPE cpp_demo_forward, target 'cpp_demo_forward')",
	              "cannot forward an attach to itself");
	require_error("ATTACH 'q' AS f6 (TYPE cpp_demo_forward, target 'cpp_demo_backend', twice true)",
	              "The attach was forwarded already");
	auto attached = con.Query("SELECT count(*) FROM duckdb_databases() WHERE database_name LIKE 'f_'");
	REQUIRE(CHECK_COLUMN(attached, 0, {0}));
}
