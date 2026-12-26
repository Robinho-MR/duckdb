#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: BoundExpression and BoundExpressionExecutor, through scalar functions that keep the collation
// key of their argument in their bind data and run it from their init data.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

struct KeyData {
	BoundExpression key;
	bool operator==(const KeyData &other) const {
		return key == other.key;
	}
};

void KeyResolveTypes(ScalarFunction::ResolveTypesInput &input) {
	input.SetReturnType(input.CreateCollationKey(input.GetArgType(0)).GetReturnType());
}

void KeyBind(ScalarFunction::BindInput &input) {
	input.SetBindData<KeyData>(KeyData {input.CreateCollationKey(input.GetArgType(0))});
}

void KeyInit(ScalarFunction::InitInput &input) {
	input.SetInitData<BoundExpressionExecutor>(input.GetBindData<KeyData>().key, input.GetContext());
}

// The key of every row: cpp_key(x ANY) -> ANY
void KeyExec(ScalarFunction::ExecInput &input) {
	auto result = input.GetResult();
	input.GetInitData<BoundExpressionExecutor>().Execute(input.GetArg(0), 0, input.GetRowCount(), result);
}

// The keys of a list's elements joined by ',', run in windows of up to `w` elements: cpp_list_keys(l VARCHAR[], w
// BIGINT)
void ListKeysBind(ScalarFunction::BindInput &input) {
	input.SetBindData<KeyData>(KeyData {input.CreateCollationKey(input.GetArgType(0).GetListChildType())});
}

void ListKeysExec(ScalarFunction::ExecInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto &executor = input.GetInitData<BoundExpressionExecutor>();
	auto key_type = input.GetBindData<KeyData>().key.GetReturnType();
	auto lists = input.GetArg(0);
	auto children = lists.GetChild(0);
	const auto list_view = lists.GetView();
	const auto window_view = input.GetArg(1).GetView();
	auto result = input.GetResult();
	result.SetSize(input.GetRowCount());
	std::vector<LogicalType> scratch_types;
	scratch_types.push_back(std::move(key_type));
	DataChunk scratch(factory, scratch_types);
	auto keys = scratch.GetVector(0);
	for (idx_t row = 0; row < input.GetRowCount(); row++) {
		if (!list_view.IsValid(row)) {
			result.SetNull(row);
			continue;
		}
		const auto &entry = list_view.Data<list_entry_t>()[list_view.SelAt(row)];
		// a window of 0 or less is the whole list at once, larger ones are capped at the vector size
		const auto requested = window_view.Data<int64_t>()[window_view.SelAt(row)];
		const auto window = requested <= 0 ? std::max<idx_t>(entry.length, 1)
		                                   : std::min<idx_t>(static_cast<idx_t>(requested), scratch.GetCapacity());
		std::string text;
		for (idx_t start = 0; start < entry.length; start += window) {
			const auto count = std::min<idx_t>(window, entry.length - start);
			executor.Execute(children, entry.offset + start, count, keys);
			for (idx_t i = 0; i < count; i++) {
				if (start + i > 0) {
					text += ',';
				}
				text += keys.GetValue(i).Get<varchar_t>().view();
			}
		}
		result.SetValue(row, Value::Create(factory, varchar_t(text)));
	}
}

void Register(Connection &conn) {
	auto &factory = conn.GetFactory();
	const auto any = factory.CreateType(LogicalTypeId::ANY);
	auto key = ScalarFunction::Create(factory);
	key.SetName("cpp_key").SetResolveTypesCallback(KeyResolveTypes).SetBindCallback(KeyBind);
	key.SetInitCallback(KeyInit).SetExecCallback(KeyExec);
	key.GetSignature().AddParameter("x", any).SetReturnType(any);
	conn.Register(key);

	auto list_keys = ScalarFunction::Create(factory);
	list_keys.SetName("cpp_list_keys").SetBindCallback(ListKeysBind).SetInitCallback(KeyInit);
	list_keys.SetExecCallback(ListKeysExec);
	list_keys.GetSignature()
	    .AddParameter("l", factory.ParseType("VARCHAR[]"))
	    .AddParameter("w", factory.ParseType("BIGINT"))
	    .SetReturnType(factory.ParseType("VARCHAR"));
	conn.Register(list_keys);
}

std::string FirstText(Connection &conn, const std::string &sql) {
	auto result = conn.Execute(sql);
	auto chunk = result.FetchChunk();
	REQUIRE(chunk);
	auto value = chunk.GetVector(0).GetValue(0);
	REQUIRE_FALSE(value.IsNull());
	return std::string(value.Get<varchar_t>().view());
}

} // namespace

