#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include "duckdb/common/file_lookup_info.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/http/http_util.hpp"

namespace duckdb::capiv2 {

//! Runs a client callback, rethrowing the error it reports as the matching exception.
template <class FUNC>
static void InvokeHTTPClientCallback(FUNC &&func) {
	CV2ErrorInfo info;
	auto handle = Convert(&info);
	func(&handle);
	if (info.HasError()) {
		info.ThrowAsException();
	}
}

//! The context a client callback receives: the client's, used while the engine works for it. A call through it uses
//! the active transaction, or runs in one of its own.
class CV2HTTPClientContext final : public CV2Context {
public:
	explicit CV2HTTPClientContext(ClientContext &context) : CV2Context(context) {
	}

	void WithContext(const std::function<void(ClientContext &)> &fn) override {
		auto &transaction = client->transaction;
		if (transaction.HasActiveTransaction() || !transaction.IsAutoCommit()) {
			fn(*client);
			return;
		}
		if (transaction.IsEnding()) {
			throw TransactionException("No transaction is active while a transaction ends, and none can begin to "
			                           "serve a call through the context of an HTTP client callback");
		}
		transaction.BeginTransaction();
		try {
			fn(*client);
		} catch (std::exception &ex) {
			ErrorData error(ex);
			transaction.Rollback(error);
			throw;
		}
		transaction.Commit();
	}
};

struct CV2HTTPClientCallbacks {
	duckdb_v2_http_client_params_callback_fn params = nullptr;
	duckdb_v2_http_client_request_callback_fn request = nullptr;
};

//! What the engine's HTTP layer needs of a registered client.
struct CV2HTTPClientInfo {
	string name;
	CV2HTTPClientCallbacks callbacks;
	shared_ptr<CV2UserData> user_data;

	void *GetUserData() const {
		return user_data ? user_data->GetData() : nullptr;
	}
};

//! The parameters of the requests sent through a registered client: the client they are sent for, if any.
struct CV2HTTPParams final : public HTTPParams {
	explicit CV2HTTPParams(HTTPUtil &http_util) : HTTPParams(http_util) {
	}

	weak_ptr<ClientContext> client;
};

static auto Convert(duckdb_v2_http_client_params_handle params) -> CV2HTTPParams * {
	return reinterpret_cast<CV2HTTPParams *>(params);
}
static auto Convert(CV2HTTPParams *params) -> duckdb_v2_http_client_params_handle {
	return reinterpret_cast<duckdb_v2_http_client_params_handle>(params);
}

//! One attempt of a request, as the request callback reads it.
struct CV2HTTPClientRequest {
	explicit CV2HTTPClientRequest(BaseRequest &request) : request(request) {
		for (auto &header : request.headers) {
			headers.emplace_back(header.first, header.second);
		}
		switch (request.type) {
		case RequestType::POST_REQUEST: {
			auto &post = request.Cast<PostRequestInfo>();
			body = post.buffer_in;
			body_length = post.buffer_in_len;
			break;
		}
		case RequestType::PUT_REQUEST: {
			auto &put = request.Cast<PutRequestInfo>();
			body = put.buffer_in;
			body_length = put.buffer_in_len;
			content_type = put.content_type;
			break;
		}
		case RequestType::PATCH_REQUEST: {
			auto &patch = request.Cast<PatchRequestInfo>();
			body = patch.buffer_in;
			body_length = patch.buffer_in_len;
			content_type = patch.content_type;
			break;
		}
		default:
			break;
		}
	}

	BaseRequest &request;
	vector<pair<string, string>> headers;
	const_data_ptr_t body = nullptr;
	idx_t body_length = 0;
	string content_type;
};

static auto Convert(duckdb_v2_http_client_request_handle request) -> CV2HTTPClientRequest * {
	return reinterpret_cast<CV2HTTPClientRequest *>(request);
}
static auto Convert(CV2HTTPClientRequest *request) -> duckdb_v2_http_client_request_handle {
	return reinterpret_cast<duckdb_v2_http_client_request_handle>(request);
}

//! The response of one attempt, as the request callback fills it. The body of a GET that its caller reads as a stream
//! goes to the caller's handlers as it arrives.
struct CV2HTTPClientResponse {
	explicit CV2HTTPClientResponse(BaseRequest &request)
	    : request(request), response(make_uniq<HTTPResponse>(HTTPStatusCode::INVALID)) {
		if (request.type == RequestType::GET_REQUEST) {
			auto &get = request.Cast<GetRequestInfo>();
			if (get.response_handler || get.content_handler) {
				stream = &get;
			}
		}
	}

