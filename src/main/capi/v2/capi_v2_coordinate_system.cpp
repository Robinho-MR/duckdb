#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/coordinate_system_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_set.hpp"
#include "duckdb/catalog/default/default_generator.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_coordinate_system_info.hpp"
#include "utf8proc_wrapper.hpp"

namespace duckdb::capiv2 {

//! What a lookup callback resolves a name to
class CV2CoordinateSystemInfo {
public:
	bool is_set = false;
	string auth_name;
	string code;
	string projjson;
	string wkt2;
};

static auto Convert(duckdb_v2_coordinate_system_info_handle info) -> CV2CoordinateSystemInfo * {
	return reinterpret_cast<CV2CoordinateSystemInfo *>(info);
}
static auto Convert(CV2CoordinateSystemInfo *info) -> duckdb_v2_coordinate_system_info_handle {
	return reinterpret_cast<duckdb_v2_coordinate_system_info_handle>(info);
}

//! The names a list callback reports
class CV2CoordinateSystemList {
public:
	vector<string> names;
};

static auto Convert(duckdb_v2_coordinate_system_list_handle list) -> CV2CoordinateSystemList * {
	return reinterpret_cast<CV2CoordinateSystemList *>(list);
}
static auto Convert(CV2CoordinateSystemList *list) -> duckdb_v2_coordinate_system_list_handle {
	return reinterpret_cast<duckdb_v2_coordinate_system_list_handle>(list);
}

static auto ConvertText(const char *text, idx_t text_length, const char *what) -> string {
	auto bytes = Convert(text, text_length);
	if (!Utf8Proc::IsValid(bytes.data(), bytes.size())) {
		throw InvalidInputException("The %s of the coordinate system is not valid UTF-8", what);
	}
	return string(bytes);
}

//! The callbacks of one registered provider
struct CV2CoordinateSystemCallbacks {
	duckdb_v2_coordinate_system_provider_lookup_callback_fn lookup_cb = nullptr;
	duckdb_v2_coordinate_system_provider_list_callback_fn list_cb = nullptr;
	shared_ptr<CV2UserData> user_data;

	void *GetUserData() const {
		return user_data ? user_data->GetData() : nullptr;
	}
};

//! Generates the coordinate systems of the system catalog: those of the generator it wraps first, then those of the
//! provider. Registering a provider wraps the current generator once more, which keeps providers in registration order.
class CV2CoordinateSystemGenerator final : public DefaultGenerator {
public:
	CV2CoordinateSystemGenerator(Catalog &catalog, SchemaCatalogEntry &schema, unique_ptr<DefaultGenerator> previous,
	                             CV2CoordinateSystemCallbacks callbacks)
	    : DefaultGenerator(catalog), schema(schema), previous(std::move(previous)), callbacks(std::move(callbacks)) {
	}

	//! The callbacks run under the catalog set's lock, so they are never called concurrently
	bool LockDuringCreate() const override {
		return true;
	}
	//! A provider may resolve names it does not list
	bool CanCreateUnlistedEntries() const override {
		return true;
	}

