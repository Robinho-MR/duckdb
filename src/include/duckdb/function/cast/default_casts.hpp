//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/cast/default_casts.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/function/scalar_function.hpp"

namespace duckdb {

class CastFunctionSet;
class Context;
struct GetCastFunctionInput;
class BaseStatistics;
struct FunctionLocalState;
struct BoundCastInfo;

//! Extra data that can be attached to a bind function of a cast, and is available during binding
struct BindCastInfo {
	DUCKDB_API virtual ~BindCastInfo();

	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<const TARGET &>(*this);
	}
};

//! Extra data that can be returned by the bind of a cast, and is available during execution of a cast
struct BoundCastData {
	DUCKDB_API BoundCastData();
	DUCKDB_API virtual ~BoundCastData();

	DUCKDB_API virtual unique_ptr<BoundCastData> Copy() const = 0;

	//! The casts this cast applies to the values of its children (e.g. the elements of a LIST). Like the body of a
	//! lambda, each child cast is a bound cast expression - the regular "__cast" scalar function - over a reference to
	//! the child values (#0). Child casts are executed with CastParameters::CastChild.
	vector<unique_ptr<Expression>> child_casts;

public:
	//! Adds a child cast, and returns its index
	DUCKDB_API idx_t AddChildCast(unique_ptr<Expression> child_cast);
	DUCKDB_API const BoundCastInfo &GetChildCast(idx_t child_idx) const;
	DUCKDB_API BoundCastInfo &GetChildCastMutable(idx_t child_idx);
	//! Copies the child casts of this cast into the given (copied) cast data
	DUCKDB_API unique_ptr<BoundCastData> CopyChildCasts(unique_ptr<BoundCastData> copy) const;

	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<const TARGET &>(*this);
	}
};

//! A cast whose only bind data are its child casts
struct ChildCastsBoundCastData : public BoundCastData {
	DUCKDB_API unique_ptr<BoundCastData> Copy() const override;
};

//! The local state of a bound cast: the local state of the cast itself, and the local states of its child casts
struct CastLocalState : public FunctionLocalState {
	unique_ptr<FunctionLocalState> local_state;
	vector<unique_ptr<CastLocalState>> child_states;

	//! Initializes the local state of the cast and (recursively) of its child casts
	DUCKDB_API static unique_ptr<CastLocalState> Initialize(const BoundCastInfo &cast,
	                                                        optional_ptr<ClientContext> context);
};

struct CastParameters {
	CastParameters() {
	}
	CastParameters(bool strict, string *error_message) : CastParameters(nullptr, strict, error_message, nullptr) {
	}
	CastParameters(optional_ptr<BoundCastData> cast_data, bool strict, string *error_message,
	               optional_ptr<FunctionLocalState> local_state, bool nullify_parent_p = false)
	    : cast_data(cast_data), strict(strict), error_message(error_message), local_state(local_state),
	      nullify_parent(nullify_parent_p) {
	}
	CastParameters(CastParameters &parent, optional_ptr<BoundCastData> cast_data,
	               optional_ptr<FunctionLocalState> local_state)
	    : cast_data(cast_data), strict(parent.strict), error_message(parent.error_message), local_state(local_state),
	      query_location(parent.query_location) {
	}

	//! The bound cast data (if any)
	optional_ptr<BoundCastData> cast_data;
	//! whether or not to enable strict casting
	bool strict = false;
	// out: error message in case cast has failed
	string *error_message = nullptr;
	//! Source expression
	optional_ptr<const Expression> cast_source;
	//! Target expression
	optional_ptr<const Expression> cast_target;
	//! Local state
	optional_ptr<FunctionLocalState> local_state;
	//! The local state of the cast and of its child casts (if any)
	optional_ptr<CastLocalState> cast_state;
	//! Query location (if any)
	QueryLocation query_location;
	//! In the case of a nested type, when facing a cast error, if we nullify the parent
	bool nullify_parent = false;

public:
	//! Sets the local state of the cast (and of its child casts)
	DUCKDB_API void SetCastState(optional_ptr<CastLocalState> state);
	//! Executes the child cast with the given index (see BoundCastData::child_casts)
	DUCKDB_API bool CastChild(idx_t child_idx, Vector &source, Vector &result, idx_t count,
	                          bool nullify_parent = false);
};

