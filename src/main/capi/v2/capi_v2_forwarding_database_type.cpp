#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

namespace duckdb::capiv2 {

//! What a registered forwarding database type knows: its callback, and the type each of its attaches went to.
class CV2ForwardingTypeInfo final : public StorageExtensionInfo {
public:
	string name;
	string extension_name;
	duckdb_v2_forwarding_attach_callback_fn callback = nullptr;
	shared_ptr<CV2UserData> user_data;

	//! The database type an attach was forwarded to, which creates its transaction manager as well
	void SetBackend(AttachedDatabase &db, StorageExtension &backend) {
		lock_guard<mutex> guard(lock);
		backends[&db] = &backend;
	}
	optional_ptr<StorageExtension> TakeBackend(AttachedDatabase &db) {
		lock_guard<mutex> guard(lock);
		auto entry = backends.find(&db);
		if (entry == backends.end()) {
			return nullptr;
		}
		auto result = entry->second;
		backends.erase(entry);
		return result;
	}

private:
	mutex lock;
	unordered_map<AttachedDatabase *, optional_ptr<StorageExtension>> backends;
};

//! The attach a callback works with.
class CV2ForwardingAttachInfo {
public:
	CV2ForwardingAttachInfo(CV2ForwardingTypeInfo &type, StorageExtension &self, ClientContext &context,
	                        AttachedDatabase &db, const string &name, AttachInfo &info, AttachOptions &options)
	    : type(type), self(self), context(context), db(db), name(name), info(info), options(options) {
	}

	void Forward(const string &target_name) {
		if (catalog) {
			throw InvalidInputException("The attach was forwarded already.");
		}
		auto backend = StorageExtension::Find(DBConfig::GetConfig(context), target_name);
		if (!backend) {
			throw InvalidConfigurationException("the '%s' storage type is required to attach '%s'", target_name,
			                                    info.path);
		}
		if (backend.get() == &self) {
			throw InvalidInputException("The database type '%s' cannot forward an attach to itself.", target_name);
		}
		if (!backend->attach || !backend->create_transaction_manager) {
			throw InvalidConfigurationException("the '%s' storage type does not support ATTACH", target_name);
		}
		catalog = backend->attach(backend->storage_info.get(), context, db, name, info, options);
		if (!catalog) {
			throw InternalException("the '%s' storage type attached no catalog", target_name);
		}
		type.SetBackend(db, *backend);
	}

public:
	CV2ForwardingTypeInfo &type;
	StorageExtension &self;
	ClientContext &context;
	AttachedDatabase &db;
	const string &name;
	AttachInfo &info;
	AttachOptions &options;
	unique_ptr<Catalog> catalog;
	//! Backs the borrowed option name
	vector<string> option_names;
};

static auto Convert(duckdb_v2_forwarding_attach_info_handle info) -> CV2ForwardingAttachInfo * {
	return reinterpret_cast<CV2ForwardingAttachInfo *>(info);
}
static auto Convert(CV2ForwardingAttachInfo *info) -> duckdb_v2_forwarding_attach_info_handle {
	return reinterpret_cast<duckdb_v2_forwarding_attach_info_handle>(info);
}

static unique_ptr<Catalog> ForwardingAttach(optional_ptr<StorageExtensionInfo> storage_info, ClientContext &context,
                                            AttachedDatabase &db, const string &name, AttachInfo &info,
                                            AttachOptions &options) {
	auto &type = static_cast<CV2ForwardingTypeInfo &>(*storage_info);
	auto self = StorageExtension::Find(DBConfig::GetConfig(context), type.name);
	D_ASSERT(self);
	CV2ForwardingAttachInfo attach(type, *self, context, db, name, info, options);
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	type.callback(Convert(&attach), Convert(&callback_context), type.user_data ? type.user_data->GetData() : nullptr,
	              &err_ptr);
	if (err.HasError()) {
		type.TakeBackend(db);
		err.ThrowAsException();
	}
	if (!attach.catalog) {
		throw InvalidInputException("The attach callback of database type '%s' did not forward the attach", type.name);
	}
	return std::move(attach.catalog);
}

static unique_ptr<TransactionManager>
ForwardingCreateTransactionManager(optional_ptr<StorageExtensionInfo> storage_info, AttachedDatabase &db,
                                   Catalog &catalog) {
	auto &type = static_cast<CV2ForwardingTypeInfo &>(*storage_info);
	auto backend = type.TakeBackend(db);
	if (!backend) {
		throw InternalException("The database type '%s' attached no database through another type", type.name);
	}
	return backend->create_transaction_manager(backend->storage_info.get(), db, catalog);
}

//! Keeps a forwarding type alive for as long as the instance: another type registered under its name replaces it in
//! the registry, while an attach running through it still uses it.
class CV2ForwardingTypeKeepAlive final : public ExtensionCallback {
public:
	explicit CV2ForwardingTypeKeepAlive(shared_ptr<StorageExtension> type_p) : type(std::move(type_p)) {
	}

private:
	shared_ptr<StorageExtension> type;
};

//! A forwarding database type being built, registrable on the instance it was created for.
class CV2ForwardingDatabaseType {
public:
	explicit CV2ForwardingDatabaseType(DatabaseInstance &db) : db(db) {
	}