	unique_ptr<CatalogEntry> CreateDefaultEntry(CatalogTransaction transaction, const Identifier &entry_name) override {
		if (previous) {
			auto entry = previous->CreateDefaultEntry(transaction, entry_name);
			if (entry) {
				return entry;
			}
		}

		CV2CoordinateSystemInfo info;
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		const auto &name = entry_name.GetIdentifierName();
		callbacks.lookup_cb(Convert(&info), callbacks.GetUserData(), name.c_str(), name.size(), &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
		if (!info.is_set) {
			if (listed.find(name) != listed.end()) {
				// The catalog set treats a listed name that does not resolve as an internal error
				throw InvalidInputException("The coordinate system provider listed \"%s\", but cannot resolve it",
				                            name);
			}
			return nullptr;
		}
		CreateCoordinateSystemInfo create_info(entry_name, std::move(info.auth_name), std::move(info.code),
		                                       std::move(info.projjson), std::move(info.wkt2));
		return make_uniq<CoordinateSystemCatalogEntry>(catalog, schema, create_info);
	}

	vector<Identifier> GetDefaultEntries() override {
		vector<Identifier> entries;
		if (previous) {
			entries = previous->GetDefaultEntries();
		}
		if (!callbacks.list_cb) {
			return entries;
		}
		CV2CoordinateSystemList list;
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		callbacks.list_cb(Convert(&list), callbacks.GetUserData(), &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
		for (auto &name : list.names) {
			listed.insert(name);
			entries.emplace_back(std::move(name));
		}
		return entries;
	}

private:
	SchemaCatalogEntry &schema;
	unique_ptr<DefaultGenerator> previous;
	CV2CoordinateSystemCallbacks callbacks;
	//! The names the list callback reported; only accessed under the catalog set's lock
	unordered_set<string> listed;
};

class CV2CoordinateSystemProvider {
public:
	void Register(DatabaseInstance &target) {
		if (!callbacks.lookup_cb) {
			throw InvalidInputException("A lookup callback must be set for the coordinate system provider.");
		}
		auto transaction = CatalogTransaction::GetSystemTransaction(target);
		auto &catalog = Catalog::GetSystemCatalog(target);
		auto &schema = catalog.GetSchema(transaction, Identifier::DefaultSchema()).Cast<DuckSchemaEntry>();
		auto &set = schema.GetCatalogSet(CatalogType::COORDINATE_SYSTEM_ENTRY);
		auto registered = callbacks;
		set.WrapDefaultGenerator([&](unique_ptr<DefaultGenerator> current) -> unique_ptr<DefaultGenerator> {
			return make_uniq<CV2CoordinateSystemGenerator>(catalog, schema, std::move(current), std::move(registered));
		});
	}

public:
	CV2CoordinateSystemCallbacks callbacks;
};

static auto Convert(duckdb_v2_coordinate_system_provider_handle provider) -> CV2CoordinateSystemProvider * {
	return reinterpret_cast<CV2CoordinateSystemProvider *>(provider);
}
static auto Convert(CV2CoordinateSystemProvider *provider) -> duckdb_v2_coordinate_system_provider_handle {
	return reinterpret_cast<duckdb_v2_coordinate_system_provider_handle>(provider);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_coordinate_system_provider_create(duckdb_v2_coordinate_system_provider_handle *provider,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(provider);
	*provider = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2CoordinateSystemProvider>();
		*provider = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_coordinate_system_provider_set_user_data(duckdb_v2_coordinate_system_provider_handle provider,
                                                                   duckdb_v2_opaque *data,
                                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(provider);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(provider)->callbacks.user_data =
		    duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_coordinate_system_provider_set_lookup_callback(
    duckdb_v2_coordinate_system_provider_handle provider,
    duckdb_v2_coordinate_system_provider_lookup_callback_fn callback, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(provider);
	return WithErrorHandler(err, [&]() { Convert(provider)->callbacks.lookup_cb = callback; });
}

DUCKDB_V2_ERROR
duckdb_v2_coordinate_system_provider_set_list_callback(duckdb_v2_coordinate_system_provider_handle provider,
                                                       duckdb_v2_coordinate_system_provider_list_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(provider);
	return WithErrorHandler(err, [&]() { Convert(provider)->callbacks.list_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_coordinate_system_info_set(duckdb_v2_coordinate_system_info_handle info,
                                                     const char *auth_name, idx_t auth_name_length, const char *code,
                                                     idx_t code_length, const char *projjson, idx_t projjson_length,
                                                     const char *wkt2, idx_t wkt2_length,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(auth_name, auth_name_length);
	DUCKDB_CHECK_STR_ARG(code, code_length);
	DUCKDB_CHECK_STR_ARG(projjson, projjson_length);
	DUCKDB_CHECK_STR_ARG(wkt2, wkt2_length);
	return WithErrorHandler(err, [&]() {
		CV2CoordinateSystemInfo result;
		result.auth_name = ConvertText(auth_name, auth_name_length, "authority");
		result.code = ConvertText(code, code_length, "code");
		result.projjson = ConvertText(projjson, projjson_length, "PROJJSON definition");
		result.wkt2 = ConvertText(wkt2, wkt2_length, "WKT2 definition");
		result.is_set = true;
		*Convert(info) = std::move(result);
	});
}

DUCKDB_V2_ERROR duckdb_v2_coordinate_system_list_add_name(duckdb_v2_coordinate_system_list_handle list,
                                                          const char *name, idx_t name_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(list);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err,
	                        [&]() { Convert(list)->names.emplace_back(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR
duckdb_v2_instance_register_coordinate_system_provider(duckdb_v2_instance_handle instance,
                                                       duckdb_v2_coordinate_system_provider_handle provider,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(instance);
	DUCKDB_CHECK_ARG(provider);
	return WithErrorHandler(err, [&]() { Convert(provider)->Register(*Convert(instance)->GetDatabase().instance); });
}

DUCKDB_V2_ERROR
duckdb_v2_extension_register_coordinate_system_provider(duckdb_v2_extension_handle extension,
                                                        duckdb_v2_coordinate_system_provider_handle provider,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(provider);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		Convert(provider)->Register(loader.GetDatabaseInstance());
	});
}

DUCKDB_V2_ERROR duckdb_v2_coordinate_system_provider_destroy(duckdb_v2_coordinate_system_provider_handle *provider) {
	return WithErrorHandler(nullptr, [&]() {
		if (!provider) {
			return;
		}
		if (*provider) {
			delete Convert(*provider);
			*provider = nullptr;
		}
	});
}
