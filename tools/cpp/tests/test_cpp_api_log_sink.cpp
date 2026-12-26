#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: LogSink. A log sink of our own, selected with
// SET logging_sink, receiving the entries DuckDB logs.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

constexpr const char *CPP_LOG_TYPE = "CppLogSinkTest";

struct CollectedEntry {
	std::string message;
	LogLevel level;
	LogScope scope;
	bool has_connection_id;
	int64_t micros;
};

// What the sink saw, carried in its user data.
struct Collected {
	std::vector<CollectedEntry> entries;
	size_t flushes = 0;
	bool throw_on_write = false;
};

// The collection of the registered sink, latched so the test can read it after the user data moved into it.
Collected *registered_collected = nullptr;

void Collect(LogSink::Entry &entry) {
	auto &collected = entry.GetUserData<Collected>();
	registered_collected = &collected;
	if (collected.throw_on_write) {
		throw InvalidInputException("the sink is broken");
	}
	if (entry.GetLogType() != CPP_LOG_TYPE) {
		return;
	}
	collected.entries.push_back({std::string(entry.GetLogMessage()), entry.GetLevel(), entry.GetScope(),
	                             entry.GetConnectionId().has_value(), entry.GetTimestamp().micros});
}

void CountFlush(LogSink::FlushInput &input) {
	input.GetUserData<Collected>().flushes++;
}

} // namespace

TEST_CASE("Stable C++API: log sink receives entries", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	auto sink = LogSink::Create(db.GetFactory());
	sink.SetName("cpp_store").SetWriteCallback(Collect).SetFlushCallback(CountFlush).SetUserData<Collected>();
	db.Register(sink);

	registered_collected = nullptr;
	conn.Execute("CALL enable_logging()").Drain();
	conn.Execute("SET logging_sink = 'CPP_STORE'").Drain();
	conn.Execute("SELECT write_log('hello', level := 'warning', log_type := 'CppLogSinkTest')").Drain();
	db.Log(LogLevel::LOG_ERROR, "from the instance", CPP_LOG_TYPE);

	REQUIRE(registered_collected != nullptr);
	auto &entries = registered_collected->entries;
	REQUIRE(entries.size() == 2);
	REQUIRE(entries[0].message == "hello");
	REQUIRE(entries[0].level == LogLevel::LOG_WARNING);
	REQUIRE(entries[0].scope == LogScope::CONNECTION);
	REQUIRE(entries[0].has_connection_id);
	REQUIRE(entries[0].micros > 0);
	REQUIRE(entries[1].message == "from the instance");
	REQUIRE(entries[1].scope == LogScope::DATABASE);
	REQUIRE_FALSE(entries[1].has_connection_id);
	// The end of every query flushes the log.
	REQUIRE(registered_collected->flushes > 0);

	conn.Execute("SET logging_sink = 'memory'").Drain();
}

