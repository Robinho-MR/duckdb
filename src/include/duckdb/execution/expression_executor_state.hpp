//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/expression_executor_state.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/function.hpp"

namespace duckdb {

class Expression;
class BoundFunctionExpression;
class ExpressionExecutor;
struct ExpressionExecutorState;
struct FunctionLocalState;

//! Collects rows for which a scalar function reported an error, instead of the function throwing an exception.
//! Installed by expressions that tolerate errors (e.g. TRY).
class RowErrors {
public:
	//! Number of distinct rows that have an error
	idx_t Count() const {
		return rows.size();
	}
	//! The rows with an error, in the order they were reported
	const vector<idx_t> &Rows() const {
		return rows;
	}
	bool IsError(idx_t row) const {
		return row < flags.size() && flags[row];
	}
	//! The first error that was reported (only valid if Count() > 0)
	const ErrorData &FirstError() const {
		return first_error;
	}
	//! Record an error for a row. Only the first error per row is kept.
	void Add(idx_t row, const ErrorData &error) {
		if (IsError(row)) {
			return;
		}
		if (rows.empty()) {
			first_error = error;
		}
		if (row >= flags.size()) {
			flags.resize(row + 1, false);
		}
		flags[row] = true;
		rows.push_back(row);
	}

private:
	vector<bool> flags;
	vector<idx_t> rows;
	ErrorData first_error;
};

struct ExpressionState {
	ExpressionState(const Expression &expr, ExpressionExecutorState &root);
	virtual ~ExpressionState() {
	}

	const Expression &expr;
	ExpressionExecutorState &root;
	vector<unique_ptr<ExpressionState>> child_states;
	vector<LogicalType> types;
	DataChunk intermediate_chunk;
	vector<bool> initialize;

public:
	void AddChild(const Expression &child_expr);
	void Finalize();
	Allocator &GetAllocator();
	DUCKDB_API Context &GetContext();
	bool HasClientContext();
	//! The client context - throws if the expression is executed without a client context
	DUCKDB_API ClientContext &GetClientContext();

	void Verify(ExpressionExecutorState &root);

	//! Whether errors reported through ReportRowError are collected per row instead of thrown
	DUCKDB_API bool CollectsRowErrors() const;
	//! Report an error for a single row of the function result - the row is turned into NULL.
	//! If no caller collects row errors, the error is thrown instead, so functions can use this unconditionally.
	DUCKDB_API void ReportRowError(idx_t row, const ErrorData &error);

	//! Reset any cached dictionary expression states in this expression state and its children
	virtual void ResetDictionaryStates();

public:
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

struct ExecuteFunctionState : public ExpressionState {
public:
	ExecuteFunctionState(const Expression &expr, ExpressionExecutorState &root);
	~ExecuteFunctionState() override;

public:
	static optional_ptr<FunctionLocalState> GetFunctionState(ExpressionState &state) {
		return state.Cast<ExecuteFunctionState>().local_state.get();
	}

	bool TryExecuteDictionaryExpression(const BoundFunctionExpression &expr, DataChunk &args, ExpressionState &state,
	                                    Vector &result);

	void ResetDictionaryStates() override;

public:
	unique_ptr<FunctionLocalState> local_state;
	//! Execution error of the state initialization, thrown on execution so that a surrounding TRY can handle it
	ErrorData init_error;
	//! The buffers of all-constant arguments, which can be shared with the input and have to get their size back
	vector<buffer_ptr<VectorBuffer>> constant_argument_buffers;

private:
	//! The column index of the "unary" input column that may be a dictionary vector
	//! Only valid when the expression is eligible for the dictionary expression optimization
	//! This is the case when the input is "practically unary", i.e., only one non-const input column
	optional_idx input_col_idx;
	//! Vector holding the expression executed on the entire dictionary
	buffer_ptr<DictionaryEntry> output_dictionary;
	//! ID of the input dictionary Vector
	string current_input_dictionary_id;
};

struct ExpressionExecutorState {
	ExpressionExecutorState();

	unique_ptr<ExpressionState> root_state;
	ExpressionExecutor *executor = nullptr;
	//! If set, scalar functions report row errors here instead of throwing
	optional_ptr<RowErrors> row_errors;
	//! True while initializing the states below a TRY
	bool inside_try = false;

	void Verify();
};

//! Sets (or clears, when passing nullptr) the row error collector for the lifetime of the scope
class RowErrorScope {
public:
	RowErrorScope(ExpressionExecutorState &root_p, optional_ptr<RowErrors> errors)
	    : root(root_p), previous(root_p.row_errors) {
		root.row_errors = errors;
	}
	~RowErrorScope() {
		root.row_errors = previous;
	}
	RowErrorScope(const RowErrorScope &) = delete;
	RowErrorScope &operator=(const RowErrorScope &) = delete;

private:
	ExpressionExecutorState &root;
	optional_ptr<RowErrors> previous;
};

} // namespace duckdb
