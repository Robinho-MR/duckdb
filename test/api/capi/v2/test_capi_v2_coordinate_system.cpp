#include "test_capi_v2.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 coordinate system provider tests: a provider of our own resolves names such as `TEST:1`, which GEOMETRY types,
// st_crs and duckdb_coordinate_systems() then see.
//
// Callbacks avoid Catch assertions: they run inside DuckDB, under its catalog lock. They record what they see, and the
// test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// What the provider knows and saw, carried in its user data.
struct ProviderState {
	//! The authority the provider resolves names to; tells providers apart
	std::string auth_name = "TEST";
	//! Names the provider resolves
	std::vector<std::string> known = {"TEST:1", "TEST:2", "TEST:3"};
	//! Names the list callback reports
	std::vector<std::string> listed = {"TEST:1", "TEST:2"};
	//! A name whose lookup reports an error
	std::string failing = "TEST:9";
	std::vector<std::string> lookups;
	idx_t lists = 0;
	bool *destroyed = nullptr;
};

void DestroyProviderState(void *ptr) {
	auto state = static_cast<ProviderState *>(ptr);
	if (state->destroyed) {
		*state->destroyed = true;
	}
	delete state;
}

void ProviderLookup(duckdb_v2_coordinate_system_info_handle info, void *user_data, const char *name, idx_t name_length,
                    duckdb_v2_error_info_handle *err) {
	auto &state = *static_cast<ProviderState *>(user_data);
	const std::string requested(name, name_length);
	state.lookups.push_back(requested);
	if (requested == state.failing) {
		const std::string message = "the provider cannot resolve " + requested;
		duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_error_info_set_text(*err, message.data(), message.size());
		return;
	}
	for (auto &known : state.known) {
		if (known != requested) {
			continue;
		}
		const auto code = requested.substr(requested.find(':') + 1);
		const std::string projjson = R"({"type":"GeographicCRS","name":")" + requested + R"("})";
		const std::string wkt2 = R"(GEOGCRS[")" + requested + R"("])";
		duckdb_v2_coordinate_system_info_set(info, state.auth_name.data(), state.auth_name.size(), code.data(),
		                                     code.size(), projjson.data(), projjson.size(), wkt2.data(), wkt2.size(),
		                                     err);
		return;
	}
}

void ProviderList(duckdb_v2_coordinate_system_list_handle list, void *user_data, duckdb_v2_error_info_handle *err) {
	auto &state = *static_cast<ProviderState *>(user_data);
	state.lists++;
	for (auto &name : state.listed) {
		if (duckdb_v2_coordinate_system_list_add_name(list, name.data(), name.size(), err) != DUCKDB_V2_ERROR_NONE) {
			return;
		}
	}
}