TEST_CASE("Stable C++API: log sink errors", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	// A throwing write callback drops the entry, and the query that logged still succeeds.
	{
		auto sink = LogSink::Create(db.GetFactory());
		Collected broken;
		broken.throw_on_write = true;
		sink.SetName("cpp_broken").SetWriteCallback(Collect).SetUserData<Collected>(broken);
		db.Register(sink);
		registered_collected = nullptr;
		conn.Execute("CALL enable_logging()").Drain();
		conn.Execute("SET logging_sink = 'cpp_broken'").Drain();
		conn.Execute("SELECT write_log('lost', log_type := 'CppLogSinkTest')").Drain();
		REQUIRE(registered_collected != nullptr);
		REQUIRE(registered_collected->entries.empty());
		conn.Execute("SET logging_sink = 'memory'").Drain();
	}
	// No write callback.
	{
		auto sink = LogSink::Create(db.GetFactory());
		sink.SetName("cpp_no_callback");
		REQUIRE_THROWS_MATCHES(db.Register(sink), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
	// A built-in name.
	{
		auto sink = LogSink::Create(db.GetFactory());
		sink.SetName("stdout").SetWriteCallback(Collect);
		REQUIRE_THROWS_MATCHES(db.Register(sink), Exception, HasErrorCode(DUCKDB_V2_ERROR_INPUT_INVALID));
	}
}

TEST_CASE("Stable C++API: a registered log type can be enabled", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();

	REQUIRE_THROWS(conn.Execute("CALL enable_logging('CppRegisteredLogType')").Drain());

	auto log_type = LogType::Create(db.GetFactory());
	log_type.SetName("CppRegisteredLogType").SetLevel(LogLevel::LOG_WARNING);
	db.Register(log_type);
	conn.Execute("CALL enable_logging('CppRegisteredLogType')").Drain();
	conn.Log(LogLevel::LOG_WARNING, "typed entry", "CppRegisteredLogType");
	auto result = conn.Execute("SELECT count(*) FROM duckdb_logs WHERE type = 'CppRegisteredLogType'");
	auto chunk = result.FetchChunk();
	auto view = chunk.GetVector(0).GetView();
	REQUIRE(view.Data<int64_t>()[view.SelAt(0)] == 1);

	// The name is taken, and a log type needs one
	auto duplicate = LogType::Create(db.GetFactory());
	duplicate.SetName("CppRegisteredLogType");
	REQUIRE_THROWS(db.Register(duplicate));
	auto unnamed = LogType::Create(db.GetFactory());
	REQUIRE_THROWS(db.Register(unnamed));
}

TEST_CASE("Stable C++API: a log type with a message type parses its entries", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = db.GetFactory();

	auto log_type = LogType::Create(factory);
	log_type.SetName("CppStructuredLogType").SetMessageType(factory.ParseType("STRUCT(name VARCHAR, n BIGINT)"));
	auto plain = LogType::Create(factory);
	REQUIRE_THROWS_WITH(plain.SetMessageType(factory.ParseType("VARCHAR")), Catch::Contains("must be a STRUCT"));
	REQUIRE_THROWS_WITH(plain.SetMessageType(factory.ParseType("BIGINT[]")), Catch::Contains("must be a STRUCT"));
	db.Register(log_type);
	conn.Execute("CALL enable_logging('CppStructuredLogType')").Drain();

	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("name", Value::Create(factory, varchar_t("it's")));
	fields.emplace_back("n", Value::Create(factory, static_cast<int64_t>(7)));
	auto entry = Value::CreateStruct(factory, fields);
	conn.Log(LogLevel::LOG_INFO, entry.ToText(), "CppStructuredLogType");
	auto result =
	    conn.Execute("SELECT count(*) FROM duckdb_logs_parsed('CppStructuredLogType') WHERE name = 'it''s' AND n = 7");
	auto chunk = result.FetchChunk();
	auto view = chunk.GetVector(0).GetView();
	REQUIRE(view.Data<int64_t>()[view.SelAt(0)] == 1);
}

namespace {

struct CppShouldLogSeen {
	bool at_level = false;
	bool below_level = true;
};

// The answers of the registered option, latched so the test can read them after the user data moved into the option.
CppShouldLogSeen *cpp_should_log_seen = nullptr;

void RecordCppShouldLog(CustomOption::UpdateInput &input) {
	auto &seen = input.GetUserData<CppShouldLogSeen>();
	cpp_should_log_seen = &seen;
	seen.at_level = input.GetContext().ShouldLog(LogLevel::LOG_INFO, "CppGatedLogType");
	seen.below_level = input.GetContext().ShouldLog(LogLevel::LOG_DEBUG, "CppGatedLogType");
}

} // namespace

TEST_CASE("Stable C++API: a context reports whether an entry would be recorded", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = db.GetFactory();
	auto log_type = LogType::Create(factory);
	log_type.SetName("CppGatedLogType");
	db.Register(log_type);

	// The answers are read in the update callback of an option, which runs with a context
	auto option = CustomOption::Create(factory);
	option.SetName("cpp_gated_option").SetType(factory.ParseType("BIGINT")).SetUserData<CppShouldLogSeen>();
	option.SetUpdateCallback(RecordCppShouldLog);
	conn.Register(option);

	conn.Execute("SET cpp_gated_option = 1").Drain();
	REQUIRE(cpp_should_log_seen);
	REQUIRE(!cpp_should_log_seen->at_level);

	conn.Execute("CALL enable_logging('CppGatedLogType')").Drain();
	conn.Execute("SET cpp_gated_option = 2").Drain();
	REQUIRE(cpp_should_log_seen->at_level);
	REQUIRE(!cpp_should_log_seen->below_level);
	cpp_should_log_seen = nullptr;
}

namespace {

void QueryIdBind(ScalarFunction::BindInput &input) {
	auto query_id = input.GetContext().GetQueryId();
	if (!query_id) {
		throw InvalidInputException("no query id");
	}
	input.GetContext().Log(LogLevel::LOG_INFO, "query " + std::to_string(*query_id));
}

void QueryIdExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	auto *out = result.GetDataMutable<int32_t>();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		out[i] = 1;
	}
}

} // namespace

TEST_CASE("Stable C++API: a context reports the id of its query as its log entries carry it", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto integer = conn.GetFactory().ParseType("INTEGER");
	auto function = ScalarFunction::Create(conn.GetFactory());
	function.SetName("cpp_query_id").SetBindCallback(QueryIdBind).SetExecCallback(QueryIdExec);
	function.GetSignature().SetReturnType(integer);
	conn.Register(function);

	conn.Execute("CALL enable_logging()").Drain();
	conn.Execute("SELECT cpp_query_id()").Drain();
	auto result = conn.Execute("SELECT count(*) FROM duckdb_logs WHERE message = 'query ' || query_id::VARCHAR");
	auto chunk = result.FetchChunk();
	auto view = chunk.GetVector(0).GetView();
	REQUIRE(view.Data<int64_t>()[view.SelAt(0)] >= 1);
}