struct CastLocalStateParameters {
	CastLocalStateParameters(optional_ptr<ClientContext> context_p, optional_ptr<BoundCastData> cast_data_p)
	    : context(context_p), cast_data(cast_data_p) {
	}
	CastLocalStateParameters(ClientContext &context_p, optional_ptr<BoundCastData> cast_data_p)
	    : context(&context_p), cast_data(cast_data_p) {
	}
	CastLocalStateParameters(CastLocalStateParameters &parent, optional_ptr<BoundCastData> cast_data_p)
	    : context(parent.context), cast_data(cast_data_p) {
	}

	optional_ptr<ClientContext> context;
	//! The bound cast data (if any)
	optional_ptr<BoundCastData> cast_data;
};

typedef bool (*cast_function_t)(Vector &source, Vector &result, idx_t count, CastParameters &parameters);
typedef unique_ptr<FunctionLocalState> (*init_cast_local_state_t)(CastLocalStateParameters &parameters);

//! Propagates the statistics of a cast. The input is that of any scalar function: the cast expression (the "__cast"
//! scalar function, see BoundCastExpression), its bind data and the statistics of the cast source. Unlike other scalar
//! functions the statistics of a cast can be propagated without a client context (e.g. to prune storage).
typedef unique_ptr<BaseStatistics> (*cast_statistics_t)(optional_ptr<ClientContext> context,
                                                        FunctionStatisticsInput &input);

struct BoundCastInfo {
	DUCKDB_API
	BoundCastInfo( // NOLINT: allow explicit cast from cast_function_t
	    cast_function_t function, unique_ptr<BoundCastData> cast_data = nullptr,
	    init_cast_local_state_t init_local_state = nullptr);

	bool Cast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) const {
		auto all_ok = function(source, result, count, parameters);
		FlatVector::SetSize(result, count);
		return all_ok;
	}

public:
	BoundCastInfo Copy() const;
	optional_ptr<BoundCastData> GetCastData() const {
		return cast_data;
	}
	//! The stability of the cast and of the casts it applies to child values
	FunctionStability GetStability() const {
		return stability;
	}
	void SetStability(FunctionStability stability_p) {
		stability = stability_p;
	}
	bool HasInitLocalState() const {
		return init_local_state;
	}
	//! Whether the cast (or any of its child casts) requires a local state
	DUCKDB_API bool RequiresLocalState() const;
	unique_ptr<FunctionLocalState> InitLocalState(CastLocalStateParameters &parameters) const {
		return init_local_state(parameters);
	}
	bool HasFunction() const {
		return function;
	}
	bool IsNopCast() const;
	//! Whether this is the fallback cast used when no cast exists between the types
	//! It throws for any non-NULL value, regardless of the types involved
	bool IsNullCast() const;
	//! Whether the casts have the same implementation (including the implementations of their child casts)
	DUCKDB_API bool Equals(const BoundCastInfo &other) const;
	bool HasStatisticsCallback() const {
		return statistics;
	}
	bool HasSameStatisticsCallback(const BoundCastInfo &other) const {
		return statistics && statistics == other.statistics;
	}
	void SetStatisticsCallback(cast_statistics_t new_statistics) {
		statistics = new_statistics;
	}
	void SetInitLocalState(init_cast_local_state_t new_init_local_state) {
		init_local_state = new_init_local_state;
	}
	cast_statistics_t GetStatisticsCallback() const {
		return statistics;
	}
	//! Replace the execution function and clear the statistics callback
	void SetFunction(cast_function_t new_function) {
		function = new_function;
		statistics = nullptr;
	}
	//! Replace the execution function while preserving the statistics callback (for later propagation passes)
	void ReplaceFunction(cast_function_t new_function) {
		function = new_function;
	}

