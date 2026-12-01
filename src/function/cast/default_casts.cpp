#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/map_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/cast/default_casts.hpp"

#include "duckdb/common/likely.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/cast_helpers.hpp"

#include "duckdb/common/types/null_value.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/cast/vector_cast_helpers.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

BindCastInfo::~BindCastInfo() {
}

BoundCastData::BoundCastData() {
}

BoundCastData::~BoundCastData() {
}

idx_t BoundCastData::AddChildCast(unique_ptr<Expression> child_cast) {
	D_ASSERT(child_cast && BoundCastExpression::IsCast(*child_cast));
	child_casts.push_back(std::move(child_cast));
	return child_casts.size() - 1;
}

const BoundCastInfo &BoundCastData::GetChildCast(idx_t child_idx) const {
	D_ASSERT(child_idx < child_casts.size());
	return BoundCastExpression::GetBoundCast(child_casts[child_idx]->Cast<BoundFunctionExpression>());
}

BoundCastInfo &BoundCastData::GetChildCastMutable(idx_t child_idx) {
	D_ASSERT(child_idx < child_casts.size());
	return BoundCastExpression::GetBoundCastMutable(child_casts[child_idx]->Cast<BoundFunctionExpression>());
}

unique_ptr<BoundCastData> BoundCastData::CopyChildCasts(unique_ptr<BoundCastData> copy) const {
	D_ASSERT(copy->child_casts.empty());
	for (auto &child_cast : child_casts) {
		copy->child_casts.push_back(child_cast->Copy());
	}
	return copy;
}

unique_ptr<BoundCastData> ChildCastsBoundCastData::Copy() const {
	return CopyChildCasts(make_uniq<ChildCastsBoundCastData>());
}

unique_ptr<CastLocalState> CastLocalState::Initialize(const BoundCastInfo &cast, optional_ptr<ClientContext> context) {
	auto result = make_uniq<CastLocalState>();
	auto cast_data = cast.GetCastData();
	if (cast.HasInitLocalState()) {
		CastLocalStateParameters parameters(context, cast_data);
		result->local_state = cast.InitLocalState(parameters);
	}
	if (cast_data) {
		for (idx_t child_idx = 0; child_idx < cast_data->child_casts.size(); child_idx++) {
			auto &child_cast = cast_data->GetChildCast(child_idx);
			result->child_states.push_back(child_cast.RequiresLocalState() ? Initialize(child_cast, context) : nullptr);
		}
	}
	return result;
}

void CastParameters::SetCastState(optional_ptr<CastLocalState> state) {
	cast_state = state;
	local_state = state ? state->local_state.get() : nullptr;
}

bool CastParameters::CastChild(idx_t child_idx, Vector &source, Vector &result, idx_t count, bool nullify_parent_p) {
	D_ASSERT(cast_data);
	auto &child_cast = cast_data->GetChildCast(child_idx);
	CastParameters child_parameters(*this, child_cast.GetCastData(), nullptr);
	child_parameters.nullify_parent = nullify_parent_p;
	unique_ptr<CastLocalState> owned_state;
	if (cast_state) {
		D_ASSERT(child_idx < cast_state->child_states.size());
		child_parameters.SetCastState(cast_state->child_states[child_idx].get());
	} else if (child_cast.RequiresLocalState()) {
		// the caller did not initialize the local state of this cast - initialize the child state for this call
		owned_state = CastLocalState::Initialize(child_cast, nullptr);
		child_parameters.SetCastState(owned_state.get());
	}
	return child_cast.Cast(source, result, count, child_parameters);
}

BoundCastInfo::BoundCastInfo(cast_function_t function_p, unique_ptr<BoundCastData> cast_data_p,
                             init_cast_local_state_t init_local_state_p)
    : function(function_p), init_local_state(init_local_state_p), cast_data(std::move(cast_data_p)) {
}

BoundCastInfo BoundCastInfo::Copy() const {
	auto result = BoundCastInfo(function, cast_data ? cast_data->Copy() : nullptr, init_local_state);
	result.statistics = statistics;
	result.stability = stability;
	return result;
}

bool BoundCastInfo::Equals(const BoundCastInfo &other) const {
	if (function != other.function || statistics != other.statistics) {
		return false;
	}
	auto child_count = cast_data ? cast_data->child_casts.size() : 0;
	auto other_child_count = other.cast_data ? other.cast_data->child_casts.size() : 0;
	if (child_count != other_child_count) {
		return false;
	}
	for (idx_t child_idx = 0; child_idx < child_count; child_idx++) {
		if (!cast_data->GetChildCast(child_idx).Equals(other.cast_data->GetChildCast(child_idx))) {
			return false;
		}
	}
	return true;
}

bool BoundCastInfo::RequiresLocalState() const {
	return init_local_state || (cast_data && !cast_data->child_casts.empty());
}

unique_ptr<Expression> BindCastInput::BindChildCast(const LogicalType &source, const LogicalType &target) {
	auto child_cast = GetCastFunction(source, target);
	return BoundCastExpression::Create(make_uniq<BoundReferenceExpression>(source, static_cast<storage_t>(0)), target,
	                                   std::move(child_cast));
}

