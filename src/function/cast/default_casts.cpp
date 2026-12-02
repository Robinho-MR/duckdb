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
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

BindCastInfo::~BindCastInfo() {
}

BoundCastData::~BoundCastData() {
}

CastLocalState::CastLocalState() {
}

CastLocalState::~CastLocalState() {
}

void CastLocalState::SetParameters(string *error_message_p, bool strict_p, bool nullify_parent_p,
                                   QueryLocation query_location_p) {
	has_parameters = true;
	error_message = error_message_p;
	strict = strict_p;
	nullify_parent = nullify_parent_p;
	query_location = query_location_p;
	all_converted = true;
}

unique_ptr<CastLocalState> CastLocalState::Initialize(const BoundCastInfo &cast, optional_ptr<Context> services) {
	auto result = make_uniq<CastLocalState>();
	if (cast.HasInitLocalState()) {
		CastLocalStateParameters parameters(Context::TryGetClientContext(services), cast.GetCastData());
		result->local_state = cast.InitLocalState(parameters);
	}
	for (idx_t child_idx = 0; child_idx < cast.ChildCastCount(); child_idx++) {
		auto &child_cast = cast.GetChildCastExpression(child_idx);
		result->child_executors.push_back(make_uniq<CastExecutor>(services, child_cast));
	}
	return result;
}

CastLocalState &CastLocalState::Get(ExpressionExecutor &executor) {
	auto &root_state = *executor.GetStates()[0]->root_state;
	return ExecuteFunctionState::GetFunctionState(root_state)->Cast<CastLocalState>();
}

CastParameters &CastParameters::Get(ExpressionState &state) {
	return ExecuteFunctionState::GetFunctionState(state)->Cast<CastLocalState>().parameters;
}

CastParameters::CastParameters(const BoundCastInfo &cast, bool strict, string *error_message,
                               optional_ptr<CastLocalState> cast_state, bool nullify_parent)
    : CastParameters(cast.GetCastData(), strict, error_message, nullptr, nullify_parent) {
	this->cast_state = cast_state;
	local_state = cast_state ? cast_state->local_state.get() : nullptr;
}

bool CastParameters::CastChild(idx_t child_idx, Vector &source, Vector &result, idx_t count, bool nullify_parent_p) {
	if (!cast_state) {
		throw InternalException("CastParameters::CastChild called without the local state of the cast");
	}
	// the child cast is a regular cast expression - execute it, passing on the parameters of this cast
	return cast_state->child_executors[child_idx]->Cast(source, result, count, error_message, strict, nullify_parent_p,
	                                                    query_location);
}

CastExecutor::CastExecutor(optional_ptr<Context> context, const Expression &cast_expr) {
	Initialize(context, cast_expr);
}

CastExecutor::CastExecutor(optional_ptr<Context> context, BoundCastInfo cast, const LogicalType &source,
                           const LogicalType &target) {
	owned_cast_expr = BoundCastExpression::Create(
	    make_uniq<BoundReferenceExpression>(source, static_cast<storage_t>(0)), target, std::move(cast));
	Initialize(context, *owned_cast_expr);
}

CastExecutor::~CastExecutor() {
}

void CastExecutor::Initialize(optional_ptr<Context> context, const Expression &cast_expr) {
	executor = make_uniq<ExpressionExecutor>(context, cast_expr);
	auto &source = BoundCastExpression::Child(cast_expr.Cast<BoundFunctionExpression>());
	input.InitializeEmpty({source.GetReturnType()});
}

bool CastExecutor::Cast(Vector &source, Vector &result, idx_t count, string *error_message, bool strict,
                        bool nullify_parent, QueryLocation query_location) {
	auto &cast_state = CastLocalState::Get(*executor);
	cast_state.SetParameters(error_message, strict, nullify_parent, query_location);
	input.data[0].Reference(source);
	input.SetCardinalityUnsafe(count);
	executor->ExecuteExpression(input, result);
	return cast_state.all_converted;
}

CastStatisticsInput::CastStatisticsInput(BoundCastInfo &cast_p, const LogicalType &source_type_p,
                                         const LogicalType &target_type_p, const BaseStatistics &child_stats_p,
                                         optional_ptr<ClientContext> context_p)
    : cast(cast_p), source_type(source_type_p), target_type(target_type_p), child_stats(child_stats_p),
      context(context_p) {
}

unique_ptr<BaseStatistics> CastStatisticsInput::PropagateChild(idx_t child_idx,
                                                               const BaseStatistics &child_source_stats) {
	auto &child_cast = cast.GetChildCastExpressionMutable(child_idx).Cast<BoundFunctionExpression>();
	return BoundCastExpression::PropagateStatistics(child_cast, child_source_stats, context);
}