private:
	cast_function_t function;
	init_cast_local_state_t init_local_state;
	unique_ptr<BoundCastData> cast_data;
	cast_statistics_t statistics = nullptr;
	FunctionStability stability = FunctionStability::CONSISTENT;
};

struct BindCastInput {
	DUCKDB_API BindCastInput(CastFunctionSet &function_set, optional_ptr<BindCastInfo> info,
	                         GetCastFunctionInput &get_input);

	//! The services of the cast - throws for the default casts, which have none
	DUCKDB_API Context &GetContext();

	CastFunctionSet &function_set;
	optional_ptr<BindCastInfo> info;
	optional_ptr<ClientContext> context;
	QueryLocation query_location;
	//! The stability of the bound cast, lowered by a bind that reads settings such as TimeZone and by child casts
	FunctionStability stability = FunctionStability::CONSISTENT;

public:
	DUCKDB_API BoundCastInfo GetCastFunction(const LogicalType &source, const LogicalType &target);
	//! Binds a child cast: the cast expression "CAST(#0 AS target)" over a reference to values of the source type
	DUCKDB_API unique_ptr<Expression> BindChildCast(const LogicalType &source, const LogicalType &target);

private:
	optional_ptr<Context> services;
};

struct DefaultCasts {
	DUCKDB_API static BoundCastInfo GetDefaultCastFunction(BindCastInput &input, const LogicalType &source,
	                                                       const LogicalType &target);
	//! Attaches a WideDecimalCastState to a cast whose source or target is a DECIMAL wider than 38 digits
	DUCKDB_API static BoundCastInfo WideDecimalCast(BoundCastInfo info, const LogicalType &source,
	                                                const LogicalType &target);
	//! The client context of a cast with a WideDecimalCastState, null for a cast without one
	DUCKDB_API static optional_ptr<ClientContext> WideDecimalCastContext(CastParameters &parameters);

	DUCKDB_API static bool NopCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters);
	DUCKDB_API static bool TryVectorNullCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters);
	DUCKDB_API static bool ReinterpretCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters);

private:
	static BoundCastInfo BlobCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo BitCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo DateCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo DecimalCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo EnumCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo IntervalCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo ListCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo ArrayCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo NumericCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo MapCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo PointerCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo StringCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo StructCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo TupleCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo TimeCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo TimeNsCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo TimeTzCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo TimestampCastSwitch(BindCastInput &input, const LogicalType &source,
	                                         const LogicalType &target);
	static BoundCastInfo TimestampTzCastSwitch(BindCastInput &input, const LogicalType &source,
	                                           const LogicalType &target);
	static BoundCastInfo TimestampTzNsCastSwitch(BindCastInput &input, const LogicalType &source,
	                                             const LogicalType &target);
	static BoundCastInfo TimestampNsCastSwitch(BindCastInput &input, const LogicalType &source,
	                                           const LogicalType &target);
	static BoundCastInfo TimestampMsCastSwitch(BindCastInput &input, const LogicalType &source,
	                                           const LogicalType &target);
	static BoundCastInfo TimestampSecCastSwitch(BindCastInput &input, const LogicalType &source,
	                                            const LogicalType &target);
	static BoundCastInfo UnionCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo VariantCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo UUIDCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo GeoCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo BlobToGeoCast(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo TypeCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo BignumCastSwitch(BindCastInput &input, const LogicalType &source, const LogicalType &target);
	static BoundCastInfo ImplicitToUnionCast(BindCastInput &input, const LogicalType &source,
	                                         const LogicalType &target);
	static BoundCastInfo ImplicitToVariantCast(BindCastInput &input, const LogicalType &source,
	                                           const LogicalType &target);
};

} // namespace duckdb
