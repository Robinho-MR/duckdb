//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/types/variant/variant_shredding_analysis.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/array.hpp"
#include "duckdb/common/string_map_set.hpp"
#include "duckdb/common/types/string_heap.hpp"
#include "duckdb/common/types/variant.hpp"
#include "duckdb/common/unique_ptr.hpp"

namespace duckdb {

class Vector;

using variant_type_map = array<idx_t, static_cast<uint8_t>(VariantLogicalType::ENUM_SIZE)>;

struct ObjectAnalyzeData;
struct ArrayAnalyzeData;

//! What the values at one position of a set of VARIANTs are: how many of each type, and what the objects and arrays
//! hold. Built by VariantShreddingAnalysis to pick the type the values are shredded into. Its size depends on the shape
//! of the values, not on their number: one entry per distinct object key at each position, at most 32 levels deep. It
//! only grows with the number of values when their keys are unique to them
struct VariantAnalyzeData {
public:
	DUCKDB_API VariantAnalyzeData();
	DUCKDB_API ~VariantAnalyzeData();

public:
	//! Map for every value what type it is
	variant_type_map type_map = {};
	uint32_t decimal_width = 0;
	uint32_t decimal_scale = 0;
	bool decimal_consistent = false;
	idx_t total_count = 0;

	unique_ptr<ObjectAnalyzeData> object_data;
	unique_ptr<ArrayAnalyzeData> array_data;
};

struct ObjectAnalyzeData {
public:
	VariantAnalyzeData &GetOrCreateField(const string_t &name) {
		auto entry = fields.find(name);
		if (entry != fields.end()) {
			return entry->second;
		}
		return fields[field_names.AddBlob(name)];
	}

public:
	case_insensitive_string_map_t<VariantAnalyzeData> fields;
	//! Owns the keys of 'fields'
	StringHeap field_names;
};

struct ArrayAnalyzeData {
public:
	VariantAnalyzeData child;
};

//! Picks the type a set of VARIANT values is shredded into: the most common type at every position, objects and
//! arrays recursively. Used to shred VARIANTs automatically when they are written to Parquet
class VariantShreddingAnalysis {
public:
	//! Adds 'count' rows of a VARIANT vector to the analysis
	DUCKDB_API static void Analyze(VariantAnalyzeData &state, Vector &input, idx_t count);
	//! Adds row 'i' of a VARIANT vector to the analysis 'states[i]', for 'count' rows
	DUCKDB_API static void AnalyzeRows(Vector &input, idx_t count, VariantAnalyzeData *const states[]);
	//! Adds the analysis 'source' to 'target'
	DUCKDB_API static void Combine(VariantAnalyzeData &target, const VariantAnalyzeData &source);
	//! The type to shred the values into; false when they are not worth shredding
	DUCKDB_API static bool TryGetShreddedType(const VariantAnalyzeData &state, LogicalType &result);
};

} // namespace duckdb
