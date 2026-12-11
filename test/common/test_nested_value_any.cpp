#include "catch.hpp"
#include "duckdb/common/types/value.hpp"

using namespace duckdb;

TEST_CASE("Nested values with ANY children keep the type of their children", "[value]") {
	auto map_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::ANY);
	duckdb::vector<Value> keys {Value("a"), Value("b"), Value("c")};
	duckdb::vector<Value> values {Value::INTEGER(42), Value("text"), Value::LIST(LogicalType::BIGINT, {Value::BIGINT(1)})};
	auto map = Value::MAP(LogicalType::VARCHAR, LogicalType::ANY, keys, values);
	REQUIRE(map.type() == map_type);

	auto entries = MapValue::GetChildren(map);
	REQUIRE(entries.size() == 3);
	for (idx_t i = 0; i < entries.size(); i++) {
		auto children = StructValue::GetChildren(entries[i]);
		REQUIRE(children[0] == keys[i]);
		REQUIRE(children[1].type() == values[i].type());
		REQUIRE(children[1] == values[i]);
	}

	auto list = Value::LIST(LogicalType::ANY, {Value::INTEGER(1), Value("two"), Value()});
	auto list_children = ListValue::GetChildren(list);
	REQUIRE(list_children.size() == 3);
	REQUIRE(list_children[0] == Value::INTEGER(1));
	REQUIRE(list_children[1] == Value("two"));
	REQUIRE(list_children[2].IsNull());
}
