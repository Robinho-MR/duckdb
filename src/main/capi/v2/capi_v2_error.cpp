#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_error_info_get_text(duckdb_v2_error_info_handle info, const char **out_text,
                                              idx_t *out_text_length) {
	if (!info || !out_text || !out_text_length) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	const auto *ei = Convert(info);
	SetStringOut(out_text, out_text_length, ei->message);
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_get_raw_text(duckdb_v2_error_info_handle info, const char **out_raw_text,
                                                  idx_t *out_raw_text_length) {
	if (!info || !out_raw_text || !out_raw_text_length) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	const auto *ei = Convert(info);
	SetStringOut(out_raw_text, out_raw_text_length,
	             ei->raw_message ? std::string_view(ei->raw_message.value()) : std::string_view());
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_set_text(duckdb_v2_error_info_handle info, const char *text, idx_t text_length) {
	if (!info) {
		return DUCKDB_V2_ERROR_NONE;
	}
	if (IsNullArgument(text, text_length)) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	auto *ei = Convert(info);
	ei->message = Convert(text, text_length);
	ei->raw_message.reset(); // Directly-set message has no raw body.
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_get_code(duckdb_v2_error_info_handle info, DUCKDB_V2_ERROR *out_code) {
	if (!info || !out_code) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	const auto *ei = Convert(info);
	*out_code = ei->code;
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_set_code(duckdb_v2_error_info_handle info, DUCKDB_V2_ERROR code) {
	if (!info) {
		return DUCKDB_V2_ERROR_NONE;
	}
	const auto ei = Convert(info);
	ei->code = code;
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_get_extra_info_count(duckdb_v2_error_info_handle info, idx_t *out_count) {
	if (!info || !out_count) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	*out_count = Convert(info)->extra_info.size();
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_get_extra_info_at(duckdb_v2_error_info_handle info, idx_t index,
                                                       const char **out_key, idx_t *out_key_length,
                                                       const char **out_value, idx_t *out_value_length) {
	if (!info || !out_key || !out_key_length || !out_value || !out_value_length) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	const auto &extra_info = Convert(info)->extra_info;
	if (index >= extra_info.size()) {
		return DUCKDB_V2_ERROR_INPUT_OUT_OF_RANGE;
	}
	auto entry = extra_info.begin();
	std::advance(entry, index);
	SetStringOut(out_key, out_key_length, entry->first);
	SetStringOut(out_value, out_value_length, entry->second);
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_set_extra_info(duckdb_v2_error_info_handle info, const char *key, idx_t key_length,
                                                    const char *value, idx_t value_length) {
	if (!info) {
		return DUCKDB_V2_ERROR_NONE;
	}
	if (IsNullArgument(key, key_length) || IsNullArgument(value, value_length)) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	try {
		Convert(info)->extra_info[duckdb::string(Convert(key, key_length))] =
		    duckdb::string(Convert(value, value_length));
	} catch (const std::bad_alloc &) {
		return DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY;
	}
	return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR duckdb_v2_error_info_destroy(duckdb_v2_error_info_handle *info) {
	if (info && *info) {
		delete Convert(*info);
		*info = nullptr;
	}
	return DUCKDB_V2_ERROR_NONE;
}
