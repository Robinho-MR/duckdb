#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/external_resource_type_registry.hpp"

namespace duckdb::capiv2 {

//! An external resource type being built, registrable on the instance it was created for.
class CV2ExternalResourceType {
public:
	explicit CV2ExternalResourceType(DatabaseInstance &db) : db(db) {
	}

	DatabaseInstance &db;
	ExternalResourceType type;
};

static auto Convert(duckdb_v2_external_resource_type_handle type) -> CV2ExternalResourceType * {
	return reinterpret_cast<CV2ExternalResourceType *>(type);
}
static auto Convert(CV2ExternalResourceType *type) -> duckdb_v2_external_resource_type_handle {
	return reinterpret_cast<duckdb_v2_external_resource_type_handle>(type);
}

} // namespace duckdb::capiv2

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_external_resource_type_create(duckdb_v2_factory_handle factory,
                                                        duckdb_v2_external_resource_type_handle *type,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2ExternalResourceType>(Convert(factory)->GetDatabase());
		*type = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_external_resource_type_set_property(duckdb_v2_external_resource_type_handle type,
                                                              DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY property,
                                                              const char *value, idx_t value_length,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_STR_ARG(value, value_length);
	return WithErrorHandler(err, [&]() {
		auto &self = Convert(type)->type;
		auto text = duckdb::string(Convert(value, value_length));
		switch (property) {
		case DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY_NAME:
			self.name = std::move(text);
			break;
		case DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY_KIND:
			self.kind = std::move(text);
			break;
		case DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY_CREATE_FUNCTION:
			self.create_function = std::move(text);
			break;
		case DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY_STATUS_FUNCTION:
			self.status_function = std::move(text);
			break;
		case DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY_DESTROY_FUNCTION:
			self.destroy_function = std::move(text);
			break;
		case DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY_RESOLVE_FUNCTION:
			self.resolve_function = std::move(text);
			break;
		case DUCKDB_V2_EXTERNAL_RESOURCE_TYPE_PROPERTY_LIST_FUNCTION:
			self.list_function = std::move(text);
			break;
		default:
			throw duckdb::InvalidInputException("Unknown external resource type property.");
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_external_resource_type(duckdb_v2_extension_handle extension,
                                                                    duckdb_v2_external_resource_type_handle type,
                                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		auto &self = *Convert(type);
		auto &db = loader.GetDatabaseInstance();
		CheckRegistrationTarget(self.db, db, "external resource type");
		auto registered = self.type;
		registered.origin = "extension";
		duckdb::ExternalResourceTypeRegistry::Get(db).Add(std::move(registered));
	});
}

DUCKDB_V2_ERROR duckdb_v2_external_resource_type_destroy(duckdb_v2_external_resource_type_handle *type) {
	return WithErrorHandler(nullptr, [&]() {
		if (!type) {
			return;
		}
		if (*type) {
			delete Convert(*type);
			*type = nullptr;
		}
	});
}