duckdb_v2_coordinate_system_provider_handle MakeProvider(ProviderState *state, bool with_list = true) {
	duckdb_v2_coordinate_system_provider_handle provider = nullptr;
	REQUIRE(duckdb_v2_coordinate_system_provider_create(&provider, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_coordinate_system_provider_set_lookup_callback(provider, ProviderLookup, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	if (with_list) {
		REQUIRE(duckdb_v2_coordinate_system_provider_set_list_callback(provider, ProviderList, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	duckdb_v2_opaque user_data = {state, DestroyProviderState, nullptr};
	REQUIRE(duckdb_v2_coordinate_system_provider_set_user_data(provider, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	return provider;
}

void RegisterProvider(duckdb_v2_instance_handle instance, duckdb_v2_coordinate_system_provider_handle provider) {
	auto rc = duckdb_v2_instance_register_coordinate_system_provider(instance, provider, nullptr);
	duckdb_v2_coordinate_system_provider_destroy(&provider);
	REQUIRE(rc == DUCKDB_V2_ERROR_NONE);
}

// Runs a query producing a single VARCHAR cell.
std::string CrsQueryText(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_value_handle value = nullptr;
	REQUIRE(duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_vector_get_value(vec, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
	const char *text = nullptr;
	idx_t text_length = 0;
	auto rc = duckdb_v2_value_get_varchar(value, &text, &text_length, nullptr);
	std::string out = rc == DUCKDB_V2_ERROR_NONE ? std::string(text, text_length) : std::string("<error>");
	duckdb_v2_value_destroy(&value);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);
	return out;
}

// The error a query fails with while it is bound, or the empty string when it binds.
std::string BindError(duckdb_v2_connection_handle conn, std::string_view sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	std::string message;
	if (rc != DUCKDB_V2_ERROR_NONE) {
		const char *text = nullptr;
		idx_t text_length = 0;
		if (err && duckdb_v2_error_info_get_text(err, &text, &text_length) == DUCKDB_V2_ERROR_NONE) {
			message = std::string(text, text_length);
		} else {
			message = "<no message>";
		}
	}
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_result_destroy(&result);
	return message;
}

idx_t Count(const std::vector<std::string> &names, const std::string &name) {
	idx_t count = 0;
	for (auto &entry : names) {
		count += entry == name;
	}
	return count;
}

} // namespace

TEST_CASE("V2 coordinate system provider: names resolve", "[capi_v2]") {
	EnvFixture fx;
	auto *state = new ProviderState();
	RegisterProvider(fx.instance, MakeProvider(state));

	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('TEST:1'))") == "TEST:1");
	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs(st_setcrs('POINT(1 2)'::GEOMETRY, 'TEST:2'))") == "TEST:2");
	// A resolved name is kept: the provider is not asked again
	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs('POINT(3 4)'::GEOMETRY('TEST:1'))") == "TEST:1");
	REQUIRE(Count(state->lookups, "TEST:1") == 1);
	// DuckDB's own coordinate systems are resolved without asking the provider
	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('OGC:CRS84'))") == "OGC:CRS84");
	REQUIRE(Count(state->lookups, "OGC:CRS84") == 0);

	// A table column keeps the coordinate system
	ExecSQL(fx.conn, "CREATE TABLE t (g GEOMETRY('TEST:1'))");
	ExecSQL(fx.conn, "INSERT INTO t VALUES ('POINT(1 2)')");
	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs(g) FROM t") == "TEST:1");
}

TEST_CASE("V2 coordinate system provider: unknown names and failing lookups", "[capi_v2]") {
	EnvFixture fx;
	auto *state = new ProviderState();
	RegisterProvider(fx.instance, MakeProvider(state));

	REQUIRE_THAT(BindError(fx.conn, "SELECT 'POINT(1 2)'::GEOMETRY('NOPE:1')"),
	             Catch::Contains("unrecognized coordinate system 'NOPE:1'"));
	REQUIRE(Count(state->lookups, "NOPE:1") >= 1);
	REQUIRE_THAT(BindError(fx.conn, "SELECT 'POINT(1 2)'::GEOMETRY('TEST:9')"),
	             Catch::Contains("the provider cannot resolve TEST:9"));
	// The failed lookups leave the provider usable
	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('TEST:1'))") == "TEST:1");
}

TEST_CASE("V2 coordinate system provider: duckdb_coordinate_systems lists the provider", "[capi_v2]") {
	EnvFixture fx;
	auto *state = new ProviderState();
	RegisterProvider(fx.instance, MakeProvider(state));

	REQUIRE(CrsQueryText(fx.conn,
	                  "SELECT string_agg(crs_name || '=' || auth_name || '/' || auth_code || '/' || wkt2_2019, "
	                  "',' ORDER BY crs_name) FROM duckdb_coordinate_systems() WHERE crs_name LIKE 'TEST:%'") ==
	        R"(TEST:1=TEST/1/GEOGCRS["TEST:1"],TEST:2=TEST/2/GEOGCRS["TEST:2"])");
	REQUIRE(state->lists >= 1);
	// DuckDB's own coordinate systems are still listed
	REQUIRE(CrsQueryText(fx.conn, "SELECT string_agg(crs_name, ',' ORDER BY crs_name) FROM duckdb_coordinate_systems() "
	                           "WHERE crs_name LIKE 'OGC:%'") == "OGC:CRS83,OGC:CRS84");
	// A name the provider resolves without listing it still resolves once everything listed was created
	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('TEST:3'))") == "TEST:3");
	REQUIRE(CrsQueryText(fx.conn, "SELECT string_agg(crs_name, ',' ORDER BY crs_name) FROM duckdb_coordinate_systems() "
	                           "WHERE crs_name LIKE 'TEST:%'") == "TEST:1,TEST:2,TEST:3");
}

TEST_CASE("V2 coordinate system provider: providers are asked in registration order", "[capi_v2]") {
	EnvFixture fx;
	auto *first = new ProviderState();
	first->auth_name = "FIRST";
	first->known = {"BOTH:1", "FIRST:1"};
	first->listed = {};
	auto *second = new ProviderState();
	second->auth_name = "SECOND";
	second->known = {"BOTH:1", "SECOND:1"};
	second->listed = {};
	RegisterProvider(fx.instance, MakeProvider(first, false));
	RegisterProvider(fx.instance, MakeProvider(second, false));

	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('SECOND:1'))") == "SECOND:1");
	REQUIRE(Count(first->lookups, "SECOND:1") >= 1);
	// The first provider that resolves a name wins: the type refers to the coordinate system by its AUTH:CODE
	REQUIRE(CrsQueryText(fx.conn, "SELECT st_crs('POINT(1 2)'::GEOMETRY('BOTH:1'))") == "FIRST:1");
	REQUIRE(CrsQueryText(fx.conn, "SELECT auth_name FROM duckdb_coordinate_systems() WHERE crs_name = 'BOTH:1'") ==
	        "FIRST");
	REQUIRE(Count(second->lookups, "BOTH:1") == 0);
}

TEST_CASE("V2 coordinate system provider: registration", "[capi_v2]") {
	EnvFixture fx;
	SECTION("a lookup callback is required") {
		duckdb_v2_coordinate_system_provider_handle provider = nullptr;
		REQUIRE(duckdb_v2_coordinate_system_provider_create(&provider, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_instance_register_coordinate_system_provider(fx.instance, provider, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_coordinate_system_provider_destroy(&provider);
		REQUIRE(provider == nullptr);
	}
	SECTION("the user data is freed with the instance") {
		bool destroyed = false;
		{
			EnvFixture other;
			auto *state = new ProviderState();
			state->destroyed = &destroyed;
			RegisterProvider(other.instance, MakeProvider(state));
			REQUIRE_FALSE(destroyed);
		}
		REQUIRE(destroyed);
	}
	SECTION("an unregistered provider frees its user data") {
		bool destroyed = false;
		auto *state = new ProviderState();
		state->destroyed = &destroyed;
		auto provider = MakeProvider(state);
		duckdb_v2_coordinate_system_provider_destroy(&provider);
		REQUIRE(destroyed);
	}
	SECTION("null handles are rejected, and destroy is null-safe") {
		REQUIRE(duckdb_v2_coordinate_system_provider_create(nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_instance_register_coordinate_system_provider(fx.instance, nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_coordinate_system_info_set(nullptr, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
		                                             nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_coordinate_system_list_add_name(nullptr, "x", 1, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_coordinate_system_provider_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_coordinate_system_provider_handle provider = nullptr;
		REQUIRE(duckdb_v2_coordinate_system_provider_destroy(&provider) == DUCKDB_V2_ERROR_NONE);
	}
}

} // namespace test_capi_v2
