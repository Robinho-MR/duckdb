#include "writer/parquet_field_id.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

static string LowerName(const string &name) {
	string result = name;
	for (auto &c : result) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return result;
}

ChildFieldIDs::ChildFieldIDs() = default;
ChildFieldIDs::ChildFieldIDs(const ChildFieldIDs &other) = default;
ChildFieldIDs &ChildFieldIDs::operator=(const ChildFieldIDs &other) = default;

optional_ptr<const FieldID> ChildFieldIDs::Find(const string &name) const {
	auto entry = ids.find(LowerName(name));
	if (entry == ids.end()) {
		return nullptr;
	}
	return &entry->second;
}

FieldID::FieldID() : set(false), field_id(0) {
}

FieldID::FieldID(int32_t field_id_p) : set(true), field_id(field_id_p) {
}

static bool IsNestedForFieldIDs(LogicalTypeId id) {
	return id == LogicalTypeId::LIST || id == LogicalTypeId::MAP || id == LogicalTypeId::STRUCT ||
	       id == LogicalTypeId::TUPLE;
}

static vector<pair<string, LogicalType>> GetChildNameToType(Factory &factory, const LogicalType &type) {
	auto children = GetNamedChildTypes(factory, type);
	for (auto &child : children) {
		if (child.first == FieldID::DUCKDB_FIELD_ID) {
			throw BinderException("Cannot have column named \"%s\" with FIELD_IDS", FieldID::DUCKDB_FIELD_ID);
		}
	}
	return children;
}

void FieldID::GenerateFieldIDs(Factory &factory, ChildFieldIDs &field_ids, idx_t &field_id,
                               const vector<string> &names, const vector<LogicalType> &sql_types) {
	D_ASSERT(names.size() == sql_types.size());
	for (idx_t col_idx = 0; col_idx < names.size(); col_idx++) {
		auto inserted =
		    field_ids.ids.emplace(LowerName(names[col_idx]), FieldID(UnsafeNumericCast<int32_t>(field_id++)));
		const auto &col_type = sql_types[col_idx];
		if (!IsNestedForFieldIDs(col_type.id())) {
			continue;
		}
		vector<string> child_names;
		vector<LogicalType> child_types;
		for (auto &child : GetNamedChildTypes(factory, col_type)) {
			child_names.push_back(child.first);
			child_types.push_back(child.second);
		}
		GenerateFieldIDs(factory, inserted.first->second.child_field_ids, field_id, child_names, child_types);
	}
}

void FieldID::GetFieldIDs(Context &context, const Value &field_ids_value, ChildFieldIDs &field_ids,
                          unordered_set<uint32_t> &unique_field_ids,
                          const vector<pair<string, LogicalType>> &name_to_type) {
	auto &factory = context.GetFactory();
	auto struct_type = field_ids_value.GetLogicalType();
	if (struct_type.GetTypeId() != LogicalTypeId::STRUCT) {
		throw BinderException(
		    "Expected FIELD_IDS to be a STRUCT, e.g., {col1: 42, col2: {%s: 43, nested_col: 44}, col3: 44}",
		    FieldID::DUCKDB_FIELD_ID);
	}
	for (idx_t i = 0; i < field_ids_value.GetChildCount(); i++) {
		const auto col_name = LowerName(struct_type.GetStructChildName(i));
		if (col_name == FieldID::DUCKDB_FIELD_ID) {
			continue;
		}
		optional_ptr<const LogicalType> col_type;
		for (auto &entry : name_to_type) {
			if (LowerName(entry.first) == col_name) {
				col_type = &entry.second;
				break;
			}
		}
		if (!col_type) {
			string names;
			for (const auto &entry : name_to_type) {
				if (!names.empty()) {
					names += ", ";
				}
				names += LowerName(entry.first);
			}
			throw BinderException(
			    "Column name \"%s\" specified in FIELD_IDS not found. Consider using WRITE_PARTITION_COLUMNS if this "
			    "column is a partition column. Available column names: [%s]",
			    col_name, names);
		}

		auto child_value = field_ids_value.GetChild(i);
		auto child_type = child_value.GetLogicalType();
		std::optional<cxx::Value> field_id_value;
		bool has_child_field_ids = false;
		if (child_type.GetTypeId() == LogicalTypeId::STRUCT) {
			for (idx_t nested_i = 0; nested_i < child_value.GetChildCount(); nested_i++) {
				if (child_type.GetStructChildName(nested_i) == FieldID::DUCKDB_FIELD_ID) {
					field_id_value = child_value.GetChild(nested_i);
				} else {
					has_child_field_ids = true;
				}
			}
		} else {
			field_id_value = field_ids_value.GetChild(i);
		}

		FieldID field_id;
		if (field_id_value) {
			auto integer_type = factory.CreateType(LogicalTypeId::INTEGER);
			auto field_id_integer = field_id_value->Cast(factory, integer_type);
			if (field_id_integer.IsNull() || field_id_integer.Get<int32_t>() < 0) {
				throw BinderException("Invalid field_id %s found in FIELD_IDS: field ids must be non-negative integers",
				                      field_id_value->ToText());
			}
			const auto field_id_int = static_cast<uint32_t>(field_id_integer.Get<int32_t>());
			if (!unique_field_ids.insert(field_id_int).second) {
				throw BinderException("Duplicate field_id %s found in FIELD_IDS", field_id_integer.ToText());
			}
			field_id = FieldID(static_cast<int32_t>(field_id_int));
		}
		auto inserted = field_ids.ids.emplace(col_name, std::move(field_id));

		if (has_child_field_ids) {
			if (!IsNestedForFieldIDs(col_type->id())) {
				throw BinderException("Column \"%s\" with type \"%s\" cannot have a nested FIELD_IDS specification",
				                      col_name, col_type->ToString());
			}
			GetFieldIDs(context, child_value, inserted.first->second.child_field_ids, unique_field_ids,
			            GetChildNameToType(factory, *col_type));
		}
	}
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
