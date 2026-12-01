//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/cast/bound_cast_data.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {

//! LIST -> LIST/ARRAY casts - the child cast (0) casts the list elements
struct ListBoundCastData {
	static unique_ptr<BoundCastData> BindListToListCast(BindCastInput &input, const LogicalType &source,
	                                                    const LogicalType &target);
};

//! ARRAY -> ARRAY/LIST casts - the child cast (0) casts the array elements
struct ArrayBoundCastData {
	static unique_ptr<BoundCastData> BindArrayToArrayCast(BindCastInput &input, const LogicalType &source,
	                                                      const LogicalType &target);
};

struct ListCast {
	static bool ListToListCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters);
};

//! How the fields of a STRUCT -> STRUCT cast are paired - positionally for unnamed structs, by name otherwise
struct StructCastFieldMapping {
	enum class MatchKind : uint8_t { VALID, SIZE_MISMATCH, DUPLICATE_TARGET_NAME, NO_MATCHING_FIELD };

	MatchKind kind = MatchKind::VALID;
	//! The duplicate target field name, set for DUPLICATE_TARGET_NAME
	Identifier duplicate_name;
	//! Matched (source, target) field pairs, in source field order
	vector<idx_t> source_indexes;
	vector<idx_t> target_indexes;
	//! Target fields without a matching source field - the cast sets these to NULL
	vector<idx_t> target_null_indexes;
};

//! STRUCT -> STRUCT casts - child cast i casts source field source_indexes[i] to target field target_indexes[i]
struct StructBoundCastData : public BoundCastData {
	StructBoundCastData(LogicalType target_p, vector<idx_t> source_indexes_p, vector<idx_t> target_indexes_p,
	                    vector<idx_t> target_null_indexes_p)
	    : target(std::move(target_p)), source_indexes(std::move(source_indexes_p)),
	      target_indexes(std::move(target_indexes_p)), target_null_indexes(std::move(target_null_indexes_p)) {
		D_ASSERT(source_indexes.size() == target_indexes.size());
	}
	explicit StructBoundCastData(LogicalType target_p, idx_t child_count) : target(std::move(target_p)) {
		for (idx_t i = 0; i < child_count; i++) {
			source_indexes.push_back(i);
			target_indexes.push_back(i);
		}
	}

	LogicalType target;
	vector<idx_t> source_indexes;
	vector<idx_t> target_indexes;
	vector<idx_t> target_null_indexes;

	//! Computes the field pairing of a STRUCT -> STRUCT cast without binding the child casts
	static StructCastFieldMapping GetFieldMapping(const LogicalType &source, const LogicalType &target);
	static unique_ptr<BoundCastData> BindStructToStructCast(BindCastInput &input, const LogicalType &source,
	                                                        const LogicalType &target);
	//! The shared (positional/by-name) value cast - used by both the STRUCT and TUPLE cast switches
	static bool StructToStructCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters);

public:
	unique_ptr<BoundCastData> Copy() const override {
		return CopyChildCasts(
		    make_uniq<StructBoundCastData>(target, source_indexes, target_indexes, target_null_indexes));
	}
};

//! MAP -> MAP casts - the child casts cast the keys (0) and the values (1)
struct MapBoundCastData {
	static unique_ptr<BoundCastData> BindMapToMapCast(BindCastInput &input, const LogicalType &source,
	                                                  const LogicalType &target);
};

//! STRUCT -> MAP casts - the child casts cast the keys (0) and the values of field i (i + 1)
struct StructToMapBoundCastData {
	static unique_ptr<BoundCastData> BindStructToMapCast(BindCastInput &input, const LogicalType &source,
	                                                     const LogicalType &target);
};

struct StructToUnionCast {
public:
	static bool AllowImplicitCastFromStruct(const LogicalType &source, const LogicalType &target);
	static bool Cast(Vector &source, Vector &result, idx_t count, CastParameters &parameters);
	static unique_ptr<BoundCastData> BindData(BindCastInput &input, const LogicalType &source,
	                                          const LogicalType &target);
	static BoundCastInfo Bind(BindCastInput &input, const LogicalType &source, const LogicalType &target);
};

} // namespace duckdb