bool DefaultCasts::NopCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	result.Reference(source);
	return true;
}

void HandleCastError::AssignError(const string &error_message, CastParameters &parameters) {
	AssignError(error_message, parameters.error_message, parameters.cast_source, parameters.query_location);
}

void HandleCastError::AssignError(const string &error_message, string *error_message_ptr,
                                  optional_ptr<const Expression> cast_source, QueryLocation error_location) {
	string column;
	if (cast_source && cast_source->HasAlias()) {
		column = " when casting from source column " + cast_source->GetAlias();
	}
	if (!error_message_ptr) {
		throw ConversionException(error_location, error_message + column);
	}
	if (error_message_ptr->empty()) {
		*error_message_ptr = error_message + column;
	}
}

// NULL cast only works if all values in source are NULL, otherwise an unimplemented cast exception is thrown
bool DefaultCasts::TryVectorNullCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	bool success = true;
	if (VectorOperations::HasNotNull(source)) {
		HandleCastError::AssignError(TryCast::UnimplementedCastMessage(source.GetType(), result.GetType()), parameters);
		success = false;
	}
	ConstantVector::SetNull(result, count_t(count));
	return success;
}

bool DefaultCasts::ReinterpretCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	result.Reinterpret(source);
	return true;
}

bool BoundCastInfo::IsNopCast() const {
	return function == DefaultCasts::NopCast;
}

bool BoundCastInfo::IsNullCast() const {
	return function == DefaultCasts::TryVectorNullCast;
}

static bool NullTypeCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	// cast a NULL to another type, just copy the properties and change the type
	ConstantVector::SetNull(result, count_t(count));
	return true;
}

BoundCastInfo DefaultCasts::GetDefaultCastFunction(BindCastInput &input, const LogicalType &source,
                                                   const LogicalType &target) {
	D_ASSERT(source != target);

	if (target.id() == LogicalTypeId::VARIANT) {
		return ImplicitToVariantCast(input, source, target);
	}

	// then check if were casting to a union
	if (source.id() != LogicalTypeId::UNION && source.id() != LogicalTypeId::SQLNULL &&
	    source.id() != LogicalTypeId::VARIANT && target.id() == LogicalTypeId::UNION) {
		return ImplicitToUnionCast(input, source, target);
	}

	// else, switch on source type
	switch (source.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return NumericCastSwitch(input, source, target);
	case LogicalTypeId::POINTER:
		return PointerCastSwitch(input, source, target);
	case LogicalTypeId::UUID:
		return UUIDCastSwitch(input, source, target);
	case LogicalTypeId::DECIMAL:
		return DecimalCastSwitch(input, source, target);
	case LogicalTypeId::DATE:
		return DateCastSwitch(input, source, target);
	case LogicalTypeId::TIME:
		return TimeCastSwitch(input, source, target);
	case LogicalTypeId::TIME_NS:
		return TimeNsCastSwitch(input, source, target);
	case LogicalTypeId::TIME_TZ:
		return TimeTzCastSwitch(input, source, target);
	case LogicalTypeId::TIMESTAMP:
		return TimestampCastSwitch(input, source, target);
	case LogicalTypeId::TIMESTAMP_TZ:
		return TimestampTzCastSwitch(input, source, target);
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return TimestampTzNsCastSwitch(input, source, target);
	case LogicalTypeId::TIMESTAMP_NS:
		return TimestampNsCastSwitch(input, source, target);
	case LogicalTypeId::TIMESTAMP_MS:
		return TimestampMsCastSwitch(input, source, target);
	case LogicalTypeId::TIMESTAMP_SEC:
		return TimestampSecCastSwitch(input, source, target);
	case LogicalTypeId::INTERVAL:
		return IntervalCastSwitch(input, source, target);
	case LogicalTypeId::VARCHAR:
		return StringCastSwitch(input, source, target);
	case LogicalTypeId::BLOB:
		return BlobCastSwitch(input, source, target);
	case LogicalTypeId::BIT:
		return BitCastSwitch(input, source, target);
	case LogicalTypeId::SQLNULL:
		return NullTypeCast;
	case LogicalTypeId::MAP:
		return MapCastSwitch(input, source, target);
	case LogicalTypeId::STRUCT:
		return StructCastSwitch(input, source, target);
	case LogicalTypeId::TUPLE:
		return TupleCastSwitch(input, source, target);
	case LogicalTypeId::LIST:
		return ListCastSwitch(input, source, target);
	case LogicalTypeId::UNION:
		return UnionCastSwitch(input, source, target);
	case LogicalTypeId::VARIANT:
		return VariantCastSwitch(input, source, target);
	case LogicalTypeId::ENUM:
		return EnumCastSwitch(input, source, target);
	case LogicalTypeId::ARRAY:
		return ArrayCastSwitch(input, source, target);
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::GEOGRAPHY:
		return GeoCastSwitch(input, source, target);
	case LogicalTypeId::TYPE:
		return TypeCastSwitch(input, source, target);
	case LogicalTypeId::BIGNUM:
		return BignumCastSwitch(input, source, target);
	default:
		return nullptr;
	}
}

} // namespace duckdb
