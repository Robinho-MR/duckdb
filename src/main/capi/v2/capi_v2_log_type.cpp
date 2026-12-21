#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb::capiv2 {

LogLevel ConvertLogLevel(DUCKDB_V2_LOG_LEVEL level);

class CV2LogType {
public:
	explicit CV2LogType(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and registers the log type on `target`, attributed to `extension_name` if non-empty.
	void Register(DatabaseInstance &target, const string &extension_name = string()) {
		CheckRegistrationTarget(db, target, "log type");
		if (name.empty()) {
			throw InvalidInputException("Log type name cannot be empty.");
		}
		auto log_type =
		    structured_type ? make_uniq<LogType>(name, level, *structured_type) : make_uniq<LogType>(name, level);
		log_type->extension_name = extension_name;
		target.GetLogManager().RegisterLogType(std::move(log_type));
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	string name;
	LogLevel level = LogLevel::LOG_INFO;
	//! The STRUCT type of the entries, if they are structured
	unique_ptr<LogicalType> structured_type;
};

static auto Convert(duckdb_v2_log_type_handle log_type) -> CV2LogType * {
	return reinterpret_cast<CV2LogType *>(log_type);
}
static auto Convert(CV2LogType *log_type) -> duckdb_v2_log_type_handle {
	return reinterpret_cast<duckdb_v2_log_type_handle>(log_type);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_log_type_create(duckdb_v2_factory_handle factory, duckdb_v2_log_type_handle *log_type,
                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(log_type);
	*log_type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2LogType>(Convert(factory)->GetDatabase());
		*log_type = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_log_type_set_name(duckdb_v2_log_type_handle log_type, const char *name, idx_t name_length,
                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(log_type);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() { Convert(log_type)->name = duckdb::string(name, name_length); });
}

DUCKDB_V2_ERROR duckdb_v2_log_type_set_level(duckdb_v2_log_type_handle log_type, DUCKDB_V2_LOG_LEVEL level,
                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(log_type);
	return WithErrorHandler(err, [&]() { Convert(log_type)->level = ConvertLogLevel(level); });
}

DUCKDB_V2_ERROR duckdb_v2_log_type_set_structured_type(duckdb_v2_log_type_handle log_type,
                                                       duckdb_v2_logical_type_handle type,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(log_type);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto structured_type = Convert(type);
		if (structured_type->id() != duckdb::LogicalTypeId::STRUCT) {
			throw duckdb::InvalidInputException("The structured type of a log type must be a STRUCT, not %s.",
			                                    structured_type->ToString());
		}
		Convert(log_type)->structured_type = duckdb::make_uniq<duckdb::LogicalType>(*structured_type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_register_log_type(duckdb_v2_instance_handle instance,
                                                     duckdb_v2_log_type_handle log_type,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(instance);
	DUCKDB_CHECK_ARG(log_type);
	return WithErrorHandler(err, [&]() { Convert(log_type)->Register(*Convert(instance)->GetDatabase().instance); });
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_log_type(duckdb_v2_extension_handle extension,
                                                      duckdb_v2_log_type_handle log_type,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(log_type);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		Convert(log_type)->Register(loader.GetDatabaseInstance(),
		                            loader.GetRegisteredExtensionName().GetIdentifierName());
	});
}

DUCKDB_V2_ERROR duckdb_v2_log_type_destroy(duckdb_v2_log_type_handle *log_type) {
	return WithErrorHandler(nullptr, [&]() {
		if (!log_type) {
			return;
		}
		if (*log_type) {
			delete Convert(*log_type);
			*log_type = nullptr;
		}
	});
}