	//! Shows the caller the status and headers, once, before the first piece of the body.
	void Start() {
		if (started) {
			return;
		}
		started = true;
		if (stream && stream->response_handler && !stream->response_handler(*response)) {
			canceled = true;
		}
	}

	bool Write(const_data_ptr_t data, idx_t length) {
		if (failed) {
			throw InvalidInputException("The body of a response that reported an error cannot be written");
		}
		if (!has_status) {
			throw InvalidInputException("The status of a response must be set before its body is written");
		}
		Start();
		if (canceled) {
			return false;
		}
		request.bytes_received += length;
		if (stream && stream->content_handler) {
			if (!stream->content_handler(data, length)) {
				canceled = true;
				return false;
			}
			return true;
		}
		response->body.append(const_char_ptr_cast(data), length);
		return true;
	}

	//! The response the engine continues with, once the callback returned.
	unique_ptr<HTTPResponse> Finish(const string &client_name) {
		if (failed) {
			return std::move(response);
		}
		if (!has_status) {
			throw InvalidInputException("The HTTP client '%s' reported neither a response nor an error for '%s'",
			                            client_name, request.url);
		}
		Start();
		if (canceled) {
			// as the built-in client reports a transfer its caller stopped
			response->request_error = HTTPRequestError(HTTPRequestErrorType::UNKNOWN, "Canceled");
		}
		if (request.type == RequestType::POST_REQUEST) {
			request.Cast<PostRequestInfo>().buffer_out = response->body;
		}
		return std::move(response);
	}

	BaseRequest &request;
	unique_ptr<HTTPResponse> response;
	optional_ptr<GetRequestInfo> stream;
	bool has_status = false;
	bool failed = false;
	bool started = false;
	bool canceled = false;
};

static auto Convert(duckdb_v2_http_client_response_handle response) -> CV2HTTPClientResponse * {
	return reinterpret_cast<CV2HTTPClientResponse *>(response);
}
static auto Convert(CV2HTTPClientResponse *response) -> duckdb_v2_http_client_response_handle {
	return reinterpret_cast<duckdb_v2_http_client_response_handle>(response);
}

//! Sends each attempt through the request callback of the client.
class CV2HTTPClient final : public HTTPClient {
public:
	CV2HTTPClient(shared_ptr<const CV2HTTPClientInfo> info, const string &proto_host_port)
	    : HTTPClient(proto_host_port), info(std::move(info)) {
	}

	void Initialize(HTTPParams &) override {
	}

	unique_ptr<HTTPResponse> Get(GetRequestInfo &request) override {
		return Send(request);
	}
	unique_ptr<HTTPResponse> Put(PutRequestInfo &request) override {
		return Send(request);
	}
	unique_ptr<HTTPResponse> Head(HeadRequestInfo &request) override {
		return Send(request);
	}
	unique_ptr<HTTPResponse> Delete(DeleteRequestInfo &request) override {
		return Send(request);
	}
	unique_ptr<HTTPResponse> Post(PostRequestInfo &request) override {
		return Send(request);
	}
	unique_ptr<HTTPResponse> Options(OptionsRequestInfo &request) override {
		return Send(request);
	}
	unique_ptr<HTTPResponse> Patch(PatchRequestInfo &request) override {
		return Send(request);
	}

private:
	unique_ptr<HTTPResponse> Send(BaseRequest &request) {
		shared_ptr<ClientContext> client;
		auto params = dynamic_cast<CV2HTTPParams *>(&request.params);
		if (params) {
			client = params->client.lock();
		}
		unique_ptr<CV2HTTPClientContext> context;
		if (client) {
			context = make_uniq<CV2HTTPClientContext>(*client);
		}
		CV2HTTPClientRequest attempt(request);
		CV2HTTPClientResponse response(request);
		request.bytes_received = 0;
		InvokeHTTPClientCallback([&](duckdb_v2_error_info_handle *err) {
			info->callbacks.request(info->GetUserData(), context ? Convert(context.get()) : nullptr, Convert(&attempt),
			                        Convert(&response), err);
		});
		return response.Finish(info->name);
	}

private:
	shared_ptr<const CV2HTTPClientInfo> info;
};

//! The engine's HTTP layer, sending through a registered client.
class CV2HTTPUtil final : public HTTPUtil {
public:
	explicit CV2HTTPUtil(shared_ptr<const CV2HTTPClientInfo> info) : info(std::move(info)) {
	}

