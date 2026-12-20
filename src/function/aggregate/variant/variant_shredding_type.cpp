#include "duckdb/function/aggregate/variant_functions.hpp"
#include "duckdb/common/types/variant/variant_shredding_analysis.hpp"
#include "duckdb/common/vector_operations/aggregate_executor.hpp"
#include "duckdb/function/aggregate_function.hpp"

namespace duckdb {

namespace {

struct VariantShreddingTypeState {
	//! Created on the first row, so no rows (NULL) can be told apart from only NULL rows
	VariantAnalyzeData *analysis;
};

struct VariantShreddingTypeOperation {
	template <class STATE>
	static void Initialize(STATE &state) {
		state.analysis = nullptr;
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.analysis) {
			return;
		}
		if (!target.analysis) {
			target.analysis = new VariantAnalyzeData();
		}
		VariantShreddingAnalysis::Combine(*target.analysis, *source.analysis);
	}

	template <class T, class STATE>
	static void Finalize(STATE &state, T &target, AggregateFinalizeData &finalize_data) {
		if (!state.analysis) {
			finalize_data.ReturnNull();
			return;
		}
		LogicalType shredded_type;
		if (!VariantShreddingAnalysis::TryGetShreddedType(*state.analysis, shredded_type)) {
			shredded_type = LogicalType::VARIANT();
		}
		auto type_name = shredded_type.ToString();
		target = finalize_data.ReturnString(type_name);
	}

	template <class STATE>
	static void Destroy(STATE &state, AggregateInputData &) {
		delete state.analysis;
		state.analysis = nullptr;
	}

	static bool IgnoreNull() {
		return false;
	}
};

using STATE = VariantShreddingTypeState;
using OP = VariantShreddingTypeOperation;

//! NULL rows are counted too: how often a value is missing decides whether a type is worth shredding
void VariantShreddingTypeUpdate(Vector inputs[], AggregateInputData &, idx_t input_count, Vector &states, idx_t count) {
	D_ASSERT(input_count == 1);
	if (count == 0) {
		return;
	}
	auto state_values = states.Values<STATE *>();
	vector<VariantAnalyzeData *> analyses(count);
	for (idx_t i = 0; i < count; i++) {
		auto &state = *state_values[i].GetValueUnsafe();
		if (!state.analysis) {
			state.analysis = new VariantAnalyzeData();
		}
		analyses[i] = state.analysis;
	}
	VariantShreddingAnalysis::AnalyzeRows(inputs[0], count, analyses.data());
}

} // namespace

AggregateFunction VariantShreddingTypeFun::GetFunction() {
	AggregateFunction function({LogicalType::VARIANT()}, LogicalType::VARCHAR, AggregateFunction::StateSize<STATE>,
	                           AggregateFunction::StateInitialize<STATE, OP>, VariantShreddingTypeUpdate,
	                           AggregateFunction::StateCombine<STATE, OP>,
	                           AggregateFunction::StateFinalize<STATE, string_t, OP>,
	                           FunctionNullHandling::SPECIAL_HANDLING);
	function.SetStateDestructorCallback(AggregateFunction::StateDestroy<STATE, OP>);
	function.GetSignature().GetParameter(0).SetName("variant");
	function.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	return function;
}

} // namespace duckdb
