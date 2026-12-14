// json_extract, json_extract_path, json_extract_string,
// json_extract_path_text and the ->> operator

#include "json_executors.hpp"

namespace duckdb {
namespace json {

static inline std::optional<string_view> ExtractFromVal(yyjson_val *val, yyjson_alc *alc) {
	return JSONCommon::WriteVal<yyjson_val>(val, alc);
}

static inline std::optional<string_view> ExtractStringFromVal(yyjson_val *val, yyjson_alc *alc) {
	switch (yyjson_get_tag(val)) {
	case YYJSON_TYPE_NULL | YYJSON_SUBTYPE_NONE:
		return std::nullopt;
	case YYJSON_TYPE_STR | YYJSON_SUBTYPE_NOESC:
	case YYJSON_TYPE_STR | YYJSON_SUBTYPE_NONE:
		return string_view(unsafe_yyjson_get_str(val), unsafe_yyjson_get_len(val));
	default:
		return JSONCommon::WriteVal<yyjson_val>(val, alc);
	}
}

static void ExtractFunction(ScalarFunction::ExecInput &input) {
	JSONExecutors::BinaryExecute<string_view>(input, ExtractFromVal);
}

static void ExtractManyFunction(ScalarFunction::ExecInput &input) {
	JSONExecutors::ExecuteMany<string_view>(input, ExtractFromVal);
}

static void ExtractStringFunction(ScalarFunction::ExecInput &input) {
	JSONExecutors::BinaryExecute<string_view>(input, ExtractStringFromVal);
}

static void ExtractStringManyFunction(ScalarFunction::ExecInput &input) {
	JSONExecutors::ExecuteMany<string_view>(input, ExtractStringFromVal);
}

//! json['key']: the key is an object key, or an array index if it parses as one. Never a path.
static void SubscriptFunction(ScalarFunction::ExecInput &input) {
	auto &lstate = JSONFunctionLocalState::ResetAndGet(input);
	auto alc = lstate.json_allocator.GetYYAlc();
	const auto count = input.GetRowCount();

	auto result = input.GetResult();
	ValueView<varchar_t> inputs(input.GetArg(0));
	ValueView<varchar_t> keys(input.GetArg(1));
	ResultWriter<string_view> writer(result, count);
	for (idx_t i = 0; i < count; i++) {
		if (!inputs.IsValid(i) || !keys.IsValid(i)) {
			writer.Write(std::nullopt);
			continue;
		}
		auto root = JSONCommon::ReadDocument(inputs.Get(i), JSONCommon::READ_FLAG, alc)->root;
		const auto key = keys.Get(i);
		yyjson_val *value = nullptr;
		if (yyjson_is_obj(root)) {
			value = yyjson_obj_getn(root, key.data(), key.size());
		} else if (yyjson_is_arr(root) && key.size() > 0 && key.size() <= 10) {
			uint64_t index = 0;
			bool is_index = true;
			for (const auto c : key.view()) {
				if (c < '0' || c > '9') {
					is_index = false;
					break;
				}
				index = index * 10 + static_cast<uint64_t>(c - '0');
			}
			if (is_index && index <= UINT32_MAX) {
				value = yyjson_arr_get(root, static_cast<size_t>(index));
			}
		}
		writer.Write(value ? ExtractFromVal(value, alc) : std::nullopt);
	}
	writer.Finish();
}

void RegisterJSONExtract(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();
	{
		auto function = ScalarFunction::Create(factory);
		function.SetName("__internal_json_subscript");
		function.WithSignature([&](cxx::FunctionSignature &sig) {
			sig.AddParameter("json", JSONType(factory));
			sig.AddParameter("key", factory.CreateType(LogicalTypeId::VARCHAR));
			sig.SetReturnType(JSONType(factory));
		});
		function.SetExecCallback(SubscriptFunction);
		function.SetInitCallback(JSONFunctionLocalState::Init);
		function.SetFallibility(FunctionFallibility::FALLIBLE);
		extension.Register(function);
	}
	RegisterJSONReadFunctions(extension, context, {"json_extract", "json_extract_path"}, JSONType(factory), nullptr,
	                          ExtractFunction, ExtractManyFunction, true, true);
	RegisterJSONReadFunctions(extension, context, {"json_extract_string", "json_extract_path_text", "->>"},
	                          factory.CreateType(LogicalTypeId::VARCHAR), nullptr, ExtractStringFunction,
	                          ExtractStringManyFunction, true, true);
}

} // namespace json
} // namespace duckdb
