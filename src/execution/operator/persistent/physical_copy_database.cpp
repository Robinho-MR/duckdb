#include "duckdb/execution/operator/persistent/physical_copy_database.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/execution/index/unbound_index.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/logging/logger.hpp"

namespace duckdb {

PhysicalCopyDatabase::PhysicalCopyDatabase(PhysicalPlan &physical_plan, vector<LogicalType> types,
                                           idx_t estimated_cardinality, unique_ptr<CopyDatabaseInfo> info_p)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::COPY_DATABASE, std::move(types), estimated_cardinality),
      info(std::move(info_p)) {
}

PhysicalCopyDatabase::~PhysicalCopyDatabase() {
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
//! What an entry is called in the warning about skipping it
static const char *CopyDatabaseEntryKind(CatalogType type) {
	switch (type) {
	case CatalogType::SCHEMA_ENTRY:
		return "schema";
	case CatalogType::TABLE_ENTRY:
		return "table";
	case CatalogType::VIEW_ENTRY:
		return "view";
	case CatalogType::INDEX_ENTRY:
		return "index";
	case CatalogType::SEQUENCE_ENTRY:
		return "sequence";
	case CatalogType::TYPE_ENTRY:
		return "type";
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		return "macro";
	default:
		return "entry";
	}
}

//! The schema an entry is created in, or for a schema its own path
static string CopyDatabaseSchemaKey(const CreateInfo &info) {
	vector<Identifier> path;
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		auto &schema_info = info.Cast<CreateSchemaInfo>();
		path = schema_info.ParentSchemas();
		path.push_back(schema_info.SchemaName());
	} else {
		path = info.GetQualifiedName().SchemaPath();
	}
	string key;
	for (auto &part : path) {
		key += StringUtil::Lower(part.GetIdentifierName()) + string(1, '\0');
	}
	return key;
}

static void CreateCopiedEntry(ClientContext &context, Catalog &catalog, unique_ptr<CreateInfo> &create_info) {
	switch (create_info->type) {
	case CatalogType::SCHEMA_ENTRY:
		catalog.CreateSchema(context, create_info->Cast<CreateSchemaInfo>());
		break;
	case CatalogType::VIEW_ENTRY:
		catalog.CreateView(context, create_info->Cast<CreateViewInfo>());
		break;
	case CatalogType::SEQUENCE_ENTRY:
		catalog.CreateSequence(context, create_info->Cast<CreateSequenceInfo>());
		break;
	case CatalogType::TYPE_ENTRY:
		catalog.CreateType(context, create_info->Cast<CreateTypeInfo>());
		break;
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		catalog.CreateFunction(context, create_info->Cast<CreateMacroInfo>());
		break;
	case CatalogType::TABLE_ENTRY: {
		auto binder = Binder::CreateBinder(context);
		auto bound_info = binder->BindCreateTableInfo(std::move(create_info));
		catalog.CreateTable(context, *bound_info);
		break;
	}
	default:
		throw NotImplementedException("Entry type %s not supported in PhysicalCopyDatabase",
		                              CatalogTypeToString(create_info->type));
	}
}

static void CreateCopiedIndex(ClientContext &context, Catalog &catalog, CreateIndexInfo &create_index_info) {
	auto index_entry = catalog.CreateIndex(context, create_index_info);
	// the table is in the schema of its index, which can be a nested one
	auto table_name = QualifiedName::FromCatalogSchema(
	    catalog.GetName(), create_index_info.GetQualifiedName().SchemaPath(), create_index_info.table);
	auto &table_entry = catalog.GetEntry<TableCatalogEntry>(context, table_name);
	if (!table_entry.IsDuckTable()) {
		// the catalog has created the index itself, and need not report an entry for it
		return;
	}
	D_ASSERT(index_entry);
	auto &data_table = table_entry.GetStorage();

	IndexStorageInfo storage_info(create_index_info.GetIndexName());
	storage_info.options.emplace("v1_0_0_storage", false);
	auto unbound_index = make_uniq<UnboundIndex>(create_index_info.Copy(), std::move(storage_info),
	                                             data_table.GetTableIOManager(), catalog.GetAttached());
	data_table.AddIndex(std::move(unbound_index), index_entry->oid);

	// We add unbound indexes, so we immediately bind them.
	// Otherwise, WAL serialization fails due to unbound indexes.
	auto &data_table_info = *data_table.GetDataTableInfo();
	data_table_info.BindIndexes(context);
}