	DatabaseInstance &db;
	string name;
	duckdb_v2_forwarding_attach_callback_fn callback = nullptr;
	shared_ptr<CV2UserData> user_data;
};

static auto Convert(duckdb_v2_forwarding_database_type_handle type) -> CV2ForwardingDatabaseType * {
	return reinterpret_cast<CV2ForwardingDatabaseType *>(type);
}
static auto Convert(CV2ForwardingDatabaseType *type) -> duckdb_v2_forwarding_database_type_handle {
	return reinterpret_cast<duckdb_v2_forwarding_database_type_handle>(type);
}

static unordered_map<string, Value>::iterator FindOption(unordered_map<string, Value> &options, const string &name) {
	return options.find(name);
}

} // namespace duckdb::capiv2

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_forwarding_database_type_create(duckdb_v2_factory_handle factory,
                                                          duckdb_v2_forwarding_database_type_handle *type,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2ForwardingDatabaseType>(Convert(factory)->GetDatabase());
		*type = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_database_type_set_name(duckdb_v2_forwarding_database_type_handle type,
                                                            const char *name, idx_t name_length,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() { Convert(type)->name = duckdb::string(Convert(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_database_type_set_attach_callback(duckdb_v2_forwarding_database_type_handle type,
                                                                       duckdb_v2_forwarding_attach_callback_fn callback,
                                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->callback = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_database_type_set_user_data(duckdb_v2_forwarding_database_type_handle type,
                                                                 duckdb_v2_opaque *data,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(type)->user_data = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_forwarding_database_type(duckdb_v2_extension_handle extension,
                                                                      duckdb_v2_forwarding_database_type_handle type,
                                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		auto &self = *Convert(type);
		auto &db = loader.GetDatabaseInstance();
		CheckRegistrationTarget(self.db, db, "forwarding database type");
		if (self.name.empty()) {
			throw duckdb::InvalidInputException("A name must be set for the forwarding database type.");
		}
		if (!self.callback) {
			throw duckdb::InvalidInputException("An attach callback must be set for the forwarding database type.");
		}
		auto &config = duckdb::DBConfig::GetConfig(db);
		if (duckdb::StorageExtension::Find(config, self.name)) {
			throw duckdb::InvalidInputException("A database type named \"%s\" is already registered.", self.name);
		}
		auto info = duckdb::make_shared_ptr<CV2ForwardingTypeInfo>();
		info->name = self.name;
		info->extension_name = loader.GetRegisteredExtensionName().GetIdentifierName();
		info->callback = self.callback;
		info->user_data = self.user_data;
		auto storage = duckdb::make_shared_ptr<duckdb::StorageExtension>();
		storage->attach = ForwardingAttach;
		storage->create_transaction_manager = ForwardingCreateTransactionManager;
		storage->storage_info = std::move(info);
		duckdb::ExtensionCallback::Register(config, duckdb::make_shared_ptr<CV2ForwardingTypeKeepAlive>(storage));
		duckdb::StorageExtension::Register(config, self.name, std::move(storage));
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_database_type_destroy(duckdb_v2_forwarding_database_type_handle *type) {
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

DUCKDB_V2_ERROR duckdb_v2_context_find_database_type(duckdb_v2_context_handle ctx, const char *name, idx_t name_length,
                                                     bool *exists, const char **extension_name,
                                                     idx_t *extension_name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ctx);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(exists);
	DUCKDB_CHECK_ARG(extension_name);
	DUCKDB_CHECK_ARG(extension_name_length);
	return WithErrorHandler(err, [&]() {
		auto &context = *Convert(ctx);
		auto &config = duckdb::DBConfig::GetConfig(context.context);
		auto type = duckdb::StorageExtension::Find(config, duckdb::string(Convert(name, name_length)));
		context.database_type_extension.clear();
		*exists = type != nullptr;
		if (type && type->storage_info) {
			auto forwarding = dynamic_cast<CV2ForwardingTypeInfo *>(type->storage_info.get());
			if (forwarding) {
				context.database_type_extension = forwarding->extension_name;
			}
		}
		*extension_name = context.database_type_extension.c_str();
		*extension_name_length = context.database_type_extension.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_get_name(duckdb_v2_forwarding_attach_info_handle info, const char **name,
                                                     idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(info);
		*name = self.name.c_str();
		*name_length = self.name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_get_path(duckdb_v2_forwarding_attach_info_handle info, const char **path,
                                                     idx_t *path_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(path);
	DUCKDB_CHECK_ARG(path_length);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(info);
		*path = self.info.path.c_str();
		*path_length = self.info.path.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_set_path(duckdb_v2_forwarding_attach_info_handle info, const char *path,
                                                     idx_t path_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(path, path_length);
	return WithErrorHandler(err, [&]() { Convert(info)->info.path = duckdb::string(Convert(path, path_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_get_original_path(duckdb_v2_forwarding_attach_info_handle info,
                                                              const char **path, idx_t *path_length, bool *present,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(path);
	DUCKDB_CHECK_ARG(path_length);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &original = Convert(info)->db.GetOriginalPath();
		*present = original.has_value();
		if (*present) {
			*path = original->c_str();
			*path_length = original->size();
		} else {
			*path = "";
			*path_length = 0;
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_get_option_count(duckdb_v2_forwarding_attach_info_handle info, idx_t *count,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->options.options.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_get_option_name(duckdb_v2_forwarding_attach_info_handle info, idx_t index,
                                                            const char **name, idx_t *name_length,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(info);
		auto &options = self.options.options;
		if (index >= options.size()) {
			throw duckdb::OutOfRangeException("Option index %llu is out of range for %llu options.", index,
			                                  options.size());
		}
		// snapshot the names, so an index stays stable until the options change
		if (self.option_names.size() != options.size()) {
			self.option_names.clear();
			for (auto &option : options) {
				self.option_names.push_back(option.first);
			}
		}
		auto &result = self.option_names[index];
		*name = result.c_str();
		*name_length = result.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_get_option(duckdb_v2_forwarding_attach_info_handle info, const char *name,
                                                       idx_t name_length, duckdb_v2_value_handle *value, bool *present,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	DUCKDB_CHECK_ARG(present);
	return WithErrorHandler(err, [&]() {
		auto &options = Convert(info)->options.options;
		auto entry = FindOption(options, duckdb::string(Convert(name, name_length)));
		*present = entry != options.end();
		if (*present) {
			*value = Convert(new duckdb::Value(entry->second));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_set_option(duckdb_v2_forwarding_attach_info_handle info, const char *name,
                                                       idx_t name_length, duckdb_v2_value_handle value,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(info);
		auto key = duckdb::string(Convert(name, name_length));
		self.info.options[key] = *Convert(value);
		self.options.options[key] = *Convert(value);
		self.option_names.clear();
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_remove_option(duckdb_v2_forwarding_attach_info_handle info,
                                                          const char *name, idx_t name_length,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() {
		auto &self = *Convert(info);
		auto key = duckdb::string(Convert(name, name_length));
		self.info.options.erase(key);
		self.options.options.erase(key);
		self.option_names.clear();
	});
}

DUCKDB_V2_ERROR duckdb_v2_forwarding_attach_forward(duckdb_v2_forwarding_attach_info_handle info, const char *type_name,
                                                    idx_t type_name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(type_name, type_name_length);
	return WithErrorHandler(err,
	                        [&]() { Convert(info)->Forward(duckdb::string(Convert(type_name, type_name_length))); });
}
