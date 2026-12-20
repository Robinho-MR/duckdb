cmake_minimum_required(VERSION 3.5...3.29)

project(ParquetV2Extension)

# The port of the parquet extension onto DuckDB's stable C++ API
# (tools/cpp/duckdb_cpp.hpp): it includes nothing of the engine. Built as the
# parquet extension when DUCKDB_PARQUET_V2 is set.

set_extension_version_sources(parquet src/writer/parquet_writer.cpp)

set(PARQUET_V2_INCLUDE_DIRS
    ${CMAKE_CURRENT_LIST_DIR}/include
    ${CMAKE_CURRENT_LIST_DIR}/include/util
    ${DUCKDB_MODULE_BASE_DIR}/tools/cpp
    ${DUCKDB_MODULE_BASE_DIR}/third_party/parquet
    ${DUCKDB_MODULE_BASE_DIR}/third_party/thrift
    ${DUCKDB_MODULE_BASE_DIR}/third_party/snappy
    ${DUCKDB_MODULE_BASE_DIR}/third_party/lz4
    ${DUCKDB_MODULE_BASE_DIR}/third_party/brotli/include)

set(TP ${DUCKDB_MODULE_BASE_DIR}/third_party)
set(PARQUET_V2_EXTENSION_FILES
    src/parquet_compression.cpp
    src/parquet_copy.cpp
    src/parquet_crypto.cpp
    src/parquet_extension.cpp
    src/parquet_file.cpp
    src/parquet_metadata.cpp
    src/parquet_pruning.cpp
    src/parquet_reader.cpp
    src/parquet_scan.cpp
    src/parquet_statistics.cpp
    src/writer/array_column_writer.cpp
    src/writer/boolean_column_writer.cpp
    src/writer/column_writer.cpp
    src/writer/decimal_column_writer.cpp
    src/writer/enum_column_writer.cpp
    src/writer/geometry_column_writer.cpp
    src/writer/list_column_writer.cpp
    src/writer/parquet_bloom_filter.cpp
    src/writer/parquet_field_id.cpp
    src/writer/parquet_write_common.cpp
    src/writer/parquet_writer.cpp
    src/writer/primitive_column_writer.cpp
    src/writer/struct_column_writer.cpp
    src/writer/variant_column_writer.cpp)

# the generated thrift code has statics we do not control
if(STATIC_LIFETIME_WARNINGS)
  set_source_files_properties(
    ${TP}/parquet/parquet_types.cpp
    PROPERTIES COMPILE_OPTIONS
               "-Wno-exit-time-destructors;-Wno-global-constructors")
endif()
set(PARQUET_V2_EXTENSION_FILES
    ${PARQUET_V2_EXTENSION_FILES}
    ${TP}/parquet/parquet_types.cpp
    ${TP}/thrift/thrift/protocol/TProtocol.cpp
    ${TP}/thrift/thrift/transport/TTransportException.cpp
    ${TP}/thrift/thrift/transport/TBufferTransports.cpp
    ${TP}/snappy/snappy.cc
    ${TP}/snappy/snappy-sinksource.cc
    ${TP}/lz4/lz4.cpp
    ${TP}/brotli/enc/dictionary_hash.cpp
    ${TP}/brotli/enc/backward_references_hq.cpp
    ${TP}/brotli/enc/histogram.cpp
    ${TP}/brotli/enc/memory.cpp
    ${TP}/brotli/enc/entropy_encode.cpp
    ${TP}/brotli/enc/compound_dictionary.cpp
    ${TP}/brotli/enc/compress_fragment_two_pass.cpp
    ${TP}/brotli/enc/block_splitter.cpp
    ${TP}/brotli/enc/command.cpp
    ${TP}/brotli/enc/encode.cpp
    ${TP}/brotli/enc/encoder_dict.cpp
    ${TP}/brotli/enc/cluster.cpp
    ${TP}/brotli/enc/backward_references.cpp
    ${TP}/brotli/enc/utf8_util.cpp
    ${TP}/brotli/enc/compress_fragment.cpp
    ${TP}/brotli/enc/fast_log.cpp
    ${TP}/brotli/enc/brotli_bit_stream.cpp
    ${TP}/brotli/enc/bit_cost.cpp
    ${TP}/brotli/enc/static_dict.cpp
    ${TP}/brotli/enc/literal_cost.cpp
    ${TP}/brotli/enc/metablock.cpp
    ${TP}/brotli/common/dictionary.cpp
    ${TP}/brotli/common/constants.cpp
    ${TP}/brotli/common/transform.cpp
    ${TP}/brotli/common/platform.cpp
    ${TP}/brotli/common/shared_dictionary.cpp
    ${TP}/brotli/common/context.cpp
    ${TP}/brotli/dec/state.cpp
    ${TP}/brotli/dec/decode.cpp
    ${TP}/brotli/dec/huffman.cpp
    ${TP}/brotli/dec/bit_reader.cpp)

build_static_extension_capi_unstable(parquet "" ${PARQUET_V2_EXTENSION_FILES})
target_include_directories(parquet_extension PRIVATE ${PARQUET_V2_INCLUDE_DIRS})
# The thrift headers use std::vector instead of the engine's vector
target_compile_definitions(parquet_extension
                           PRIVATE DUCKDB_PARQUET_THRIFT_STANDALONE)
target_link_libraries(parquet_extension duckdb_cpp_api duckdb_yyjson)

if(EMSCRIPTEN OR WASM_LOADABLE_EXTENSIONS)
  build_loadable_extension_capi_unstable(
    parquet "" ${PARQUET_V2_EXTENSION_FILES}
    ${DUCKDB_MODULE_BASE_DIR}/tools/cpp/duckdb_cpp.cpp)
else()
  build_loadable_extension_capi_unstable(parquet ""
                                         ${PARQUET_V2_EXTENSION_FILES})
  target_link_libraries(parquet_loadable_extension duckdb_cpp_api_loadable)
endif()
target_link_libraries(parquet_loadable_extension duckdb_yyjson)
target_compile_definitions(
  parquet_loadable_extension PRIVATE DUCKDB_CPP_API_LOADABLE
                                     DUCKDB_PARQUET_THRIFT_STANDALONE)
target_include_directories(parquet_loadable_extension
                           PRIVATE ${PARQUET_V2_INCLUDE_DIRS})

install(
  TARGETS parquet_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
