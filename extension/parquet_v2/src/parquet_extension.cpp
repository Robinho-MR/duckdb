#include "parquet_compression.hpp"
#include "parquet_copy.hpp"
#include "parquet_crypto.hpp"
#include "parquet_metadata.hpp"
#include "parquet_scan.hpp"
#include "parquet_v2_common.hpp"

#include "duckdb_cpp_extension.hpp"

#include <map>
#include <mutex>

namespace duckdb {
namespace parquet_v2 {

using cxx::CustomOption;
using cxx::PragmaFunction;
using cxx::ReplacementScan;

namespace {

//===--------------------------------------------------------------------===//
// Keys
//===--------------------------------------------------------------------===//
bool ValidKey(const string &key) {
	return key.size() == 16 || key.size() == 24 || key.size() == 32;
}

int32_t Base64Digit(char c) {
	if (c >= 'A' && c <= 'Z') {
		return c - 'A';
	}
	if (c >= 'a' && c <= 'z') {
		return c - 'a' + 26;
	}
	if (c >= '0' && c <= '9') {
		return c - '0' + 52;
	}
	if (c == '+') {
		return 62;
	}
	if (c == '/') {
		return 63;
	}
	return -1;
}

//! Decodes standard base64; padding only in the final group
bool TryBase64Decode(const string &input, string &output) {
	if (input.size() % 4 != 0) {
		return false;
	}
	output.clear();
	for (idx_t i = 0; i < input.size(); i += 4) {
		bool last = i + 4 == input.size();
		uint32_t combined = 0;
		idx_t padding = 0;
		for (idx_t j = 0; j < 4; j++) {
			auto c = input[i + j];
			if (c == '=' && last && j >= 2) {
				if (j == 2 && input[i + 3] != '=') {
					return false;
				}
				padding++;
				combined <<= 6;
				continue;
			}
			auto digit = Base64Digit(c);
			if (digit < 0 || padding > 0) {
				return false;
			}
			combined = (combined << 6) | static_cast<uint32_t>(digit);
		}
		output += static_cast<char>((combined >> 16) & 0xFF);
		if (padding < 2) {
			output += static_cast<char>((combined >> 8) & 0xFF);
		}
		if (padding < 1) {
			output += static_cast<char>(combined & 0xFF);
		}
	}
	return true;
}

string ValueToString(Factory &factory, const Value &value) {
	auto text_value = value.Cast(factory, factory.CreateType(cxx::LogicalTypeId::VARCHAR));
	auto text = text_value.Get<varchar_t>();
	return string(static_cast<string_view>(text));
}

void AddParquetKey(PragmaFunction::ExecInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto key_name_value = input.GetConstantArgument(0);
	auto key_value = input.GetConstantArgument(1);
	if (key_name_value.IsNull() || key_value.IsNull()) {
		throw cxx::InvalidInputException("add_parquet_key: key name and key cannot be NULL");
	}
	auto key_name = ValueToString(factory, key_name_value);
	auto key = ValueToString(factory, key_value);
	if (!ValidKey(key)) {
		string decoded_key;
		if (!TryBase64Decode(key, decoded_key)) {
			throw cxx::InvalidInputException("Invalid AES key. Not a plain AES key NOR a base64 encoded string");
		}
		if (!ValidKey(decoded_key)) {
			throw cxx::InvalidInputException(
			    "Invalid AES key. Must have a length of 128, 192, or 256 bits (16, 24, or 32 bytes)");
		}
		key = std::move(decoded_key);
	}
	auto keys = ParquetKeys::Get(context);
	std::lock_guard<std::mutex> guard(keys->lock);
	keys->keys[key_name] = std::move(key);
}

//===--------------------------------------------------------------------===//
// Replacement scan
//===--------------------------------------------------------------------===//
bool CanReplace(const string &table_name) {
	auto lower_name = StringUtil::Lower(table_name);
	if (StringUtil::EndsWith(lower_name, ".gz")) {
		lower_name = lower_name.substr(0, lower_name.size() - 3);
	} else if (StringUtil::EndsWith(lower_name, ".zst")) {
		lower_name = lower_name.substr(0, lower_name.size() - 4);
	}
	return StringUtil::EndsWith(lower_name, ".parquet") || lower_name.find(".parquet?") != string::npos;
}

//! The file name up to its first dot, like FileSystem::ExtractBaseName
string ExtractBaseName(const string &path) {
	auto sep = path.find_last_of("/\\");
	auto name = sep == string::npos ? path : path.substr(sep + 1);
	return name.substr(0, name.find('.'));
}

void ParquetScanReplacement(ReplacementScan::Input &input) {
	auto name = input.GetName();
	string table_name;
	for (idx_t i = 0; i < name.GetPartCount(); i++) {
		auto part = name.GetPart(i);
		if (part.empty()) {
			continue;
		}
		if (!table_name.empty()) {
			table_name += ".";
		}
		table_name += string(part);
	}
	if (!CanReplace(table_name)) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	input.SetFunctionName("parquet_scan");
	input.AddArgument(Value::Create(factory, varchar_t(table_name)));
	if (!HasGlob(table_name)) {
		input.SetAlias(ExtractBaseName(table_name));
	}
}

//===--------------------------------------------------------------------===//
// Settings
//===--------------------------------------------------------------------===//
void AddOption(Extension &extension, Factory &factory, const char *name, const char *description,
               const LogicalType &type, const Value &default_value) {
	auto option = CustomOption::Create(factory);
	option.SetName(name)
	    .SetType(type)
	    .SetDefaultValue(default_value)
	    .SetDescription(description)
	    .SetDefaultScope(cxx::SettingScope::SESSION);
	try {
		extension.Register(option);
	} catch (std::exception &ex) {
		// a database reopened with the same config loads the extension again, and keeps the options it has
		if (string(ex.what()).find("already exists") == string::npos) {
			throw;
		}
	}
}

void RegisterSettings(Extension &extension, Factory &factory) {
	auto boolean = factory.CreateType(cxx::LogicalTypeId::BOOLEAN);
	auto ubigint = factory.CreateType(cxx::LogicalTypeId::UBIGINT);
	auto add_bool = [&](const char *name, const char *description, bool default_value) {
		AddOption(extension, factory, name, description, boolean, Value::Create(factory, default_value));
	};
	add_bool("binary_as_string", "In Parquet files, interpret binary data as a string.", false);
	add_bool("parquet_can_have_nan",
	         "In Parquet files without a nan_count, assume FLOAT/DOUBLE columns can hold NaN outside their min/max. "
	         "The default for the can_have_nan option of Parquet scans.",
	         false);
	add_bool("disable_parquet_prefetching", "Disable the prefetching mechanism in Parquet", false);
	add_bool(
	    "debug_parquet_v2_reader_filters",
	    "DEBUG SETTING: whether Parquet scans evaluate the filters they can take over as they read, before reading "
	    "the other columns of the rows",
	    true);
	add_bool("prefetch_all_parquet_files",
	         "(deprecated) Parquet files are now always prefetched, this setting has no effect", false);
	AddOption(extension, factory, "parquet_prefetch_column_gap",
	          "Byte gap under which Parquet prefetch I/O ranges are coalesced (NULL lets the cost model adapt it)",
	          ubigint, Value::CreateNull(factory, ubigint));
	add_bool("parquet_metadata_cache", "Cache Parquet metadata - useful when reading the same files multiple times",
	         false);
	add_bool("parquet_use_page_index",
	         "Use the page index (ColumnIndex and OffsetIndex) of Parquet files to skip the pages that cannot contain "
	         "rows matching the filters",
	         true);
	add_bool("enable_geoparquet_conversion",
	         "Attempt to decode/encode geometry data in/as GeoParquet files if the spatial extension is present.",
	         true);
}

} // namespace

} // namespace parquet_v2
} // namespace duckdb

