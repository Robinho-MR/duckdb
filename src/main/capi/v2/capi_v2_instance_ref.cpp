#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/http/http_transport_manager.hpp"
#include "duckdb/main/http/http_util.hpp"

namespace duckdb::capiv2 {

//! A weak reference to a database instance.
struct CV2InstanceRef {
	weak_ptr<DatabaseInstance> db;
	//! Identifies the instance, also once it is closed; never dereferenced
	const DatabaseInstance *identity = nullptr;

	shared_ptr<DatabaseInstance> Lock() const {
		auto result = db.lock();
		if (!result) {
			throw InvalidConfigurationException("The DuckDB instance this reference was taken from has been closed");
		}
		return result;
	}
};

static auto Convert(duckdb_v2_instance_ref_handle ref) -> CV2InstanceRef * {
	return reinterpret_cast<CV2InstanceRef *>(ref);
}
static auto Convert(CV2InstanceRef *ref) -> duckdb_v2_instance_ref_handle {
	return reinterpret_cast<duckdb_v2_instance_ref_handle>(ref);
}

struct CV2HttpRequest {
	RequestType type;
	string url;
	vector<pair<string, string>> headers;
	string body;
	string content_type;
	//! 0 keeps the timeout of the settings
	uint64_t timeout_ms = 0;
	optional_idx retries;
	bool follow_redirects = true;
	//! 0 keeps every byte of the body
	uint64_t max_response_size = 0;
};

static auto Convert(duckdb_v2_http_request_handle request) -> CV2HttpRequest * {
	return reinterpret_cast<CV2HttpRequest *>(request);
}
static auto Convert(CV2HttpRequest *request) -> duckdb_v2_http_request_handle {
	return reinterpret_cast<duckdb_v2_http_request_handle>(request);
}

struct CV2HttpResponse {
	int32_t status = 0;
	string error;
	vector<pair<string, string>> headers;
	string body;
	bool body_truncated = false;
};

static auto Convert(duckdb_v2_http_response_handle response) -> CV2HttpResponse * {
	return reinterpret_cast<CV2HttpResponse *>(response);
}
static auto Convert(CV2HttpResponse *response) -> duckdb_v2_http_response_handle {
	return reinterpret_cast<duckdb_v2_http_response_handle>(response);
}

static RequestType ConvertMethod(DUCKDB_V2_HTTP_METHOD method) {
	switch (method) {
	case DUCKDB_V2_HTTP_METHOD_GET:
		return RequestType::GET_REQUEST;
	case DUCKDB_V2_HTTP_METHOD_POST:
		return RequestType::POST_REQUEST;
	case DUCKDB_V2_HTTP_METHOD_PUT:
		return RequestType::PUT_REQUEST;
	case DUCKDB_V2_HTTP_METHOD_HEAD:
		return RequestType::HEAD_REQUEST;
	case DUCKDB_V2_HTTP_METHOD_DELETE:
		return RequestType::DELETE_REQUEST;
	case DUCKDB_V2_HTTP_METHOD_OPTIONS:
		return RequestType::OPTIONS_REQUEST;
	default:
		throw InvalidInputException("Unknown HTTP method.");
	}
}

//! Sends a request with the HTTP settings of the context when there is one, else with the global ones
static unique_ptr<CV2HttpResponse> SendRequest(DatabaseInstance &db, optional_ptr<ClientContext> context,
                                               const CV2HttpRequest &request) {
	// a transport-manager session leases pooled clients, so requests share connections with the rest of DuckDB
	auto &transport_manager = db.config.GetHTTPTransportManager();
	auto session = context ? transport_manager.CreateSession(*context, request.url)
	                       : transport_manager.CreateSession(db, request.url);
	auto &params = session.Parameters();
	if (!params.logger) {
		params.logger = db.GetLogManager().GlobalLoggerReference();
	}
	if (request.timeout_ms > 0) {
		params.timeout = request.timeout_ms / 1000;
		params.timeout_usec = (request.timeout_ms % 1000) * 1000;
	}
	if (request.retries.IsValid()) {
		params.retries = request.retries.GetIndex();
	}
	params.follow_location = request.follow_redirects;
	const auto max_size = request.max_response_size;
	HTTPHeaders headers(db);
	for (auto &header : request.headers) {
		headers.Set(header.first, header.second);
	}

	unique_ptr<HTTPResponse> response;
	string response_body;
	bool truncated = false;
	//! The status and headers of the response a GET received, for a transfer stopped at the cap or broken off
	unique_ptr<HTTPResponse> stopped_response;
	// The budget core's retry loop would make, bound here so that an attempt can be told from the one before it: a
	// retry is admitted before it is sent, so the count of admitted sends grows with every new attempt
	HTTPRetryBudget retry_budget(params);
	auto attempt_number = [&]() {
		return retry_budget.RetriesUsed() + retry_budget.Corrections();
	};
	//! The attempt `stopped_response` comes from
	idx_t stopped_attempt = 0;
	auto body = const_data_ptr_cast(request.body.c_str());
	switch (request.type) {
	case RequestType::GET_REQUEST: {
		GetRequestInfo info(
		    request.url, headers, params,
		    [&](const HTTPResponse &received) {
			    if (truncated) {
				    // a retry after the stop: keep the body cut before, do not receive it again
				    return false;
			    }
			    response_body.clear();
			    stopped_attempt = attempt_number();
			    stopped_response = make_uniq<HTTPResponse>(received.status);
			    stopped_response->headers = received.headers;
			    stopped_response->reason = received.reason;
			    return true;
		    },
		    [&](const_data_ptr_t data, idx_t len) {
			    if (max_size > 0 && response_body.size() + len > max_size) {
				    response_body.append(const_char_ptr_cast(data), max_size - response_body.size());
				    truncated = true;
				    return false;
			    }
			    response_body.append(const_char_ptr_cast(data), len);
			    return true;
		    });
		info.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		info.retry_budget = retry_budget;
		response = session.Request(info);
		break;
	}
	case RequestType::POST_REQUEST: {
		PostRequestInfo info(request.url, headers, params, body, request.body.size());
		info.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		response = session.Request(info);
		response_body = std::move(info.buffer_out);
		break;
	}
	case RequestType::PUT_REQUEST: {
		PutRequestInfo info(request.url, headers, params, body, request.body.size(), request.content_type);
		info.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		response = session.Request(info);
		break;
	}
	case RequestType::HEAD_REQUEST: {
		HeadRequestInfo info(request.url, headers, params);
		info.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		response = session.Request(info);
		break;
	}
	case RequestType::DELETE_REQUEST: {
		DeleteRequestInfo info(request.url, headers, params);
		info.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		response = session.Request(info);
		break;
	}
	default: {
		OptionsRequestInfo info(request.url, headers, params);
		info.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		response = session.Request(info);
		break;
	}
	}

	auto result = make_uniq<CV2HttpResponse>();
	if (truncated && stopped_response) {
		// a stop at the cap is not a failure, whatever the transport reports for the stopped transfer
		response = std::move(stopped_response);
	}
	if (!response) {
		result->error = "No response received";
		return result;
	}
	if (response->status == HTTPStatusCode::INVALID) {
		result->error = response->GetError();
		if (!stopped_response || stopped_attempt != attempt_number()) {
			// no status in the last attempt: what an earlier attempt received does not describe it
			return result;
		}
		// the transfer broke off after the status: keep the status, headers and the part of the body that arrived
		response = std::move(stopped_response);
	} else if (response->HasRequestError()) {
		// a transport that reports the status of a transfer that broke off later
		result->error = response->GetError();
	}
	result->status = static_cast<int32_t>(response->status);
	for (auto &header : response->headers) {
		result->headers.emplace_back(header.first, header.second);
	}
	if (response_body.empty() && !truncated) {
		response_body = std::move(response->body);
	}
	if (max_size > 0 && response_body.size() > max_size) {
		response_body.resize(max_size);
		truncated = true;
	}
	result->body = std::move(response_body);
	result->body_truncated = truncated;
	return result;
}

} // namespace duckdb::capiv2

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_context_get_instance_ref(duckdb_v2_context_handle ctx, duckdb_v2_instance_ref_handle *ref,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ctx);
	DUCKDB_CHECK_ARG(ref);
	*ref = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &db = duckdb::DatabaseInstance::GetDatabase(Convert(ctx)->context);
		auto result = duckdb::make_uniq<CV2InstanceRef>();
		result->db = db.shared_from_this();
		result->identity = &db;
		*ref = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_copy(duckdb_v2_instance_ref_handle ref, duckdb_v2_instance_ref_handle *copy,
                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ref);
	DUCKDB_CHECK_ARG(copy);
	*copy = nullptr;
	return WithErrorHandler(err, [&]() { *copy = Convert(new CV2InstanceRef(*Convert(ref))); });
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_destroy(duckdb_v2_instance_ref_handle *ref) {
	return WithErrorHandler(nullptr, [&]() {
		if (!ref) {
			return;
		}
		if (*ref) {
			delete Convert(*ref);
			*ref = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_is_alive(duckdb_v2_instance_ref_handle ref, bool *alive,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ref);
	DUCKDB_CHECK_ARG(alive);
	return WithErrorHandler(err, [&]() { *alive = !Convert(ref)->db.expired(); });
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_is_same(duckdb_v2_instance_ref_handle ref, duckdb_v2_instance_ref_handle other,
                                               bool *same, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ref);
	DUCKDB_CHECK_ARG(other);
	DUCKDB_CHECK_ARG(same);
	return WithErrorHandler(err, [&]() { *same = Convert(ref)->identity == Convert(other)->identity; });
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_get_setting(duckdb_v2_instance_ref_handle ref, const char *name,
                                                   idx_t name_length, duckdb_v2_value_handle *value, bool *present,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ref);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto db = Convert(ref)->Lock();
		duckdb::Value result;
		*present = false;
		if (db->TryGetCurrentSetting(duckdb::Identifier(duckdb::string(Convert(name, name_length))), result) &&
		    !result.IsNull()) {
			*present = true;
			*value = Convert(new duckdb::Value(std::move(result)));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_try_autoload_extension(duckdb_v2_instance_ref_handle ref, const char *name,
                                                              idx_t name_length, bool *loaded,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ref);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(loaded);
	return WithErrorHandler(err, [&]() {
		auto db = Convert(ref)->Lock();
		*loaded = duckdb::ExtensionHelper::TryAutoLoadExtension(*db, duckdb::string(Convert(name, name_length)));
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_get_http_transport_name(duckdb_v2_instance_ref_handle ref, char *out_name,
                                                               idx_t out_capacity, idx_t *out_length,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ref);
	DUCKDB_CHECK_ARG(out_length);
	return WithErrorHandler(err, [&]() {
		auto db = Convert(ref)->Lock();
		FillCallerText(out_name, out_capacity, out_length, duckdb::HTTPUtil::Get(*db).GetName(),
		               "duckdb_v2_instance_ref_get_http_transport_name");
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_request_create(DUCKDB_V2_HTTP_METHOD method, const char *url, idx_t url_length,
                                              duckdb_v2_http_request_handle *request,
                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_STR_ARG(url, url_length);
	DUCKDB_CHECK_ARG(request);
	*request = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2HttpRequest>();
		result->type = ConvertMethod(method);
		result->url = duckdb::string(Convert(url, url_length));
		*request = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_request_set_header(duckdb_v2_http_request_handle request, const char *name,
                                                  idx_t name_length, const char *value, idx_t value_length,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	if (!value && value_length > 0) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	return WithErrorHandler(err, [&]() {
		auto &headers = Convert(request)->headers;
		auto key = duckdb::string(Convert(name, name_length));
		auto text = value_length ? duckdb::string(value, value_length) : duckdb::string();
		for (auto &header : headers) {
			if (duckdb::StringUtil::CIEquals(header.first, key)) {
				header.second = std::move(text);
				return;
			}
		}
		headers.emplace_back(std::move(key), std::move(text));
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_request_set_body(duckdb_v2_http_request_handle request, const void *data,
                                                idx_t data_length, const char *content_type, idx_t content_type_length,
                                                duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	if ((!data && data_length > 0) || (!content_type && content_type_length > 0)) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(request);
		self.body = data_length ? duckdb::string(static_cast<const char *>(data), data_length) : duckdb::string();
		self.content_type = content_type_length ? duckdb::string(content_type, content_type_length) : duckdb::string();
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_request_set_timeout(duckdb_v2_http_request_handle request, uint64_t timeout_ms,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	return WithErrorHandler(err, [&]() { Convert(request)->timeout_ms = timeout_ms; });
}

DUCKDB_V2_ERROR duckdb_v2_http_request_set_retries(duckdb_v2_http_request_handle request, uint64_t retries,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	return WithErrorHandler(err, [&]() { Convert(request)->retries = retries; });
}

DUCKDB_V2_ERROR duckdb_v2_http_request_set_follow_redirects(duckdb_v2_http_request_handle request, bool follow,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	return WithErrorHandler(err, [&]() { Convert(request)->follow_redirects = follow; });
}

DUCKDB_V2_ERROR duckdb_v2_http_request_set_max_response_size(duckdb_v2_http_request_handle request, uint64_t max_size,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	return WithErrorHandler(err, [&]() { Convert(request)->max_response_size = max_size; });
}

DUCKDB_V2_ERROR duckdb_v2_http_request_destroy(duckdb_v2_http_request_handle *request) {
	return WithErrorHandler(nullptr, [&]() {
		if (!request) {
			return;
		}
		if (*request) {
			delete Convert(*request);
			*request = nullptr;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_ref_http_request(duckdb_v2_instance_ref_handle ref,
                                                    duckdb_v2_http_request_handle request,
                                                    duckdb_v2_http_response_handle *response,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ref);
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(response);
	*response = nullptr;
	return WithErrorHandler(err, [&]() {
		auto db = Convert(ref)->Lock();
		*response = Convert(SendRequest(*db, nullptr, *Convert(request)).release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_context_http_request(duckdb_v2_context_handle ctx, duckdb_v2_http_request_handle request,
                                               duckdb_v2_http_response_handle *response,
                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ctx);
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(response);
	*response = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &context = Convert(ctx)->context;
		auto &db = duckdb::DatabaseInstance::GetDatabase(context);
		*response = Convert(SendRequest(db, &context, *Convert(request)).release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_response_get_status(duckdb_v2_http_response_handle response, int32_t *status,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	DUCKDB_CHECK_ARG(status);
	return WithErrorHandler(err, [&]() { *status = Convert(response)->status; });
}

DUCKDB_V2_ERROR duckdb_v2_http_response_get_error(duckdb_v2_http_response_handle response, const char **text,
                                                  idx_t *text_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	DUCKDB_CHECK_ARG(text);
	DUCKDB_CHECK_ARG(text_length);
	return WithErrorHandler(err, [&]() {
		auto &error = Convert(response)->error;
		*text = error.c_str();
		*text_length = error.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_response_get_header_count(duckdb_v2_http_response_handle response, idx_t *count,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(response)->headers.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_http_response_get_header(duckdb_v2_http_response_handle response, idx_t index,
                                                   const char **name, idx_t *name_length, const char **value,
                                                   idx_t *value_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	DUCKDB_CHECK_ARG(value);
	DUCKDB_CHECK_ARG(value_length);
	return WithErrorHandler(err, [&]() {
		auto &headers = Convert(response)->headers;
		if (index >= headers.size()) {
			throw duckdb::OutOfRangeException("Header index %llu is out of range for %llu headers.", index,
			                                  headers.size());
		}
		auto &header = headers[index];
		*name = header.first.c_str();
		*name_length = header.first.size();
		*value = header.second.c_str();
		*value_length = header.second.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_response_get_body(duckdb_v2_http_response_handle response, const void **data,
                                                 idx_t *data_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	DUCKDB_CHECK_ARG(data);
	DUCKDB_CHECK_ARG(data_length);
	return WithErrorHandler(err, [&]() {
		auto &body = Convert(response)->body;
		*data = body.data();
		*data_length = body.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_response_get_body_truncated(duckdb_v2_http_response_handle response, bool *truncated,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	DUCKDB_CHECK_ARG(truncated);
	return WithErrorHandler(err, [&]() { *truncated = Convert(response)->body_truncated; });
}

DUCKDB_V2_ERROR duckdb_v2_http_response_destroy(duckdb_v2_http_response_handle *response) {
	return WithErrorHandler(nullptr, [&]() {
		if (!response) {
			return;
		}
		if (*response) {
			delete Convert(*response);
			*response = nullptr;
		}
	});
}
