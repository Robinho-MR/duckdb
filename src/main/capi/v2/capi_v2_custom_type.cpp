#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/function/type_constructor.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"

namespace duckdb::capiv2 {

//! What the constructor of a custom type with parameters or a bind callback binds with
class CV2CustomTypeInfo final : public TypeConstructorInfo {
public:
	CV2CustomTypeInfo(duckdb_v2_custom_type_bind_callback_fn bind_cb, shared_ptr<CV2UserData> user_data)
	    : bind_cb(bind_cb), user_data(std::move(user_data)) {
	}

	duckdb_v2_custom_type_bind_callback_fn bind_cb;
	shared_ptr<CV2UserData> user_data;
};

//! The type carries the values of its parameters as modifiers, which also print as NAME(value, ...)
static LogicalType BindCustomType(BindLogicalTypeInput &input) {
	auto result = input.base_type;
	if (!input.modifiers.empty()) {
		auto info = make_uniq<ExtensionTypeInfo>();
		for (auto &modifier : input.modifiers) {
			info->modifiers.emplace_back(modifier.GetValue());
		}
		result = result.WithExtensionInfo(std::move(info));
	}
	D_ASSERT(input.constructor_info);
	auto &custom = input.constructor_info->Cast<CV2CustomTypeInfo>();
	if (custom.bind_cb) {
		auto user_data = custom.user_data ? custom.user_data->GetData() : nullptr;
		InvokeWithErrorSlot(
		    [&](duckdb_v2_error_info_handle *err) { custom.bind_cb(ConvertBorrowed(result), user_data, err); });
	}
	return result;
}

class CV2CustomType {
public:
	explicit CV2CustomType(DatabaseInstance &db) : db(db) {
	}

	//! Whether the type is bound through a constructor: when it has parameters or a bind callback
	bool HasConstructor() const {
		return !parameters.empty() || bind_cb;
	}

	TypeConstructorSet BuildConstructors() const {
		auto signature = TypeConstructor::Signature();
		for (auto &parameter : parameters) {
			signature.AddParameter(parameter.first, parameter.second);
		}
		TypeConstructor constructor(std::move(signature), BindCustomType);
		constructor.constructor_info = make_shared_ptr<CV2CustomTypeInfo>(bind_cb, user_data);
		TypeConstructorSet constructors;
		constructors.AddFunction(std::move(constructor));
		return constructors;
	}

	// Validates the configuration and returns the type to install: the base type carrying the custom type's name as
	// its alias, which is what makes it logically distinct from the base type.
	LogicalType Build(DatabaseInstance &target) {
		CheckRegistrationTarget(db, target, "custom type");
		if (name.empty()) {
			throw InvalidInputException("Type name cannot be empty.");
		}
		if (base_type.id() == LogicalTypeId::INVALID) {
			throw InvalidInputException("Base type must be set for the type.");
		}
		if (!base_type.IsComplete()) {
			throw InvalidInputException("Base type must be a fully defined concrete type");
		}
		return base_type.WithAlias(name.GetIdentifierName());
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	Identifier name;
	LogicalType base_type;
	//! The parameters the type is written with in SQL, e.g. NAME(4), in order
	vector<pair<Identifier, LogicalType>> parameters;
	duckdb_v2_custom_type_bind_callback_fn bind_cb = nullptr;
	shared_ptr<CV2UserData> user_data;
};

static auto Convert(duckdb_v2_custom_type_handle type) -> CV2CustomType * {
	return reinterpret_cast<CV2CustomType *>(type);
}
static auto Convert(CV2CustomType *type) -> duckdb_v2_custom_type_handle {
	return reinterpret_cast<duckdb_v2_custom_type_handle>(type);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_custom_type_create(duckdb_v2_factory_handle factory, duckdb_v2_custom_type_handle *type,
                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2CustomType>(Convert(factory)->GetDatabase());
		*type = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_custom_type_set_name(duckdb_v2_custom_type_handle type, const char *name, idx_t name_length,
                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(
	    err, [&]() { Convert(type)->name = duckdb::Identifier(ConvertIdentifierName(name, name_length)); });
}

DUCKDB_V2_ERROR duckdb_v2_custom_type_set_base_type(duckdb_v2_custom_type_handle type,
                                                    duckdb_v2_logical_type_handle base_type,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(base_type);
	return WithErrorHandler(err, [&]() {
		auto base = Convert(base_type);
		Convert(type)->base_type = *base;
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_register_custom_type(duckdb_v2_connection_handle conn,
                                                          duckdb_v2_custom_type_handle type,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &context = *Convert(conn)->context;
		context.RunFunctionInTransaction([&]() {
			auto type_value = Convert(type)->Build(*context.db);
			// Read the name before the type is moved out: sibling arguments have no evaluation order.
			auto name = type_value.GetAlias();
			auto &custom = *Convert(type);
			auto info = custom.HasConstructor()
			                ? duckdb::make_uniq<duckdb::CreateTypeInfo>(std::move(name), std::move(type_value),
			                                                            custom.BuildConstructors())
			                : duckdb::make_uniq<duckdb::CreateTypeInfo>(std::move(name), std::move(type_value));
			info->temporary = true;
			info->internal = true;
			info->on_conflict = duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
			duckdb::Catalog::GetSystemCatalog(context).CreateType(context, *info);
		});
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_custom_type(duckdb_v2_extension_handle extension,
                                                         duckdb_v2_custom_type_handle type,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		auto type_value = Convert(type)->Build(loader.GetDatabaseInstance());
		auto name = type_value.GetAlias();
		auto &custom = *Convert(type);
		if (custom.HasConstructor()) {
			loader.RegisterType(std::move(name), std::move(type_value), custom.BuildConstructors());
		} else {
			loader.RegisterType(std::move(name), std::move(type_value));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_custom_type_add_parameter(duckdb_v2_custom_type_handle type, const char *name,
                                                    idx_t name_length, duckdb_v2_logical_type_handle parameter_type,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	DUCKDB_CHECK_ARG(parameter_type);
	return WithErrorHandler(err, [&]() {
		auto parameter_name = duckdb::Identifier(ConvertIdentifierName(name, name_length));
		if (parameter_name.GetIdentifierName().empty()) {
			throw duckdb::InvalidInputException("Type parameter name cannot be empty.");
		}
		auto &custom = *Convert(type);
		for (auto &parameter : custom.parameters) {
			if (parameter.first == parameter_name) {
				throw duckdb::InvalidInputException("The type already has a parameter named \"%s\"",
				                                    parameter_name.GetIdentifierName());
			}
		}
		auto parameter_logical_type = Convert(parameter_type);
		if (!parameter_logical_type->IsComplete()) {
			throw duckdb::InvalidInputException("Type parameter type must be a fully defined concrete type");
		}
		custom.parameters.emplace_back(std::move(parameter_name), *parameter_logical_type);
	});
}

DUCKDB_V2_ERROR duckdb_v2_custom_type_set_bind_callback(duckdb_v2_custom_type_handle type,
                                                        duckdb_v2_custom_type_bind_callback_fn callback,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() { Convert(type)->bind_cb = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_custom_type_set_user_data(duckdb_v2_custom_type_handle type, duckdb_v2_opaque *data,
                                                    duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(type);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(type)->user_data = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_custom_type_destroy(duckdb_v2_custom_type_handle *type) {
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
