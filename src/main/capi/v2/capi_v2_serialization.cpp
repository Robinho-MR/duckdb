#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"

namespace duckdb {
namespace capiv2 {

static SerializationOptions WireOptions(const char *version, idx_t version_length) {
	SerializationOptions options;
	if (version_length > 0) {
		options.storage_compatibility = StorageCompatibility::FromString(string(Convert(version, version_length)));
	}
	return options;
}

//! Writes the object DuckDB's binary serializer writes for "value", and hands the bytes to "sink"
template <class T>
static void SerializeToSink(const T &value, const SerializationOptions &options, duckdb_v2_text_sink_fn sink,
                            void *user_data) {
	MemoryStream stream;
	BinarySerializer serializer(stream, options);
	serializer.Begin();
	value.Serialize(serializer);
	serializer.End();
	InvokeTextSink(sink, std::string_view(const_char_ptr_cast(stream.GetData()), stream.GetPosition()), user_data);
}

//! Reads one object of DuckDB's binary format from the start of "data"
template <class F>
static idx_t DeserializeFrom(const void *data, idx_t size, F &&read) {
	// the stream only reads from the buffer
	MemoryStream stream(data_ptr_cast(const_cast<void *>(data)), size);
	BinaryDeserializer deserializer(stream);
	deserializer.Begin();
	read(deserializer);
	deserializer.End();
	return stream.GetPosition();
}

} // namespace capiv2
} // namespace duckdb

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_data_chunk_serialize(duckdb_v2_data_chunk_handle chunk, const char *storage_version,
                                               idx_t storage_version_length, duckdb_v2_text_sink_fn sink,
                                               void *user_data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(chunk);
	DUCKDB_CHECK_STR_ARG(storage_version, storage_version_length);
	DUCKDB_CHECK_ARG(sink);
	return WithErrorHandler(err, [&]() {
		auto options = WireOptions(storage_version, storage_version_length);
		SerializeToSink(*Convert(chunk), options, sink, user_data);
	});
}

DUCKDB_V2_ERROR duckdb_v2_data_chunk_deserialize(duckdb_v2_factory_handle factory, const void *data, idx_t size,
                                                 duckdb_v2_data_chunk_handle *out_chunk, idx_t *bytes_read,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(out_chunk);
	*out_chunk = nullptr;
	DUCKDB_CHECK_ARG(bytes_read);
	if (!data && size > 0) {
		return duckdb::capiv2::NullArgumentError(err, __func__, "data");
	}
	return WithErrorHandler(err, [&]() {
		if (size == 0) {
			throw duckdb::SerializationException("Cannot read a data chunk from no bytes");
		}
		auto chunk = duckdb::make_uniq<CV2DataChunk>();
		auto read =
		    DeserializeFrom(data, size, [&](duckdb::Deserializer &deserializer) { chunk->Deserialize(deserializer); });
		*bytes_read = read;
		*out_chunk = Convert(chunk.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_logical_type_serialize(duckdb_v2_logical_type_handle type, const char *storage_version,
                                                 idx_t storage_version_length, duckdb_v2_text_sink_fn sink,
                                                 void *user_data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_STR_ARG(storage_version, storage_version_length);
	DUCKDB_CHECK_ARG(sink);
	return WithErrorHandler(err, [&]() {
		auto options = WireOptions(storage_version, storage_version_length);
		auto ref = Convert(type);
		const duckdb::LogicalType &logical_type = *ref;
		SerializeToSink(logical_type, options, sink, user_data);
	});
}

DUCKDB_V2_ERROR duckdb_v2_logical_type_deserialize(const void *data, idx_t size,
                                                   duckdb_v2_logical_type_handle *out_type, idx_t *bytes_read,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(out_type);
	*out_type = nullptr;
	DUCKDB_CHECK_ARG(bytes_read);
	if (!data && size > 0) {
		return duckdb::capiv2::NullArgumentError(err, __func__, "data");
	}
	return WithErrorHandler(err, [&]() {
		if (size == 0) {
			throw duckdb::SerializationException("Cannot read a logical type from no bytes");
		}
		duckdb::LogicalType result;
		auto read = DeserializeFrom(data, size, [&](duckdb::Deserializer &deserializer) {
			result = duckdb::LogicalType::Deserialize(deserializer);
		});
		*bytes_read = read;
		*out_type = Convert(CV2LogicalType(std::move(result)));
	});
}