	string GetName() const override {
		return info->name;
	}

	using HTTPUtil::InitializeParameters;
	unique_ptr<HTTPParams> InitializeParameters(Context &context, optional_ptr<FileLookupInfo> lookup) override {
		auto result = make_uniq<CV2HTTPParams>(*this);
		result->Initialize(context);
		auto client = context.TryGetClientContext();
		if (client) {
			result->client = client->shared_from_this();
		}
		if (info->callbacks.params) {
			unique_ptr<CV2HTTPClientContext> callback_context;
			if (client) {
				callback_context = make_uniq<CV2HTTPClientContext>(*client);
			}
			auto url = lookup ? lookup->file.path : string();
			InvokeHTTPClientCallback([&](duckdb_v2_error_info_handle *err) {
				info->callbacks.params(info->GetUserData(),
				                       callback_context ? Convert(callback_context.get()) : nullptr, url.c_str(),
				                       url.size(), Convert(result.get()), err);
			});
		}
		unique_ptr<HTTPParams> owned = std::move(result);
		return owned;
	}

	unique_ptr<HTTPClient> InitializeClient(HTTPParams &, const string &proto_host_port) override {
		return make_uniq<CV2HTTPClient>(info, proto_host_port);
	}

private:
	shared_ptr<const CV2HTTPClientInfo> info;
};

//! An HTTP client being built through the C API.
class CV2HTTPClientBuilder {
public:
	CV2HTTPClientBuilder(DatabaseInstance &db, string name) : db(db) {
		info.name = std::move(name);
	}