SourceResultType PhysicalCopyDatabase::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                       OperatorSourceInput &input) const {
	auto &client = context.client;
	auto &catalog = Catalog::GetCatalog(client, info->target_database);
	// a catalog can ask to skip what it cannot store, instead of failing the statement
	const bool skip_unsupported = catalog.CopyDatabaseSkipsUnsupported();
	unordered_set<string> skipped_schemas;
	//! By schema and lower case name
	unordered_set<string> skipped_tables;
	//! Runs a create, returns false if the target declined it: it is skipped, with a warning
	auto try_create = [&](const CreateInfo &entry_info, const std::function<void()> &create) {
		if (!skip_unsupported) {
			create();
			return true;
		}
		auto schema_key = CopyDatabaseSchemaKey(entry_info);
		auto name = entry_info.type == CatalogType::SCHEMA_ENTRY
		                ? entry_info.Cast<CreateSchemaInfo>().SchemaName().GetIdentifierName()
		                : entry_info.GetQualifiedName().Name().GetIdentifierName();
		if (entry_info.type != CatalogType::SCHEMA_ENTRY && skipped_schemas.count(schema_key) > 0) {
			// reported with its schema
			return false;
		}
		try {
			create();
			return true;
		} catch (std::exception &ex) {
			ErrorData error(ex);
			if (error.Type() != ExceptionType::NOT_IMPLEMENTED) {
				throw;
			}
			auto &message = error.RawMessage();
			DUCKDB_LOG_WARNING(client, StringUtil::Format("COPY FROM DATABASE: skipped %s \"%s\": %s",
			                                              CopyDatabaseEntryKind(entry_info.type), name,
			                                              message.substr(0, message.find('\n'))));
			if (entry_info.type == CatalogType::SCHEMA_ENTRY) {
				skipped_schemas.insert(schema_key);
			}
			return false;
		}
	};
	for (auto &create_info : info->entries) {
		if (create_info->type == CatalogType::INDEX_ENTRY) {
			// created after the tables
			continue;
		}
		auto type = create_info->type;
		auto table_key = type == CatalogType::TABLE_ENTRY
		                     ? CopyDatabaseSchemaKey(*create_info) +
		                           StringUtil::Lower(create_info->GetQualifiedName().Name().GetIdentifierName())
		                     : string();
		// keeps what the warning needs, the create of a table takes the info
		auto entry_info = skip_unsupported ? create_info->Copy() : nullptr;
		auto &described = entry_info ? *entry_info : *create_info;
		if (!try_create(described, [&]() { CreateCopiedEntry(client, catalog, create_info); }) &&
		    type == CatalogType::TABLE_ENTRY) {
			skipped_tables.insert(table_key);
		}
	}

	// Create the indexes after table creation.
	for (auto &create_info : info->entries) {
		if (!create_info || create_info->type != CatalogType::INDEX_ENTRY) {
			continue;
		}
		auto &create_index_info = create_info->Cast<CreateIndexInfo>();
		auto table_key =
		    CopyDatabaseSchemaKey(create_index_info) + StringUtil::Lower(create_index_info.table.GetIdentifierName());
		if (skipped_tables.count(table_key) > 0) {
			// reported with its table
			continue;
		}
		try_create(create_index_info, [&]() { CreateCopiedIndex(client, catalog, create_index_info); });
	}

	return SourceResultType::FINISHED;
}

} // namespace duckdb
