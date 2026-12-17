//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/serializer/json_serializer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/serializer/serializer.hpp"
#include "yyjson.hpp"

namespace duckdb {

struct JsonSerializer : Serializer {
private:
	duckdb_yyjson::yyjson_mut_doc *doc;
	duckdb_yyjson::yyjson_mut_val *current_tag;
	vector<duckdb_yyjson::yyjson_mut_val *> stack;
	vector<bool> stack_can_be_omitted;
	vector<bool> property_can_be_omitted;

	// Skip writing property if null
	bool skip_if_null = false;
	// Skip writing property if empty string, empty list or empty map.
	bool skip_if_empty = false;

	// Get the current json value
	inline duckdb_yyjson::yyjson_mut_val *Current() {
		return stack.back();
	};
	inline bool CurrentPropertyCanBeOmitted() {
		return !property_can_be_omitted.empty() && property_can_be_omitted.back();
	}

	// Either adds a value to the current object with the current tag, or appends it to the current array
	void PushValue(duckdb_yyjson::yyjson_mut_val *val);

public:
	explicit JsonSerializer(duckdb_yyjson::yyjson_mut_doc *doc, bool skip_if_null, bool skip_if_empty,
	                        bool skip_if_default, SerializationOptions options_p = SerializationOptions())
	    : doc(doc), stack({duckdb_yyjson::yyjson_mut_obj(doc)}), stack_can_be_omitted({false}),
	      skip_if_null(skip_if_null), skip_if_empty(skip_if_empty) {
		options = std::move(options_p);
		options.serialize_enum_as_string = true;
		options.serialize_default_values = !skip_if_default;
	}

	template <class T>
	static duckdb_yyjson::yyjson_mut_val *Serialize(T &value, duckdb_yyjson::yyjson_mut_doc *doc, bool skip_if_null,
	                                                bool skip_if_empty, bool skip_if_default,
	                                                SerializationOptions options_p = SerializationOptions()) {
		JsonSerializer serializer(doc, skip_if_null, skip_if_empty, skip_if_default, options_p);
		value.Serialize(serializer);
		return serializer.GetRootObject();
	}

	//! Serializes the value to a JSON string, skipping null, empty and default properties
	template <class T>
	static string SerializeToString(T &value) {
		auto doc = duckdb_yyjson::yyjson_mut_doc_new(nullptr);
		JsonSerializer serializer(doc, true, true, true);
		value.Serialize(serializer);
		return WriteToString(doc, serializer.GetRootObject());
	}

	//! Writes the value as JSON and frees the document
	static string WriteToString(duckdb_yyjson::yyjson_mut_doc *doc, duckdb_yyjson::yyjson_mut_val *value);

	duckdb_yyjson::yyjson_mut_val *GetRootObject() {
		D_ASSERT(stack.size() == 1); // or we forgot to pop somewhere
		return stack.front();
	};

	//===--------------------------------------------------------------------===//
	// Nested Types Hooks
	//===--------------------------------------------------------------------===//
	void OnPropertyBegin(const field_id_t field_id, const char *tag) final;
	void OnPropertyEnd() final;
	void OnOptionalPropertyBegin(const field_id_t field_id, const char *tag, bool present) final;
	void OnOptionalPropertyEnd(bool present) final;

	void OnListBegin(idx_t count) final;
	void OnListEnd() final;
	void OnObjectBegin() final;
	void OnObjectEnd() final;
	void OnNullableBegin(bool present) final;
	void OnNullableEnd() final;

	//===--------------------------------------------------------------------===//
	// Primitive Types
	//===--------------------------------------------------------------------===//
	void WriteNull() final;
	void WriteValue(uint8_t value) final;
	void WriteValue(int8_t value) final;
	void WriteValue(uint16_t value) final;
	void WriteValue(int16_t value) final;
	void WriteValue(uint32_t value) final;
	void WriteValue(int32_t value) final;
	void WriteValue(uint64_t value) final;
	void WriteValue(int64_t value) final;
	void WriteValue(hugeint_t value) final;
	void WriteValue(uhugeint_t value) final;
	void WriteValue(float value) final;
	void WriteValue(double value) final;
	void WriteValue(const string_t value) final;
	void WriteValue(const string &value) final;
	void WriteIdentifier(const Identifier &value) final;
	void WriteValue(const char *value) final;
	void WriteValue(bool value) final;
	void WriteDataPtr(const_data_ptr_t ptr, idx_t count) final;
};

} // namespace duckdb
