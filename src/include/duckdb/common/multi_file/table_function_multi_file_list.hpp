//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/multi_file/table_function_multi_file_list.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parallel/thread_context.hpp"

namespace duckdb {

//! MultiFileList whose files are produced by a table function from the catalog, which is run lazily - one chunk at
//! a time - as files are requested. The first column the function produces holds the files: a VARCHAR path, or a
//! file struct (a STRUCT or VARIANT) that holds the options to open the file with - see OpenFileInfo::FromValue.
//! An optional second column of type MAP(VARCHAR, ...) holds (further) options to open the file with.
//! The function is run outside of a pipeline, on one thread, with one global and one local state
class TableFunctionMultiFileList : public LazyMultiFileList {
public:
	//! Look up the built-in table function in the system catalog, bind it over the given inputs and list the files it
	//! produces
	TableFunctionMultiFileList(ClientContext &context, const Identifier &function_name, vector<Value> inputs,
	                           named_argument_map_t named_parameters = named_argument_map_t());
	//! List the files of an already bound table function - no catalog lookup, the bind data is owned by the list
	TableFunctionMultiFileList(ClientContext &context, TableFunction function, unique_ptr<FunctionData> bind_data,
	                           vector<LogicalType> return_types);
	~TableFunctionMultiFileList() override;

	//! The bind data of the function that produces the files
	optional_ptr<FunctionData> GetBindData() const {
		return bind_data.get();
	}
	ClientContext &GetClientContext() const {
		return context;
	}

	//! Displays the files the function was called with (e.g. the globs), rather than the files they expand to
	vector<OpenFileInfo> GetDisplayFileList(optional_idx max_files = optional_idx()) const override;
	//! Lets the function narrow down the files it produces to the filters of the scan, if it has a filter pushdown
	//! callback, then prunes the files it then produces as any list does
	unique_ptr<MultiFileList> ComplexFilterPushdown(ClientContext &context, const MultiFileOptions &options,
	                                                MultiFilePushdownInfo &info,
	                                                vector<unique_ptr<Expression>> &filters) const override;
	//! The cardinality the function estimates for the scan of its files, if it has a cardinality callback
	unique_ptr<NodeStatistics> GetCardinality(ClientContext &context) const override;

	//! A list of the files of the same function with a copy of its bind data, which runs the function anew - e.g.
	//! once the function narrowed down the files it produces to the filters of the scan
	unique_ptr<TableFunctionMultiFileList> Restart() const;
	//! A list of the same files in the same order, which keeps the bind data of the function: lists every file first
	unique_ptr<MultiFileList> Copy() const override;

protected:
	bool ExpandNextPath() const override;

private:
	//! Initialize the state of the function - happens on the first expansion, so creating the list does no work
	void InitializeFunction() const;
	//! Read the files from the chunk the function produced
	void ReadFiles(DataChunk &output) const;

private:
	//! The ClientContext the function is run in
	ClientContext &context;
	//! The table function that produces the files
	TableFunction function;
	unique_ptr<FunctionData> bind_data;
	//! The types the function produces - the first one holds the files
	vector<LogicalType> return_types;
	//! The files the function was called with, if its first input is a file or a list of files
	vector<OpenFileInfo> input_files;

	mutable bool initialized = false;
	mutable unique_ptr<GlobalTableFunctionState> global_state;
	//! The thread the local state of the function is initialized for
	mutable unique_ptr<ThreadContext> thread_context;
	mutable unique_ptr<LocalTableFunctionState> local_state;
	mutable DataChunk chunk;
};

} // namespace duckdb