	void Register(DatabaseInstance &target) {
		CheckRegistrationTarget(db, target, "HTTP client");
		if (!info.callbacks.request) {
			throw InvalidInputException("The request callback must be set for the HTTP client.");
		}
		DBConfig::GetConfig(target).SetHTTPUtil(make_shared_ptr<CV2HTTPUtil>(make_shared_ptr<CV2HTTPClientInfo>(info)));
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	CV2HTTPClientInfo info;
};

static auto Convert(duckdb_v2_http_client_handle client) -> CV2HTTPClientBuilder * {
	return reinterpret_cast<CV2HTTPClientBuilder *>(client);
}
static auto Convert(CV2HTTPClientBuilder *client) -> duckdb_v2_http_client_handle {
	return reinterpret_cast<duckdb_v2_http_client_handle>(client);
}

static DUCKDB_V2_HTTP_METHOD ConvertMethod(RequestType type) {
	switch (type) {
	case RequestType::GET_REQUEST:
		return DUCKDB_V2_HTTP_METHOD_GET;
	case RequestType::POST_REQUEST:
		return DUCKDB_V2_HTTP_METHOD_POST;
	case RequestType::PUT_REQUEST:
		return DUCKDB_V2_HTTP_METHOD_PUT;
	case RequestType::HEAD_REQUEST:
		return DUCKDB_V2_HTTP_METHOD_HEAD;
	case RequestType::DELETE_REQUEST:
		return DUCKDB_V2_HTTP_METHOD_DELETE;
	case RequestType::OPTIONS_REQUEST:
		return DUCKDB_V2_HTTP_METHOD_OPTIONS;
	case RequestType::PATCH_REQUEST:
		return DUCKDB_V2_HTTP_METHOD_PATCH;
	default:
		throw InternalException("Unknown HTTP request type");
	}
}

static HTTPRequestErrorType ConvertRequestError(DUCKDB_V2_HTTP_REQUEST_ERROR error) {
	switch (error) {
	case DUCKDB_V2_HTTP_REQUEST_ERROR_UNKNOWN:
		return HTTPRequestErrorType::UNKNOWN;
	case DUCKDB_V2_HTTP_REQUEST_ERROR_TIMEOUT:
		return HTTPRequestErrorType::TIMEOUT;
	case DUCKDB_V2_HTTP_REQUEST_ERROR_CONNECT:
		return HTTPRequestErrorType::CONNECT;
	case DUCKDB_V2_HTTP_REQUEST_ERROR_TLS:
		return HTTPRequestErrorType::TLS;
	case DUCKDB_V2_HTTP_REQUEST_ERROR_TRANSPORT:
		return HTTPRequestErrorType::TRANSPORT;
	default:
		throw InvalidInputException("Unknown HTTP request error.");
	}
}

static DatabaseInstance &GetHTTPClientInstance(duckdb_v2_instance_handle instance) {
	return *Convert(instance)->GetDatabase().instance;
}

//! Checks a pointer and length pair that may be empty.
static bool IsValidHTTPBuffer(const void *data, idx_t length) {
	return data || length == 0;
}

static string HTTPClientText(const void *data, idx_t length) {
	return length ? string(static_cast<const char *>(data), length) : string();
}

} // namespace duckdb::capiv2

using namespace duckdb::capiv2;

//----------------------------------------------------------------------------------------------------------------------
// Building a client
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR duckdb_v2_http_client_create(duckdb_v2_factory_handle factory, const char *name, idx_t name_length,
                                             duckdb_v2_http_client_handle *client, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(client);
	*client = nullptr;
	return WithErrorHandler(err, [&]() {
		if (name_length == 0) {
			throw duckdb::InvalidInputException("An HTTP client needs a name.");
		}
		auto result = duckdb::make_uniq<CV2HTTPClientBuilder>(Convert(factory)->GetDatabase(),
		                                                      duckdb::string(Convert(name, name_length)));
		*client = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_client_set_user_data(duckdb_v2_http_client_handle client, duckdb_v2_opaque *data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(client);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(client)->info.user_data = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_client_set_params_callback(duckdb_v2_http_client_handle client,
                                                          duckdb_v2_http_client_params_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(client);
	DUCKDB_CHECK_ARG(callback);
	return WithErrorHandler(err, [&]() { Convert(client)->info.callbacks.params = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_set_request_callback(duckdb_v2_http_client_handle client,
                                                           duckdb_v2_http_client_request_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(client);
	DUCKDB_CHECK_ARG(callback);
	return WithErrorHandler(err, [&]() { Convert(client)->info.callbacks.request = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_instance_register_http_client(duckdb_v2_instance_handle instance,
                                                        duckdb_v2_http_client_handle client,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(instance);
	DUCKDB_CHECK_ARG(client);
	return WithErrorHandler(err, [&]() { Convert(client)->Register(GetHTTPClientInstance(instance)); });
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_http_client(duckdb_v2_extension_handle extension,
                                                         duckdb_v2_http_client_handle client,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(client);
	return WithErrorHandler(err,
	                        [&]() { Convert(client)->Register(GetExtensionLoader(extension).GetDatabaseInstance()); });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_destroy(duckdb_v2_http_client_handle *client) {
	return WithErrorHandler(nullptr, [&]() {
		if (!client) {
			return;
		}
		if (*client) {
			delete Convert(*client);
			*client = nullptr;
		}
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Parameters
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR duckdb_v2_http_client_params_set_retries(duckdb_v2_http_client_params_handle params, uint64_t retries,
                                                         uint64_t wait_ms, float backoff,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(params);
	return WithErrorHandler(err, [&]() {
		if (!(backoff >= 1)) {
			throw duckdb::InvalidInputException("The retry backoff must be at least 1, got %f.", backoff);
		}
		auto &self = *Convert(params);
		self.retries = retries;
		self.retry_wait_ms = wait_ms;
		self.retry_backoff = backoff;
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_client_params_set_keep_alive(duckdb_v2_http_client_params_handle params, bool keep_alive,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(params);
	return WithErrorHandler(err, [&]() { Convert(params)->keep_alive = keep_alive; });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_params_set_verify_certificate(duckdb_v2_http_client_params_handle params,
                                                                    bool verify, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(params);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(params);
		self.override_verify_ssl = true;
		self.verify_ssl = verify;
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Request
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_method(duckdb_v2_http_client_request_handle request,
                                                         DUCKDB_V2_HTTP_METHOD *method,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(method);
	return WithErrorHandler(err, [&]() { *method = ConvertMethod(Convert(request)->request.type); });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_url(duckdb_v2_http_client_request_handle request, const char **url,
                                                      idx_t *url_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(url);
	DUCKDB_CHECK_ARG(url_length);
	return WithErrorHandler(err, [&]() {
		auto &text = Convert(request)->request.url;
		*url = text.c_str();
		*url_length = text.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_header_count(duckdb_v2_http_client_request_handle request,
                                                               idx_t *count, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(request)->headers.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_header(duckdb_v2_http_client_request_handle request, idx_t index,
                                                         const char **name, idx_t *name_length, const char **value,
                                                         idx_t *value_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	DUCKDB_CHECK_ARG(value);
	DUCKDB_CHECK_ARG(value_length);
	return WithErrorHandler(err, [&]() {
		auto &headers = Convert(request)->headers;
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

DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_body(duckdb_v2_http_client_request_handle request, const void **data,
                                                       idx_t *data_length, const char **content_type,
                                                       idx_t *content_type_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(data);
	DUCKDB_CHECK_ARG(data_length);
	DUCKDB_CHECK_ARG(content_type);
	DUCKDB_CHECK_ARG(content_type_length);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(request);
		*data = self.body ? static_cast<const void *>(self.body) : static_cast<const void *>("");
		*data_length = self.body_length;
		*content_type = self.content_type.c_str();
		*content_type_length = self.content_type.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_follow_location(duckdb_v2_http_client_request_handle request,
                                                                  bool *follow, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(follow);
	return WithErrorHandler(err, [&]() { *follow = Convert(request)->request.params.follow_location; });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_keep_alive(duckdb_v2_http_client_request_handle request,
                                                             bool *keep_alive, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(keep_alive);
	return WithErrorHandler(err, [&]() { *keep_alive = Convert(request)->request.params.keep_alive; });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_request_get_verify_certificate(duckdb_v2_http_client_request_handle request,
                                                                     bool *decided, bool *verify,
                                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(request);
	DUCKDB_CHECK_ARG(decided);
	DUCKDB_CHECK_ARG(verify);
	return WithErrorHandler(err, [&]() {
		auto &params = Convert(request)->request.params;
		*decided = params.override_verify_ssl;
		*verify = params.override_verify_ssl && params.verify_ssl;
	});
}

//----------------------------------------------------------------------------------------------------------------------
// Response
//----------------------------------------------------------------------------------------------------------------------
DUCKDB_V2_ERROR duckdb_v2_http_client_response_set_status(duckdb_v2_http_client_response_handle response,
                                                          int32_t status, const char *reason, idx_t reason_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	if (!IsValidHTTPBuffer(reason, reason_length)) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(response);
		if (status < 100 || status > 599) {
			throw duckdb::InvalidInputException("HTTP status %d is out of the range [100, 599].", status);
		}
		if (self.started) {
			throw duckdb::InvalidInputException("The status of a response cannot change once its body is written");
		}
		self.failed = false;
		self.has_status = true;
		self.response->status = duckdb::HTTPUtil::ToStatusCode(status);
		self.response->reason = HTTPClientText(reason, reason_length);
		self.response->request_error = duckdb::HTTPRequestError();
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_client_response_add_header(duckdb_v2_http_client_response_handle response,
                                                          const char *name, idx_t name_length, const char *value,
                                                          idx_t value_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	if (!IsValidHTTPBuffer(name, name_length) || !IsValidHTTPBuffer(value, value_length)) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(response);
		if (self.started) {
			throw duckdb::InvalidInputException("The headers of a response cannot change once its body is written");
		}
		self.response->headers.Append(HTTPClientText(name, name_length), HTTPClientText(value, value_length));
	});
}

DUCKDB_V2_ERROR duckdb_v2_http_client_response_write_body(duckdb_v2_http_client_response_handle response,
                                                          const void *data, idx_t data_length, bool *accepted,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	DUCKDB_CHECK_ARG(accepted);
	if (!IsValidHTTPBuffer(data, data_length)) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	return WithErrorHandler(
	    err, [&]() { *accepted = Convert(response)->Write(static_cast<duckdb::const_data_ptr_t>(data), data_length); });
}

DUCKDB_V2_ERROR duckdb_v2_http_client_response_set_error(duckdb_v2_http_client_response_handle response,
                                                         DUCKDB_V2_HTTP_REQUEST_ERROR error, const char *message,
                                                         idx_t message_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(response);
	if (!IsValidHTTPBuffer(message, message_length)) {
		return DUCKDB_V2_ERROR_INPUT_INVALID;
	}
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(response);
		auto type = ConvertRequestError(error);
		self.response = duckdb::make_uniq<duckdb::HTTPResponse>(duckdb::HTTPStatusCode::INVALID);
		self.response->request_error = duckdb::HTTPRequestError(type, HTTPClientText(message, message_length));
		self.failed = true;
		self.has_status = false;
	});
}
