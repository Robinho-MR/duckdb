#include "catch.hpp"
#include "duckdb_cpp.hpp"
#include "duckdb_v2.h"
#include "test_cpp_api.hpp"

#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stable C++ API tests: the widest DECIMAL a call site may construct, read at bind time.
// ---------------------------------------------------------------------------

namespace {

using namespace duckdb::cxx;

//! The widths the binds of cpp_width_limit read, in bind order
std::vector<uint32_t> cpp_width_limit_seen;

void CppWidthLimitBind(ScalarFunction::BindInput &input) {
	cpp_width_limit_seen.push_back(input.GetDecimalWidthLimit());
}

void CppWidthLimitExec(ScalarFunction::ExecInput &input) {
	ScalarExecutor::Execute<int32_t, int32_t>(input, [](int32_t x) { return x; });
}

} // namespace

TEST_CASE("Stable C++API: the decimal width limit of a call site", "[cpp_api]") {
	auto db = Instance(":memory:");
	auto conn = db.Connect();
	auto &factory = conn.GetFactory();
	auto function = ScalarFunction::Create(factory);
	function.SetName("cpp_width_limit")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("INTEGER")).SetReturnType(factory.ParseType("INTEGER"));
	    })
	    .SetStability(FunctionStability::CONSISTENT)
	    .SetBindCallback(CppWidthLimitBind)
	    .SetExecCallback(CppWidthLimitExec);
	conn.Register(function);

	conn.Execute("SET max_decimal_width = 50").Drain();
	cpp_width_limit_seen.clear();
	conn.Execute("SELECT cpp_width_limit(1)").Drain();
	REQUIRE(!cpp_width_limit_seen.empty());
	for (auto width : cpp_width_limit_seen) {
		REQUIRE(width == 50);
	}

	// never below the widest fixed-size DECIMAL
	conn.Execute("SET max_decimal_width = 20").Drain();
	cpp_width_limit_seen.clear();
	conn.Execute("SELECT cpp_width_limit(1)").Drain();
	REQUIRE(!cpp_width_limit_seen.empty());
	for (auto width : cpp_width_limit_seen) {
		REQUIRE(width == 38);
	}

	// an index key is bound within the width of its storage version, not the setting
	conn.Execute("SET max_decimal_width = 50").Drain();
	conn.Execute("CREATE TABLE cpp_width_t (i INTEGER)").Drain();
	cpp_width_limit_seen.clear();
	conn.Execute("CREATE INDEX cpp_width_idx ON cpp_width_t (cpp_width_limit(i))").Drain();
	bool key_width_seen = false;
	for (auto width : cpp_width_limit_seen) {
		key_width_seen = key_width_seen || width == 38 || width == UINT32_MAX;
	}
	REQUIRE(key_width_seen);
}