TEST_CASE("Stable C++API: the collation key of a function argument", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	Register(conn);

	REQUIRE(FirstText(conn, "SELECT cpp_key('AbC')") == "AbC");
	REQUIRE(FirstText(conn, "SELECT typeof(cpp_key(42))") == "INTEGER");
	conn.Execute("SET default_collation = 'nocase'").Drain();
	REQUIRE(FirstText(conn, "SELECT cpp_key('AbC')") == "abc");
	REQUIRE(FirstText(conn, "SELECT cpp_key({'a': 'XyZ'})::VARCHAR") == "{'a': xyz}");
	REQUIRE(FirstText(conn, "SELECT cpp_key(['AbC', 'D'])::VARCHAR") == "[abc, d]");
	REQUIRE(FirstText(conn, "SELECT (cpp_key(INTERVAL '40 days')::VARCHAR = "
	                        "normalized_interval(INTERVAL '40 days')::VARCHAR)::VARCHAR") == "true");
}

TEST_CASE("Stable C++API: a bound expression runs in windows of a list's elements", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	Register(conn);
	conn.Execute("SET default_collation = 'nocase'").Drain();
	conn.Execute("CREATE TABLE lists AS SELECT list('Row' || i ORDER BY i) AS l FROM range(5000) t(i) "
	             "UNION ALL SELECT ['B', 'a'] UNION ALL SELECT []")
	    .Drain();

	// windows of 1000, 2048 and 7 elements cross the boundaries of the child vector's standard-size parts
	for (auto window : {1000, 2048, 7}) {
		auto sql = "SELECT count(*)::VARCHAR FROM lists WHERE cpp_list_keys(l, " + std::to_string(window) +
		           ")::BLOB <> array_to_string(list_transform(l, lambda x: lower(x)), ',')::BLOB";
		INFO(sql);
		REQUIRE(FirstText(conn, sql) == "0");
	}
	REQUIRE(FirstText(conn, "SELECT cpp_list_keys(['XA', 'yB'], 1)") == "xa,yb");

	// a window larger than a vector fails the query
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_list_keys(l, 0) FROM lists").Drain(),
	                    Catch::Contains("exceeds the vector size"));
}

TEST_CASE("Stable C++API: bound expressions copy and compare", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();

	static std::optional<BoundExpression> varchar_key;
	static std::optional<BoundExpression> integer_key;
	auto probe = ScalarFunction::Create(factory);
	probe.SetName("cpp_key_probe").SetExecCallback([](ScalarFunction::ExecInput &input) {
		auto result = input.GetResult();
		result.Reference(input.GetArg(0));
	});
	probe.SetBindCallback([](ScalarFunction::BindInput &input) {
		varchar_key.emplace(input.CreateCollationKey(input.GetArgType(0)));
		integer_key.emplace(input.CreateCollationKey(input.GetContext().GetFactory().ParseType("INTEGER")));
	});
	probe.GetSignature().AddParameter("x", factory.ParseType("VARCHAR")).SetReturnType(factory.ParseType("VARCHAR"));
	conn.Register(probe);

	conn.Execute("SELECT cpp_key_probe('a')").Drain();
	REQUIRE(varchar_key);
	REQUIRE(integer_key);
	BoundExpression copy(*varchar_key);
	REQUIRE(copy == *varchar_key);
	REQUIRE(copy != *integer_key);
	copy = *integer_key;
	REQUIRE(copy == *integer_key);
	REQUIRE(varchar_key->GetReturnType() == factory.ParseType("VARCHAR"));
	REQUIRE(integer_key->GetReturnType() == factory.ParseType("INTEGER"));

	// a key created under another collation is another expression
	auto binary_key = *varchar_key;
	conn.Execute("SET default_collation = 'nocase'").Drain();
	conn.Execute("SELECT cpp_key_probe('a')").Drain();
	REQUIRE(*varchar_key != binary_key);

	// ANY has no collation key
	auto any_key = ScalarFunction::Create(factory);
	any_key.SetName("cpp_any_key").SetExecCallback([](ScalarFunction::ExecInput &input) {
		auto result = input.GetResult();
		result.Reference(input.GetArg(0));
	});
	any_key.SetBindCallback([](ScalarFunction::BindInput &input) {
		input.CreateCollationKey(input.GetContext().GetFactory().CreateType(LogicalTypeId::ANY));
	});
	any_key.GetSignature().AddParameter("x", factory.ParseType("VARCHAR")).SetReturnType(factory.ParseType("VARCHAR"));
	conn.Register(any_key);
	REQUIRE_THROWS_WITH(conn.Execute("SELECT cpp_any_key('a')").Drain(), Catch::Contains("needs a concrete type"));

	varchar_key.reset();
	integer_key.reset();
}