BoundCastInfo::BoundCastInfo(cast_scalar_function_t function_p, unique_ptr<BoundCastData> cast_data_p,
                             init_cast_local_state_t init_local_state_p)
    : function(function_p), init_local_state(init_local_state_p), cast_data(std::move(cast_data_p)) {
}

BoundCastInfo::~BoundCastInfo() {
}

BoundCastInfo::BoundCastInfo(BoundCastInfo &&other) noexcept = default;
BoundCastInfo &BoundCastInfo::operator=(BoundCastInfo &&other) noexcept = default;

BoundCastInfo BoundCastInfo::Copy() const {
	auto result = BoundCastInfo(function, cast_data ? cast_data->Copy() : nullptr, init_local_state);
	result.statistics = statistics;
	result.stability = stability;
	for (auto &child_cast : child_casts) {
		result.child_casts.push_back(child_cast->Copy());
	}
	return result;
}

bool BoundCastInfo::Equals(const BoundCastInfo &other) const {
	if (function != other.function || statistics != other.statistics ||
	    child_casts.size() != other.child_casts.size()) {
		return false;
	}
	for (idx_t child_idx = 0; child_idx < child_casts.size(); child_idx++) {
		if (!child_casts[child_idx]->Equals(*other.child_casts[child_idx])) {
			return false;
		}
	}
	return true;
}

bool BoundCastInfo::RequiresLocalState() const {
	return init_local_state || !child_casts.empty();
}

idx_t BoundCastInfo::AddChildCast(unique_ptr<Expression> child_cast) {
	D_ASSERT(child_cast && BoundCastExpression::IsCast(*child_cast));
	child_casts.push_back(std::move(child_cast));
	return child_casts.size() - 1;
}

void BoundCastInfo::ReplaceChildCast(idx_t child_idx, unique_ptr<Expression> child_cast) {
	D_ASSERT(child_idx < child_casts.size() && BoundCastExpression::IsCast(*child_cast));
	child_casts[child_idx] = std::move(child_cast);
}

const Expression &BoundCastInfo::GetChildCastExpression(idx_t child_idx) const {
	D_ASSERT(child_idx < child_casts.size());
	return *child_casts[child_idx];
}

Expression &BoundCastInfo::GetChildCastExpressionMutable(idx_t child_idx) {
	D_ASSERT(child_idx < child_casts.size());
	return *child_casts[child_idx];
}

const BoundCastInfo &BoundCastInfo::GetChildCast(idx_t child_idx) const {
	return BoundCastExpression::GetBoundCast(GetChildCastExpression(child_idx).Cast<BoundFunctionExpression>());
}

BoundCastInfo &BoundCastInfo::GetChildCastMutable(idx_t child_idx) {
	auto &child_cast = GetChildCastExpressionMutable(child_idx).Cast<BoundFunctionExpression>();
	return BoundCastExpression::GetBoundCastMutable(child_cast);
}

unique_ptr<BaseStatistics> BoundCastInfo::PropagateStatistics(const LogicalType &source_type,
                                                              const LogicalType &target_type,
                                                              const BaseStatistics &child_stats,
                                                              optional_ptr<ClientContext> context) {
	if (!statistics) {
		return nullptr;
	}
	CastStatisticsInput input(*this, source_type, target_type, child_stats, context);
	return statistics(input);
}

unique_ptr<Expression> BindCastInput::BindChildCast(const LogicalType &source, const LogicalType &target) {
	auto child_cast = GetCastFunction(source, target);
	return BoundCastExpression::Create(make_uniq<BoundReferenceExpression>(source, static_cast<storage_t>(0)), target,
	                                   std::move(child_cast));
}

void DefaultCasts::NopCast(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &source = args.data[0];
	result.Reference(source);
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
void DefaultCasts::TryVectorNullCast(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &parameters = CastParameters::Get(state);
	auto &source = args.data[0];
	const idx_t count = args.size();
	bool success = true;
	if (VectorOperations::HasNotNull(source)) {
		HandleCastError::AssignError(TryCast::UnimplementedCastMessage(source.GetType(), result.GetType()), parameters);
		success = false;
	}
	ConstantVector::SetNull(result, count_t(count));
	return parameters.AddResult(success);
}

void DefaultCasts::ReinterpretCast(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &source = args.data[0];
	result.Reinterpret(source);
}

bool BoundCastInfo::IsNopCast() const {
	return function == DefaultCasts::NopCast;
}

bool BoundCastInfo::IsNullCast() const {
	return function == DefaultCasts::TryVectorNullCast;
}

static void NullTypeCast(DataChunk &args, ExpressionState &state, Vector &result) {
	const idx_t count = args.size();
	// cast a NULL to another type, just copy the properties and change the type
	ConstantVector::SetNull(result, count_t(count));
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