using namespace duckdb::parquet_v2; // NOLINT
namespace cxx = duckdb::cxx;

DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();

	RegisterMetadataFunctions(extension, factory);
	RegisterCompressionFunctions(extension, factory);
	RegisterParquetScan(extension, factory);
	RegisterParquetCopy(extension, factory);

	auto parquet_key = PragmaFunction::Create(factory);
	parquet_key.SetName("add_parquet_key").SetExecCallback(AddParquetKey);
	auto signature = parquet_key.GetSignature();
	auto varchar = factory.CreateType(cxx::LogicalTypeId::VARCHAR);
	signature.AddParameter("key_name", varchar, cxx::FunctionParameterKind::POSITIONAL_ONLY);
	signature.AddParameter("key", varchar, cxx::FunctionParameterKind::POSITIONAL_ONLY);
	extension.Register(parquet_key);

	// the type of variant_to_parquet_variant
	auto parquet_variant = cxx::CustomType::Create(factory);
	parquet_variant.SetName("PARQUET_VARIANT").SetBaseType(factory.ParseType("STRUCT(metadata BLOB, \"value\" BLOB)"));
	extension.Register(parquet_variant);

	auto replacement = ReplacementScan::Create(factory);
	replacement.SetCallback(ParquetScanReplacement);
	extension.Register(replacement);

	RegisterSettings(extension, factory);
}
