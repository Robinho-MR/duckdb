//===----------------------------------------------------------------------===//
//                         DuckDB
//
// writer/column_writer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "writer/parquet_write_common.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

class MemoryStream;
class ParquetWriter;
class ColumnWriterPageState;
class PrimitiveColumnWriterState;
struct ChildFieldIDs;
class ParquetBloomFilter;

//! What the writer knows about a column of the written schema
struct ParquetColumnSchema {
	static ParquetColumnSchema FromLogicalType(const string &name, const LogicalType &type, idx_t max_define,
	                                           idx_t max_repeat, duckdb_parquet::FieldRepetitionType::type repetition);

	string name;
	idx_t max_define = 1;
	idx_t max_repeat = 0;
	//! Set by FinalizeSchema
	optional_idx schema_index;
	LogicalType type;
	optional_idx field_id;
	duckdb_parquet::FieldRepetitionType::type repetition_type = duckdb_parquet::FieldRepetitionType::OPTIONAL;
};

class ColumnWriterState {
public:
	virtual ~ColumnWriterState();

	unsafe_vector<uint16_t> definition_levels;
	unsafe_vector<uint16_t> repetition_levels;
	unsafe_vector<uint8_t> is_empty;
	idx_t parent_null_count = 0;
	idx_t null_count = 0;
	optional_ptr<idx_t> fallback_filter_bytes_remaining;

public:
	template <class TARGET>
	TARGET &Cast() {
		D_ASSERT(dynamic_cast<TARGET *>(this));
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		D_ASSERT(dynamic_cast<const TARGET *>(this));
		return reinterpret_cast<const TARGET &>(*this);
	}
};

class ColumnWriterPageState {
public:
	virtual ~ColumnWriterPageState() {
	}

public:
	template <class TARGET>
	TARGET &Cast() {
		D_ASSERT(dynamic_cast<TARGET *>(this));
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		D_ASSERT(dynamic_cast<const TARGET *>(this));
		return reinterpret_cast<const TARGET &>(*this);
	}
};

class ColumnWriter {
protected:
	static constexpr uint16_t PARQUET_DEFINE_VALID = UINT16_C(65535);

public:
	ColumnWriter(ParquetWriter &writer, ParquetColumnSchema &&column_schema, vector<string> schema_path);
	virtual ~ColumnWriter();

public:
	const LogicalType &Type() const {
		return column_schema.type;
	}
	const ParquetColumnSchema &Schema() const {
		return column_schema;
	}
	ParquetColumnSchema &Schema() {
		return column_schema;
	}
	inline idx_t SchemaIndex() const {
		D_ASSERT(column_schema.schema_index.IsValid());
		return column_schema.schema_index.GetIndex();
	}
	inline idx_t MaxDefine() const {
		return column_schema.max_define;
	}
	idx_t MaxRepeat() const {
		return column_schema.max_repeat;
	}

	const vector<unique_ptr<ColumnWriter>> &ChildWriters() const {
		return child_writers;
	}

	//! Mark this writer (and descendants) as REQUIRED in the Parquet schema
	void MarkRepetitionRequired();

	virtual bool SupportsBloomFilterFallback() const {
		return false;
	}

	virtual idx_t FinalizeSchema(duckdb_parquet::SchemaElementList &schemas) = 0;

	//! Create the column writer for a specific type recursively
	static unique_ptr<ColumnWriter> CreateWriterRecursive(ParquetWriter &writer, vector<string> path_in_schema,
	                                                      const LogicalType &type, const string &name,
	                                                      optional_ptr<const ChildFieldIDs> field_ids,
	                                                      idx_t max_repeat = 0, idx_t max_define = 1,
	                                                      bool can_have_nulls = true);

	virtual unique_ptr<ColumnWriterState> InitializeWriteState(duckdb_parquet::RowGroup &row_group) = 0;

	//! indicates whether the write need to analyse the data before preparing it
	virtual bool HasAnalyze() {
		return false;
	}

	virtual void Analyze(ColumnWriterState &state, ColumnWriterState *parent, const ColumnInput &input) {
		throw NotImplementedException("Writer does not need analysis");
	}

	//! Called after all data has been passed to Analyze
	virtual void FinalizeAnalyze(ColumnWriterState &state) {
		throw NotImplementedException("Writer does not need analysis");
	}

	virtual void Prepare(ColumnWriterState &state, ColumnWriterState *parent, const ColumnInput &input,
	                     bool vector_can_span_multiple_pages) = 0;

	virtual void BeginWrite(ColumnWriterState &state) = 0;
	virtual void Write(ColumnWriterState &state, const ColumnInput &input) = 0;
	virtual void PrepareWrite(ColumnWriterState &state) = 0;
	virtual void FinalizeWrite(ColumnWriterState &state) = 0;

public:
	template <class TARGET>
	TARGET &Cast() {
		D_ASSERT(dynamic_cast<TARGET *>(this));
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		D_ASSERT(dynamic_cast<const TARGET *>(this));
		return reinterpret_cast<const TARGET &>(*this);
	}

	//! The size of a page as stored in its header, throws if it does not fit
	static int32_t PageHeaderSize(idx_t size, const char *size_name);

protected:
	void HandleDefineLevels(ColumnWriterState &state, ColumnWriterState *parent, const ColumnInput &input,
	                        const uint16_t define_value, const uint16_t null_value) const;
	void HandleRepeatLevels(ColumnWriterState &state_p, ColumnWriterState *parent, idx_t count) const;

	//! Compress a page through the codec of the file
	void CompressPage(MemoryStream &temp_writer, size_t &compressed_size, data_ptr_t &compressed_data,
	                  AllocatedData &compressed_buf);

	void DecrementMaxDefineRecursive();

public:
	ParquetWriter &writer;
	//! The parent writer (if this is a nested field)
	optional_ptr<ColumnWriter> parent;
	ParquetColumnSchema column_schema;
	vector<string> schema_path;
	bool can_have_nulls;
	bool bloom_filter_fallback = false;

protected:
	vector<unique_ptr<ColumnWriter>> child_writers;
};

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
