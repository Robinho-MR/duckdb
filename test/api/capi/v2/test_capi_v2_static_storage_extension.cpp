#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

#include <string>

//! Defined by test/api/capi/v2/static_extension/cpp_api_static_storage_demo.cpp, built as a static V2 C API extension.
extern "C" void cpp_api_static_storage_demo_init_c_api_v2(struct duckdb_v2_extension_input *input);
extern std::string cpp_api_static_storage_demo_default_error;
std::string cpp_api_static_storage_demo_instance_report();

using namespace duckdb;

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
			// the catalog standing in for a real backend is in memory and takes no options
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

void RequireError(Connection &con, const string &sql, const string &expected) {
	auto result = con.Query(sql);
	if (!result->HasError()) {
		Printer::Print("Unexpectedly succeeded: " + sql);
	}
	REQUIRE(result->HasError());
	if (!StringUtil::Contains(result->GetError(), expected)) {
		Printer::Print(result->GetError());
	}
	REQUIRE(StringUtil::Contains(result->GetError(), expected));
}

} // namespace

TEST_CASE("Test the extension-only objects of a statically linked V2 C API extension", "[capi_v2]") {
	DBConfig config;
	StorageExtension::Register(config, "cpp_demo_backend", make_shared_ptr<RecordingStorageExtension>());
	auto db = make_uniq<DuckDB>(nullptr, &config);
	auto connection = make_uniq<Connection>(*db);
	auto &con = *connection;
	REQUIRE_NO_FAIL(con.Query("SET autoload_known_extensions = false"));
	REQUIRE_NO_FAIL(con.Query("SET autoinstall_known_extensions = false"));

	db->LoadStaticCAPIExtensionV2("cpp_api_static_storage_demo", cpp_api_static_storage_demo_init_c_api_v2);

	SECTION("A provider cannot be the default of a type another extension defines") {
		REQUIRE(StringUtil::Contains(cpp_api_static_storage_demo_default_error, "gcs"));
	}

	SECTION("Secrets stored in the extension's secret storage") {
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

		auto best = con.Query("SELECT name, storage FROM which_secret('demo://a/b/c', 'cpp_demo_token')");
		REQUIRE(CHECK_COLUMN(best, 0, {"t2"}));
		auto scoped = con.Query("SELECT name, storage FROM which_secret('demo://a/x', 'cpp_demo_token')");
		REQUIRE(CHECK_COLUMN(scoped, 0, {"t1"}));
		REQUIRE(CHECK_COLUMN(scoped, 1, {"cpp_demo_store"}));

		// the context lists the secrets of every storage, each scored against a path
		auto scores = con.Query("SELECT cpp_demo_secret_scores('demo://a/b/c'), cpp_demo_secret_scores('other://x')");
		REQUIRE(CHECK_COLUMN(scores, 0, {"t2@memory=10;t1@cpp_demo_store=8;"}));
		REQUIRE(CHECK_COLUMN(scores, 1, {""}));

		// the storage is temporary
		RequireError(con, "CREATE PERSISTENT SECRET t3 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x')",
		             "temporary secret storage");
		RequireError(con, "CREATE SECRET t1 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x')",
		             "cpp_demo_store already holds t1");
		REQUIRE_NO_FAIL(con.Query("CREATE SECRET IF NOT EXISTS t1 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x')"));
		auto kept = con.Query("SELECT scope FROM duckdb_secrets() WHERE name = 't1'");
		REQUIRE(CHECK_COLUMN(kept, 0, {Value::LIST({Value("demo://a")})}));
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE OR REPLACE SECRET t1 IN cpp_demo_store (TYPE cpp_demo_token, TOKEN 'x', SCOPE 'demo://z')"));
		auto replaced = con.Query("SELECT scope FROM duckdb_secrets() WHERE name = 't1'");
		REQUIRE(CHECK_COLUMN(replaced, 0, {Value::LIST({Value("demo://z")})}));

		REQUIRE_NO_FAIL(con.Query("DROP SECRET t1 FROM cpp_demo_store"));
		RequireError(con, "DROP SECRET t1 FROM cpp_demo_store", "t1");
		REQUIRE_NO_FAIL(con.Query("DROP SECRET IF EXISTS t1 FROM cpp_demo_store"));
		auto remaining = con.Query("SELECT name FROM duckdb_secrets()");
		REQUIRE(CHECK_COLUMN(remaining, 0, {"t2"}));
	}

	SECTION("A provider of a type another extension defines") {
		// registering it did not load httpfs, which defines the type, so it is not usable yet
		auto loaded = con.Query("SELECT count(*) FROM duckdb_extensions() WHERE extension_name = 'httpfs' AND loaded");
		REQUIRE(CHECK_COLUMN(loaded, 0, {0}));
		RequireError(con, "CREATE SECRET f1 (TYPE s3, PROVIDER cpp_demo)", "httpfs");
	}

	SECTION("Attaches forwarded to another database type") {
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
		RequireError(con, "ATTACH 'q' AS f2 (TYPE cpp_demo_forward, target 'cpp_demo_describe', keep 'k')",
		             "path=forwarded:q options=added:f2|q;keep:k; user_data=described");
		RequireError(con, "ATTACH 'q' AS f3 (TYPE cpp_demo_forward)", "did not forward the attach");
		RequireError(con, "ATTACH 'q' AS f4 (TYPE cpp_demo_forward, target 'cpp_demo_nope')",
		             "the 'cpp_demo_nope' storage type is required");
		RequireError(con, "ATTACH 'q' AS f5 (TYPE cpp_demo_forward, target 'cpp_demo_forward')",
		             "cannot forward an attach to itself");
		RequireError(con, "ATTACH 'q' AS f6 (TYPE cpp_demo_forward, target 'cpp_demo_backend', twice true)",
		             "The attach was forwarded already");
		auto attached = con.Query("SELECT count(*) FROM duckdb_databases() WHERE database_name LIKE 'f_'");
		REQUIRE(CHECK_COLUMN(attached, 0, {0}));
	}

	SECTION("Database types by name") {
		auto found =
		    con.Query("SELECT cpp_demo_find_type('cpp_demo_forward'), cpp_demo_find_type('CPP_DEMO_DESCRIBE'), "
		              "cpp_demo_find_type('cpp_demo_backend'), cpp_demo_find_type('cpp_demo_nope')");
		REQUIRE(CHECK_COLUMN(found, 0, {"cpp_api_static_storage_demo"}));
		REQUIRE(CHECK_COLUMN(found, 1, {"cpp_api_static_storage_demo"}));
		REQUIRE(CHECK_COLUMN(found, 2, {""}));
		REQUIRE(CHECK_COLUMN(found, 3, {Value()}));
	}

	SECTION("External resource types") {
		auto types = con.Query("SELECT kind, create_function, status_function, destroy_function, resolve_function, "
		                       "list_function, origin FROM duckdb_external_resource_types() WHERE name = "
		                       "'cpp_demo.thing'");
		REQUIRE(CHECK_COLUMN(types, 0, {"storage"}));
		REQUIRE(CHECK_COLUMN(types, 1, {"cpp_demo_thing_create"}));
		REQUIRE(CHECK_COLUMN(types, 2, {"cpp_demo_thing_status"}));
		REQUIRE(CHECK_COLUMN(types, 3, {Value()}));
		REQUIRE(CHECK_COLUMN(types, 4, {Value()}));
		REQUIRE(CHECK_COLUMN(types, 5, {"cpp_demo_thing_list"}));
		REQUIRE(CHECK_COLUMN(types, 6, {"extension"}));
	}

	SECTION("A weak reference to the database") {
		REQUIRE_NO_FAIL(con.Query("SET GLOBAL threads = 3"));
		REQUIRE(cpp_api_static_storage_demo_instance_report() ==
		        "alive=1 same=1 threads=3 missing=0 transport=1 http_error=1");
		// the reference does not keep the database alive
		connection.reset();
		db.reset();
		REQUIRE(cpp_api_static_storage_demo_instance_report() == "alive=0 same=1 threw");
	}
}
