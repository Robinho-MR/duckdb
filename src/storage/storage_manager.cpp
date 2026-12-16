#include "duckdb/storage/storage_manager.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/enums/checkpoint_abort.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_trigger_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/common/types/variant.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/execution/executor.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/storage/checkpoint_manager.hpp"
#include "duckdb/storage/in_memory_storage_manager.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/table/column_data.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "mbedtls_wrapper.hpp"
#include "duckdb/common/path.hpp"

namespace duckdb {
using SHA256State = duckdb_mbedtls::MbedTlsWrapper::SHA256State;

void StorageOptions::SetEncryptionVersion(string &storage_version_user_provided) {
	// storage version < v1.4.0
	if (storage_version == StorageVersion::INVALID ||
	    StorageManager::IsPriorToVersion(StorageVersion::V1_4_0, storage_version)) {
		if (!storage_version_user_provided.empty()) {
			throw InvalidInputException("Explicit provided STORAGE_VERSION (\"%s\") and ENCRYPTION_KEY (storage >= "
			                            "v1.4.0) are not compatible",
			                            storage_version_user_provided);
		}
	}

	auto target_encryption_version = encryption_version;

	if (target_encryption_version == EncryptionTypes::NONE) {
		target_encryption_version = EncryptionTypes::V0_1;
	}

	switch (target_encryption_version) {
	case EncryptionTypes::V0_1:
		// without an explicit storage version, new files get the default on creation and existing files keep theirs
		if (storage_version == StorageVersion::INVALID && storage_version_user_provided.empty()) {
			break;
		}
		// storage version set, but v1.4.0 =< storage < v1.5.0
		if (StorageManager::IsPriorToVersion(StorageVersion::V1_5_0, storage_version)) {
			if (!storage_version_user_provided.empty()) {
				if (encryption_version == target_encryption_version) {
					// encryption version is explicitly given, but not compatible with < v1.5.0
					throw InvalidInputException("Explicit provided STORAGE_VERSION (\"%s\") is not compatible with "
					                            "'debug_encryption_version = v1' (storage >= "
					                            "v1.5.0)",
					                            storage_version_user_provided);
				}
			} else {
				// encryption version needs to be lowered, because storage version < v1.5.0
				target_encryption_version = EncryptionTypes::V0_0;
				break;
			}
		}

		break;

	case EncryptionTypes::V0_0:
		// without an explicit storage version, new files get the default on creation and existing files keep theirs
		break;
	default:
		throw InvalidConfigurationException("Encryption version is not set");
	}

	encryption_version = target_encryption_version;
}

void StorageOptions::Initialize(Context &context, unordered_map<string, Value> &options) {
	string storage_version_user_provided = "";
	for (auto &entry : options) {
		if (entry.first == "block_size") {
			// Extract the block allocation size. This is NOT the actual memory available on a block (block_size),
			// even though the corresponding option we expose to the user is called "block_size".
			block_alloc_size = entry.second.GetValue<uint64_t>();
		} else if (entry.first == "encryption_key") {
			// check the type of the key
			auto type = entry.second.type();
			if (type.id() != LogicalTypeId::VARCHAR) {
				throw BinderException("\"%s\" is not a valid key. A key must be of type VARCHAR",
				                      entry.second.ToString());
			} else if (entry.second.GetValue<string>().empty()) {
				throw BinderException("Not a valid key. A key cannot be empty");
			}
			user_key = make_shared_ptr<string>(StringValue::Get(entry.second.CastAs(context, LogicalType::BLOB)));
			block_header_size = DEFAULT_ENCRYPTION_BLOCK_HEADER_SIZE;
			encryption = true;
		} else if (entry.first == "encryption_cipher") {
			auto parsed_cipher = EncryptionTypes::StringToCipher(entry.second.ToString());
			if (parsed_cipher != EncryptionTypes::CipherType::GCM &&
			    parsed_cipher != EncryptionTypes::CipherType::CTR) {
				throw BinderException("\"%s\" is not a valid cipher. Try 'GCM' or 'CTR'.", entry.second.ToString());
			}
			encryption_cipher = parsed_cipher;
		} else if (entry.first == "row_group_size") {
			row_group_size = entry.second.GetValue<uint64_t>();
		} else if (entry.first == "storage_version") {
			storage_version_user_provided = entry.second.ToString();
			storage_version = StorageCompatibility::FromString(storage_version_user_provided).storage_version;
		} else if (entry.first == "compress") {
			if (entry.second.CastAs(context, LogicalType::BOOLEAN).GetValue<bool>()) {
				compress_in_memory = CompressInMemory::COMPRESS;
			} else {
				compress_in_memory = CompressInMemory::DO_NOT_COMPRESS;
			}
		} else if (entry.first == "debug_encryption_version") {
			encryption_version = EncryptionTypes::StringToVersion(entry.second.ToString());
		} else if (entry.first == "io_mode") {
			auto io_mode_str = StringUtil::Upper(entry.second.ToString());
			if (io_mode_str == "BUFFERED_IO") {
				io_mode = FileIOMode::BUFFERED_IO;
			} else if (io_mode_str == "MMAP") {
				io_mode = FileIOMode::MMAP;
			} else if (io_mode_str == "DIRECT_IO") {
				io_mode = FileIOMode::DIRECT_IO;
			} else {
				throw BinderException(
				    "Unrecognized IO_MODE \"%s\". Valid values are 'BUFFERED_IO', 'MMAP', or 'DIRECT_IO'.",
				    entry.second.ToString());
			}
		} else if (entry.first == "mmap_reserve_size") {
			const auto reserve_size = DBConfig::ParseMemoryLimitOrMaximum(entry.second.ToString());
			if (reserve_size > NumericCast<idx_t>(NumericLimits<int64_t>::Maximum())) {
				throw BinderException("MMAP_RESERVE_SIZE \"%s\" is out of range", entry.second.ToString());
			}
			mmap_reserve_size = reserve_size;
		} else {
			throw BinderException("Unrecognized option for attach \"%s\"", entry.first);
		}
	}
	// erase encryption settings
	options.erase("encryption_key");
	options.erase("encryption_cipher");
	if (encryption) {
		SetEncryptionVersion(storage_version_user_provided);
	}
}

StorageManager::StorageManager(AttachedDatabase &db, string path_p, AttachOptions &options)
    : db(db), path(std::move(path_p)), read_only(options.access_mode == AccessMode::READ_ONLY), wal_size(0),
      prefetched_file(std::move(options.prefetched)) {
	if (path.empty()) {
		path = IN_MEMORY_PATH;
		return;
	}
	auto &fs = FileSystem::Get(db);
	path = fs.ExpandPath(path);

	auto &services = db.GetContext();
	storage_options.Initialize(services, options.options);
}

StorageManager::~StorageManager() {
}

unique_ptr<StorageManager> StorageManager::Create(AttachedDatabase &db, string path, AttachOptions &options) {
	if (path.empty() || FileSystem::Get(db).ExpandPath(path) == IN_MEMORY_PATH) {
		return make_uniq<InMemoryStorageManager>(db, std::move(path), options);
	}
	auto create_storage = DBConfig::Get(db).GetDatabaseFileStorage();
	if (!create_storage) {
		throw InvalidInputException("Cannot open database \"%s\": no storage for DuckDB database files is registered",
		                            path);
	}
	return create_storage(db, std::move(path), options);
}

StorageManager &StorageManager::Get(AttachedDatabase &db) {
	return db.GetStorageManager();
}
StorageManager &StorageManager::Get(Catalog &catalog) {
	return StorageManager::Get(catalog.GetAttached());
}

DatabaseInstance &StorageManager::GetDatabase() {
	return db.GetDatabase();
}

idx_t StorageManager::GetWALSize() {
	return wal_size;
}

void StorageManager::AddWALSize(idx_t size) {
	wal_size += size;
}

void StorageManager::SetWALSize(idx_t size) {
	wal_size = size;
}

void StorageManager::MarkBufferedIndexReplays() {
	buffered_index_replays = true;
}

bool StorageManager::HasBufferedIndexReplays() const {
	return buffered_index_replays;
}

idx_t StorageManager::GetWALEntriesCount() const {
	return wal_entries_count;
}

void StorageManager::ResetWALEntriesCount() {
	wal_entries_count = 0;
}

void StorageManager::IncrementWALEntriesCount() {
	wal_entries_count++;
}

optional_ptr<WriteAheadLog> StorageManager::GetWAL() {
	if (InMemory() || read_only || !load_complete) {
		return nullptr;
	}
	return wal.get();
}

// comparison used to see whether the storage version is compatible
bool StorageManager::TargetAtLeastVersion(StorageVersion target_version, idx_t storage_version) {
	if (storage_version < static_cast<idx_t>(target_version)) {
		// storage version is lower then required storage version
		return false;
	}
	return true;
}

// comparison used to see whether the storage version is compatible
bool StorageManager::IsPriorToVersion(StorageVersion target_version, StorageVersion storage_version) {
	if (storage_version < target_version) {
		// storage version is lower then required storage version
		return true;
	}
	return false;
}

bool StorageManager::TargetAtLeastVersion(StorageVersion target_version, StorageVersion storage_version) {
	if (storage_version < target_version) {
		// storage version is lower then required storage version
		return false;
	}
	return true;
}

//! The argument types recorded in the signature of an AGGREGATE_STATE type (see EncodeStateParameters)
static vector<LogicalType> AggregateStateArgumentTypes(const LogicalType &state_type) {
	vector<LogicalType> result;
	auto ext_info = state_type.GetExtensionInfo();
	if (!ext_info) {
		return result;
	}
	auto entry = ext_info->properties.find("parameters");
	if (entry == ext_info->properties.end() || entry->second.IsNull() ||
	    entry->second.type().id() != LogicalTypeId::LIST) {
		return result;
	}
	for (auto &parameter : ListValue::GetChildren(entry->second)) {
		if (parameter.IsNull()) {
			continue;
		}
		if (parameter.type().id() == LogicalTypeId::TYPE) {
			result.push_back(TypeValue::GetType(parameter));
		} else if (parameter.type().id() == LogicalTypeId::STRUCT) {
			// a (type, value) pair of a parameter bound to a constant
			auto &children = StructValue::GetChildren(parameter);
			if (!children.empty() && !children[0].IsNull() && children[0].type().id() == LogicalTypeId::TYPE) {
				result.push_back(TypeValue::GetType(children[0]));
			}
		}
	}
	return result;
}

static string UnsupportedAtStorageVersion(AttachedDatabase &db, StorageVersion storage_version, const string &what,
                                          StorageVersion required) {
	return StringUtil::Format("%s are not supported in storage versions prior to %s (database %s is using storage "
	                          "version %s)",
	                          what, GetStorageVersionName(required, false), db.GetName(),
	                          GetStorageVersionName(storage_version, false));
}

static string WideDecimalUnsupportedReason(AttachedDatabase &db, StorageVersion storage_version,
                                           const string &subject) {
	auto what = StringUtil::Format("DECIMAL %s wider than %d digits", subject, Decimal::MAX_WIDTH_INT128);
	return UnsupportedAtStorageVersion(db, storage_version, what, Decimal::WIDE_VERSION_ADDED);
}

bool StorageManager::ContainsWideDecimal(const LogicalType &logical_type) {
	return TypeVisitor::Contains(logical_type, [&](const LogicalType &type) {
		if (type.IsAggregateState()) {
			for (auto &argument_type : AggregateStateArgumentTypes(type)) {
				if (ContainsWideDecimal(argument_type)) {
					return true;
				}
			}
			return false;
		}
		return type.id() == LogicalTypeId::DECIMAL && Decimal::IsWide(DecimalType::GetWidth(type));
	});
}

string StorageManager::GetUnsupportedPriorToVersionReason(const string &what, StorageVersion required) const {
	D_ASSERT(IsPriorToVersion(required, GetStorageVersion()));
	return UnsupportedAtStorageVersion(db, GetStorageVersion(), what, required);
}

string StorageManager::GetUnsupportedTypeReason(const LogicalType &logical_type) const {
	const auto storage_version = GetStorageVersion();
	auto unsupported = [&](const string &what, StorageVersion required) {
		return UnsupportedAtStorageVersion(db, storage_version, what, required);
	};
	string reason;
	TypeVisitor::Contains(logical_type, [&](const LogicalType &type) {
		if (type.IsAggregateState()) {
			if (storage_version < StorageVersion::V2_0_0) {
				reason = unsupported("Aggregate state columns", StorageVersion::V2_0_0);
				return true;
			}
			// the argument types of the aggregate are stored with the state
			for (auto &argument_type : AggregateStateArgumentTypes(type)) {
				reason = GetUnsupportedTypeReason(argument_type);
				if (!reason.empty()) {
					return true;
				}
			}
			return false;
		}
		switch (type.id()) {
		case LogicalTypeId::STRUCT:
			if (storage_version < StorageVersion::V2_0_0 && StructType::GetChildCount(type) == 0) {
				reason = unsupported("Empty STRUCT columns", StorageVersion::V2_0_0);
			} else if (storage_version < EMPTY_MEMBER_NAMES_VERSION_ADDED && IsLoaded() &&
			           StructType::AllUnnamed(StructType::GetChildTypes(type))) {
				// older engines read a STRUCT with only empty member names as a TUPLE
				reason = unsupported("STRUCT columns with only empty member names", EMPTY_MEMBER_NAMES_VERSION_ADDED);
			} else if (storage_version < StorageVersion::V2_0_0 && IsLoaded() &&
			           StructType::GetChildName(type, 0).empty()) {
				// v1.x engines read a STRUCT whose first member name is empty as unnamed
				reason = unsupported("STRUCT columns with an empty first member name", StorageVersion::V2_0_0);
			}
			break;
		case LogicalTypeId::TUPLE:
			// TUPLEs are stored as unnamed STRUCTs, which older engines reject; the unnamed STRUCTs of an older file
			// are deserialized as TUPLE while loading and must stay attachable
			if (storage_version < StorageVersion::V2_0_0 && IsLoaded()) {
				reason = unsupported("TUPLE columns", StorageVersion::V2_0_0);
			}
			break;
		case LogicalTypeId::DECIMAL:
			// decimals wider than 38 digits are stored as BIGNUM blobs, which older engines cannot read
			if (storage_version < Decimal::WIDE_VERSION_ADDED && Decimal::IsWide(DecimalType::GetWidth(type))) {
				reason = WideDecimalUnsupportedReason(db, storage_version, "columns");
			}
			break;
		case LogicalTypeId::VARIANT:
			if (storage_version < Variant::VERSION_ADDED) {
				reason = unsupported("VARIANT columns", Variant::VERSION_ADDED);
			}
			break;
		case LogicalTypeId::GEOMETRY:
			if (GeoType::HasCRS(type) && storage_version < Geometry::VERSION_ADDED) {
				auto required = GetStorageVersionName(Geometry::VERSION_ADDED, false);
				auto current = GetStorageVersionName(storage_version, false);

				// TODO: Turn this into a hard error
				auto &logger = Logger::Get(db.GetDatabase());
				logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_WARNING,
				                "GEOMETRY columns with coordinate reference system identifiers are not supported in "
				                "storage versions prior "
				                "to %s (database %s is using storage version %s). CRS will not be persisted.",
				                required, db.GetName(), current);
			}
			break;
		case LogicalTypeId::GEOGRAPHY:
			if (storage_version < Geometry::GEOGRAPHY_VERSION_ADDED) {
				reason = unsupported("GEOGRAPHY columns", Geometry::GEOGRAPHY_VERSION_ADDED);
			}
			break;
		default:
			break;
		}
		return !reason.empty();
	});
	return reason;
}

void StorageManager::CheckTypeIsSupported(const LogicalType &type) const {
	auto reason = GetUnsupportedTypeReason(type);
	if (!reason.empty()) {
		throw InvalidInputException(reason);
	}
}

string StorageManager::GetUnsupportedDecimalWidthReason(const LogicalType &type, const string &subject) const {
	const auto storage_version = GetStorageVersion();
	if (storage_version >= Decimal::WIDE_VERSION_ADDED || !ContainsWideDecimal(type)) {
		return string();
	}
	return WideDecimalUnsupportedReason(db, storage_version, subject);
}

void StorageManager::CheckDecimalWidthIsSupported(const LogicalType &type, const string &subject) const {
	auto reason = GetUnsupportedDecimalWidthReason(type, subject);
	if (!reason.empty()) {
		throw InvalidInputException(reason);
	}
}

void StorageManager::CheckExpressionDecimalsAreSupported(const ParsedExpression &expression) const {
	if (GetStorageVersion() >= StorageVersion::V2_0_0) {
		// from v2.0.0 on a CAST stores its target as a type expression, which the reading engine binds itself
		return;
	}
	// a work list instead of recursion, the expression tree is user data
	vector<reference<const ParsedExpression>> work;
	work.emplace_back(expression);
	while (!work.empty()) {
		auto &expr = work.back().get();
		work.pop_back();
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::CAST:
			CheckDecimalWidthIsSupported(UnboundType::TryDefaultBind(expr.Cast<CastExpression>().TargetType()),
			                             "casts");
			break;
		case ExpressionClass::SUBQUERY:
			CheckQueryDecimalsAreSupported(*expr.Cast<SubqueryExpression>().Subquery()->node);
			break;
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expr,
		                                            [&](const ParsedExpression &child) { work.emplace_back(child); });
	}
}

void StorageManager::CheckQueryDecimalsAreSupported(QueryNode &node) const {
	if (GetStorageVersion() >= StorageVersion::V2_0_0) {
		return;
	}
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &child) { CheckExpressionDecimalsAreSupported(*child); });
}

bool StorageManager::ContainsAllEmptyNamesStruct(const LogicalType &type) {
	return TypeVisitor::Contains(type, [](const LogicalType &child) {
		return child.id() == LogicalTypeId::STRUCT && child.HasParameters() &&
		       StructType::AllUnnamed(StructType::GetChildTypes(child));
	});
}

//! A set but empty name, which older engines read back as an absent one
static bool IsEmptyName(const Identifier &name) {
	return name.IsSet() && name.empty();
}

static bool HasEmptyName(const vector<Identifier> &names) {
	for (auto &name : names) {
		if (IsEmptyName(name)) {
			return true;
		}
	}
	return false;
}

static bool HasEmptyName(const QualifiedColumnName &name) {
	return IsEmptyName(name.catalog) || IsEmptyName(name.schema) || IsEmptyName(name.table) || IsEmptyName(name.column);
}

static bool HasEmptyArgumentName(const vector<FunctionArgument> &arguments) {
	for (auto &argument : arguments) {
		if (argument.HasName() && argument.GetName().empty()) {
			return true;
		}
	}
	return false;
}

//! Whether the function is a union_extract or struct_extract with an empty constant key, which older engines reject
static bool HasEmptyExtractKey(const FunctionExpression &function) {
	auto &name = function.FunctionName();
	if (!(name == "union_extract" || name == "struct_extract")) {
		return false;
	}
	// the key is the last argument, a method call such as u.union_extract('') holds only the key
	auto &arguments = function.GetArguments();
	if (arguments.empty() || arguments.size() > 2 ||
	    arguments.back().GetExpression().GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto &literal = arguments.back().GetExpression().Cast<ConstantExpression>().GetLiteral();
	return literal.kind == LiteralKind::STRING && literal.text.empty();
}

//! Whether the expression itself (not its children) holds an empty alias, member, column or argument name, or an
//! empty literal extract key when checking those
static bool HasEmptyName(const ParsedExpression &expr, bool check_extract_keys) {
	if (IsEmptyName(expr.GetAlias())) {
		return true;
	}
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		return HasEmptyArgumentName(function.GetArguments()) || (check_extract_keys && HasEmptyExtractKey(function));
	}
	case ExpressionClass::WINDOW:
		return HasEmptyArgumentName(expr.Cast<WindowExpression>().GetArguments());
	case ExpressionClass::COLUMN_REF:
		return HasEmptyName(expr.Cast<ColumnRefExpression>().ColumnNames());
	case ExpressionClass::STAR: {
		auto &star = expr.Cast<StarExpression>();
		if (IsEmptyName(star.RelationName())) {
			return true;
		}
		for (auto &excluded : star.ExcludeList()) {
			if (HasEmptyName(excluded)) {
				return true;
			}
		}
		for (auto &replaced : star.ReplaceList()) {
			if (IsEmptyName(replaced.first)) {
				return true;
			}
		}
		for (auto &renamed : star.RenameList()) {
			if (HasEmptyName(renamed.first) || IsEmptyName(renamed.second)) {
				return true;
			}
		}
		return false;
	}
	default:
		return false;
	}
}

void StorageManager::ThrowEmptyMemberNamesNotSupported() const {
	throw InvalidInputException(GetUnsupportedPriorToVersionReason("Empty STRUCT member names in stored expressions",
	                                                               EMPTY_MEMBER_NAMES_VERSION_ADDED));
}

void StorageManager::CheckEmptyMemberNamesAreSupported(const LogicalType &type, const string &subject,
                                                       bool read_as_cast) const {
	if (GetStorageVersion() >= EMPTY_MEMBER_NAMES_VERSION_ADDED) {
		return;
	}
	// an unbound type is stored as its type expression, so its empty member names are aliases
	TypeVisitor::Contains(type, [&](const LogicalType &child) {
		if (child.id() == LogicalTypeId::UNBOUND) {
			CheckExpressionEmptyMemberNamesAreSupported(*UnboundType::GetTypeExpression(child));
		}
		return false;
	});
	if (read_as_cast && TypeExpression::HasEmptyMemberName(type)) {
		// older engines bind the type of a cast through a type expression, which loses empty member names
		throw InvalidInputException(GetUnsupportedPriorToVersionReason(
		    StringUtil::Format("STRUCT or UNION %s with empty member names", subject),
		    EMPTY_MEMBER_NAMES_VERSION_ADDED));
	}
	if (ContainsAllEmptyNamesStruct(type)) {
		throw InvalidInputException(GetUnsupportedPriorToVersionReason(
		    StringUtil::Format("STRUCT %s with only empty member names", subject), EMPTY_MEMBER_NAMES_VERSION_ADDED));
	}
	// v1.x engines read a STRUCT whose first member name is empty as unnamed
	if (GetStorageVersion() < StorageVersion::V2_0_0 && TypeVisitor::Contains(type, [](const LogicalType &child) {
		    return child.id() == LogicalTypeId::STRUCT && child.HasParameters() &&
		           StructType::GetChildCount(child) > 0 && StructType::GetChildName(child, 0).empty();
	    })) {
		throw InvalidInputException(GetUnsupportedPriorToVersionReason(
		    StringUtil::Format("STRUCT %s with an empty first member name", subject), StorageVersion::V2_0_0));
	}
}

void StorageManager::CheckExpressionEmptyMemberNamesAreSupported(const ParsedExpression &expression,
                                                                 bool check_extract_keys) const {
	if (GetStorageVersion() >= EMPTY_MEMBER_NAMES_VERSION_ADDED) {
		return;
	}
	// a work list instead of recursion, the expression tree is user data
	vector<reference<const ParsedExpression>> work;
	// the cast targets are checked last, so their empty member names are first reported as names
	vector<reference<const TypeExpression>> cast_targets;
	work.emplace_back(expression);
	while (!work.empty()) {
		auto &expr = work.back().get();
		work.pop_back();
		if (HasEmptyName(expr, check_extract_keys)) {
			ThrowEmptyMemberNamesNotSupported();
		}
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::CAST: {
			auto &cast = expr.Cast<CastExpression>();
			cast_targets.emplace_back(cast.TargetType());
			// the target's STRUCT member names are the aliases of the type expression's children
			work.emplace_back(cast.TargetType());
			break;
		}
		case ExpressionClass::SUBQUERY:
			CheckQueryEmptyMemberNamesAreSupported(*expr.Cast<SubqueryExpression>().Subquery()->node,
			                                       check_extract_keys);
			break;
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expr,
		                                            [&](const ParsedExpression &child) { work.emplace_back(child); });
	}
	for (auto &target : cast_targets) {
		CheckEmptyMemberNamesAreSupported(UnboundType::TryDefaultBind(target.get()), "casts");
	}
}

//! Whether the table reference itself (not its children) holds an empty column or pivot name
static bool HasEmptyName(const TableRef &ref) {
	if (HasEmptyName(ref.column_name_alias)) {
		return true;
	}
	switch (ref.type) {
	case TableReferenceType::JOIN:
		return HasEmptyName(ref.Cast<JoinRef>().using_columns);
	case TableReferenceType::EXPRESSION_LIST:
		return HasEmptyName(ref.Cast<ExpressionListRef>().expected_names);
	case TableReferenceType::PIVOT: {
		auto &pivot = ref.Cast<PivotRef>();
		if (HasEmptyName(pivot.unpivot_names) || HasEmptyName(pivot.groups)) {
			return true;
		}
		for (auto &column : pivot.pivots) {
			if (HasEmptyName(column.unpivot_names)) {
				return true;
			}
			for (auto &entry : column.entries) {
				if (IsEmptyName(entry.alias)) {
					return true;
				}
			}
		}
		return false;
	}
	default:
		return false;
	}
}

//! Whether the query node itself (not its children) holds an empty CTE alias or target column name
static bool HasEmptyName(const QueryNode &node) {
	for (auto &entry : node.cte_map.map) {
		if (HasEmptyName(entry.second->aliases)) {
			return true;
		}
	}
	switch (node.type) {
	case QueryNodeType::RECURSIVE_CTE_NODE: {
		auto &cte = node.Cast<RecursiveCTENode>();
		return HasEmptyName(cte.aliases);
	}
	case QueryNodeType::INSERT_QUERY_NODE:
		return HasEmptyName(node.Cast<InsertQueryNode>().columns);
	case QueryNodeType::UPDATE_QUERY_NODE: {
		auto &update = node.Cast<UpdateQueryNode>();
		return update.set_info && HasEmptyName(update.set_info->columns);
	}
	default:
		return false;
	}
}

void StorageManager::CheckQueryEmptyMemberNamesAreSupported(QueryNode &node, bool check_extract_keys) const {
	if (GetStorageVersion() >= EMPTY_MEMBER_NAMES_VERSION_ADDED) {
		return;
	}
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    node,
	    [&](unique_ptr<ParsedExpression> &child) {
		    CheckExpressionEmptyMemberNamesAreSupported(*child, check_extract_keys);
	    },
	    [&](TableRef &ref) {
		    if (HasEmptyName(ref)) {
			    ThrowEmptyMemberNamesNotSupported();
		    }
	    },
	    [&](QueryNode &child) {
		    if (HasEmptyName(child)) {
			    ThrowEmptyMemberNamesNotSupported();
		    }
	    });
}

void StorageManager::CheckBoundEmptyMemberNamesAreSupported(const Binder &binder) const {
	if (GetStorageVersion() >= EMPTY_MEMBER_NAMES_VERSION_ADDED) {
		return;
	}
	if (binder.ExtractsEmptyMemberName()) {
		ThrowEmptyMemberNamesNotSupported();
	}
}

void StorageManager::CheckViewEmptyMemberNamesAreSupported(const CreateViewInfo &info, bool check_extract_keys) const {
	if (GetStorageVersion() >= EMPTY_MEMBER_NAMES_VERSION_ADDED) {
		return;
	}
	if (HasEmptyName(info.aliases)) {
		ThrowEmptyMemberNamesNotSupported();
	}
	if (info.query) {
		CheckQueryEmptyMemberNamesAreSupported(*info.query->node, check_extract_keys);
	}
}

//! Calls the callback for every query node of the query that the view, macro or trigger to create stores
static void EnumerateStoredQueryNodes(const CreateInfo &info, const std::function<void(QueryNode &)> &callback) {
	switch (info.type) {
	case CatalogType::VIEW_ENTRY: {
		auto &view = info.Cast<CreateViewInfo>();
		if (view.query) {
			ParsedExpressionIterator::EnumerateQueryNodes(*view.query->node, callback);
		}
		break;
	}
	case CatalogType::MACRO_ENTRY:
		for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
			ParsedExpressionIterator::EnumerateQueryNodes(*macro->Cast<ScalarMacroFunction>().expression, callback);
		}
		break;
	case CatalogType::TABLE_MACRO_ENTRY:
		for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
			ParsedExpressionIterator::EnumerateQueryNodes(*macro->Cast<TableMacroFunction>().query_node, callback);
		}
		break;
	case CatalogType::TRIGGER_ENTRY: {
		auto &trigger = info.Cast<CreateTriggerInfo>();
		if (trigger.trigger_action) {
			ParsedExpressionIterator::EnumerateQueryNodes(*trigger.trigger_action, callback);
		}
		break;
	}
	default:
		break;
	}
}

void StorageManager::CheckLimitByIsSupported(const CreateInfo &info) const {
	// the entries of the database itself are created while it loads
	if (info.temporary || !load_complete || GetStorageVersion() >= LIMIT_BY_VERSION_ADDED) {
		return;
	}
	EnumerateStoredQueryNodes(info, [&](QueryNode &node) {
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::LIMIT_BY_MODIFIER) {
				throw InvalidInputException(
				    GetUnsupportedPriorToVersionReason("LIMIT BY clauses in stored queries", LIMIT_BY_VERSION_ADDED));
			}
		}
	});
}

void StorageManager::CheckScopedMacrosAreSupported(const CreateInfo &info) const {
	// the entries of the database itself are created while it loads, and an in-memory database stores nothing
	if (info.temporary || !load_complete || InMemory() || GetStorageVersion() >= SCOPED_MACROS_VERSION_ADDED) {
		return;
	}
	EnumerateStoredQueryNodes(info, [&](QueryNode &node) {
		if (!node.cte_map.macros.empty()) {
			throw InvalidInputException(
			    GetUnsupportedPriorToVersionReason("Macros in WITH clauses", SCOPED_MACROS_VERSION_ADDED));
		}
	});
}

bool StorageManager::HasWAL() const {
	if (InMemory() || read_only || !load_complete) {
		return false;
	}
	return true;
}

unique_lock<mutex> StorageManager::GetCommitLock() {
	return unique_lock<mutex>(commit_lock);
}

string StorageManager::GetWALPath(const string &suffix) {
	return Path::AddSuffixToPath(path, suffix);
}

string StorageManager::GetCheckpointWALPath() {
	return GetWALPath(".wal.checkpoint");
}

string StorageManager::GetRecoveryWALPath() {
	return GetWALPath(".wal.recovery");
}

bool StorageManager::InMemory() const {
	D_ASSERT(!path.empty());
	return path == IN_MEMORY_PATH;
}

void StorageManager::Destroy() {
}

inline void ClearUserKey(shared_ptr<string> const &encryption_key) {
	if (encryption_key && !encryption_key->empty()) {
		duckdb_mbedtls::MbedTlsWrapper::AESStateMBEDTLS::SecureClearData(data_ptr_cast(&(*encryption_key)[0]),
		                                                                 encryption_key->size());
		encryption_key->clear();
	}
}

void StorageManager::Initialize(Context &context) {
	bool in_memory = InMemory();
	if (in_memory && read_only) {
		throw CatalogException("Cannot launch in-memory database in read-only mode!");
	}

	// Create or load the database from disk, if not in-memory mode.
	LoadDatabase(context);

	if (storage_options.encryption) {
		ClearUserKey(storage_options.user_key);
	}
}

class DuckTableIOManager : public TableIOManager {
public:
	explicit DuckTableIOManager(BlockManager &block_manager, idx_t row_group_size)
	    : block_manager(block_manager), row_group_size(row_group_size) {
	}

	BlockManager &block_manager;
	idx_t row_group_size;

public:
	BlockManager &GetIndexBlockManager() override {
		return block_manager;
	}
	BlockManager &GetBlockManagerForRowData() override {
		return block_manager;
	}
	MetadataManager &GetMetadataManager() override {
		return block_manager.GetMetadataManager();
	}
	idx_t GetRowGroupSize() const override {
		return row_group_size;
	}
};

DuckStorageManager::DuckStorageManager(AttachedDatabase &db, string path, AttachOptions &options)
    : StorageManager(db, std::move(path), options) {
}

void DuckStorageManager::InitializeTableIOManager(idx_t row_group_size) {
	table_io_manager = make_uniq<DuckTableIOManager>(*block_manager, row_group_size);
}

bool DuckStorageManager::IsCheckpointClean(MetaBlockPointer checkpoint_id) {
	return block_manager->IsRootBlock(checkpoint_id);
}

//! The storage of the tables, which outlives their catalog entries: a commit after the scan can destroy those.
static vector<shared_ptr<DataTable>> GetCommittedTables(AttachedDatabase &db) {
	vector<shared_ptr<DataTable>> tables;
	auto &catalog = Catalog::GetCatalog(db).Cast<DuckCatalog>();
	auto bound = VisibilityBound::AllCommitted();
	catalog.ScanSchemas(bound, [&](DuckSchemaEntry &schema) {
		schema.Scan(CatalogType::TABLE_ENTRY, bound, [&](CatalogEntry &entry) {
			if (!entry.internal && entry.type == CatalogType::TABLE_ENTRY) {
				tables.push_back(entry.Cast<DuckTableEntry>().GetStorage().shared_from_this());
			}
		});
	});
	return tables;
}

static vector<shared_ptr<DataTable>> GetTablesWithUnboundIndexes(AttachedDatabase &db) {
	// Don't take index locks inside the catalog scan: concurrent binds take them in the opposite order.
	vector<shared_ptr<DataTable>> result;
	for (auto &table : GetCommittedTables(db)) {
		if (table->GetDataTableInfo()->GetIndexes().HasUnbound()) {
			result.push_back(table);
		}
	}
	return result;
}

static ErrorData TryBindIndexes(DataTableInfo &info, ClientContext &context) {
	try {
		info.BindIndexes(context);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (Exception::InvalidatesDatabase(error.Type()) || error.Type() == ExceptionType::INTERNAL) {
			throw;
		}
		return error;
	}
	return ErrorData();
}

static bool HasBufferedReplays(const vector<shared_ptr<DataTable>> &tables) {
	for (auto &table : tables) {
		if (table->GetDataTableInfo()->GetIndexes().HasBufferedReplays()) {
			return true;
		}
	}
	return false;
}

bool DuckStorageManager::BindIndexesForCheckpoint(optional_ptr<ClientContext> checkpoint_context,
                                                  bool explicit_checkpoint) {
	// Explicit checkpoints also bind indexes without buffered replays, so that their tables can be vacuumed.
	if (!buffered_index_replays && !explicit_checkpoint) {
		return true;
	}
	auto tables = GetTablesWithUnboundIndexes(db);
	if (tables.empty()) {
		buffered_index_replays = false;
		return true;
	}

	// Shutdown and DETACH do not bind.
	if (!checkpoint_context) {
		buffered_index_replays = HasBufferedReplays(tables);
		return !buffered_index_replays;
	}

	auto checkpoint_sleep_ms = Settings::Get<DebugCheckpointSleepMsSetting>(db.GetDatabase());
	if (checkpoint_sleep_ms > 0) {
		ThreadUtil::SleepMs(checkpoint_sleep_ms);
	}

	// Read-only: a concurrent FORCE CHECKPOINT holds start_transaction_lock while waiting for this checkpoint.
	auto &transaction = checkpoint_context->transaction;
	transaction.BeginTransaction();
	transaction.SetReadOnly();

	// Indexes with buffered replays must be bound, otherwise the checkpoint would lose these operations.
	ErrorData failure;
	string failed_table;
	for (auto &table : tables) {
		auto &info = *table->GetDataTableInfo();
		if (!explicit_checkpoint && !info.GetIndexes().HasBufferedReplays()) {
			continue;
		}
		auto error = TryBindIndexes(info, *checkpoint_context);
		// A failed bind only matters if it leaves buffered replays behind.
		if (error.HasError() && info.GetIndexes().HasBufferedReplays()) {
			failure = std::move(error);
			failed_table = info.GetTableName().GetIdentifierName();
			break;
		}
	}
	// End the bind transaction: the checkpoint transaction runs on the same connection.
	transaction.Rollback(nullptr);

	if (failure.HasError()) {
		auto message = StringUtil::Format("an index on table \"%s\" has buffered operations and cannot be bound: %s",
		                                  failed_table, failure.RawMessage());
		if (explicit_checkpoint) {
			throw Exception(failure.Type(), "Cannot CHECKPOINT: " + message);
		}
		// FIXME: every commit that triggers an automatic checkpoint retries the bind until it succeeds
		DUCKDB_LOG_WARNING(db.GetDatabase(), "Skipped the checkpoint of database %s and kept its write-ahead log: %s",
		                   db.GetName(), message);
		return false;
	}
	buffered_index_replays = false;
	return true;
}

void DuckStorageManager::CreateCheckpoint(Context &context, CheckpointOptions options,
                                          optional_ptr<ClientContext> client_context) {
	if (read_only || !load_complete) {
		return;
	}
	// A checkpoint is no work of the query that triggered it, so its task executors stay off that query's driver
	Executor::TaskScope no_query_task(nullptr);
	StorageLockKey vacuum_lock;
	if (options.type != CheckpointType::CONCURRENT_CHECKPOINT) {
		auto &transaction_manager = GetAttached().GetTransactionManager().Cast<DuckTransactionManager>();
		vacuum_lock = transaction_manager.TryGetVacuumLock();
		if (!vacuum_lock) {
			if (options.type == CheckpointType::FULL_CHECKPOINT) {
				options.type = CheckpointType::CONCURRENT_CHECKPOINT;
			} else {
				// nothing to do
				return;
			}
		}
	}

	if (db.GetStorageExtension()) {
		db.GetStorageExtension()->OnCheckpointStart(db, options);
	}

	auto &config = DBConfig::Get(db);
	// We only need to checkpoint if there is anything in the WAL.
	auto wal_size = GetWALSize();
	auto should_checkpoint = wal_size > 0 || Settings::Get<DebugForceCheckpointSetting>(config) ||
	                         options.action == CheckpointAction::ALWAYS_CHECKPOINT;
	// Shared by the index binds before the checkpoint and by the checkpoint transaction.
	unique_ptr<Connection> checkpoint_connection;
	optional_ptr<ClientContext> checkpoint_context;
	if (should_checkpoint && context.IsClient()) {
		checkpoint_connection = make_uniq<Connection>(Connection::CreateInternal(db.GetDatabase()));
		checkpoint_context = checkpoint_connection->context.get();
	}
	// Bind before the checkpoint starts: a failure after that invalidates the database.
	if (should_checkpoint && !BindIndexesForCheckpoint(checkpoint_context, client_context != nullptr)) {
		should_checkpoint = false;
	}

	if (should_checkpoint) {
		try {
			// Start timing the checkpoint.
			auto profiler = context.TryGetQueryProfiler();
			MetricsTimer timer;
			if (profiler) {
				timer = profiler->StartTimer<MetricStorageCheckpointLatency>();
			}

			// Write the checkpoint.
			auto checkpointer = CreateCheckpointWriter(context, options, checkpoint_context);
			checkpointer->CreateCheckpoint();
			timer.EndTimer();

		} catch (std::exception &ex) {
			ErrorData error(ex);
			if (!db.SupportsScopedInvalidation()) {
				ValidChecker::Invalidate(db.GetDatabase(), error.RawMessage());
				throw FatalException("Failed to create checkpoint because of error: %s", error.RawMessage());
			}
			// A non-initial database can be detached and reattached, so scope invalidation to this db.
			db.Invalidate("checkpointing failed", error.RawMessage());
			throw IOException("Checkpoint failed for database %s. The database has been invalidated. Original "
			                  "error: %s",
			                  db.GetName(), error.RawMessage());
		}
	}

	if (db.GetStorageExtension()) {
		db.GetStorageExtension()->OnCheckpointEnd(db, options);
	}
}

void DuckStorageManager::Destroy() {
	if (!load_complete) {
		return;
	}
	for (auto &table : GetCommittedTables(db)) {
		table->Destroy();
	}
}

vector<MetadataBlockInfo> DuckStorageManager::GetMetadataInfo() {
	auto &metadata_manager = block_manager->GetMetadataManager();
	return metadata_manager.GetMetadataInfo();
}

bool DuckStorageManager::AutomaticCheckpoint(idx_t estimated_wal_bytes) {
	auto &config = DBConfig::Get(db).options;

	// Check size-based threshold
	auto initial_size = NumericCast<idx_t>(GetWALSize());
	idx_t expected_wal_size = initial_size + estimated_wal_bytes;
	if (expected_wal_size > config.checkpoint_wal_size) {
		return true;
	}

	// Check entry-based threshold (if enabled)
	auto entry_limit = Settings::Get<WalAutocheckpointEntriesSetting>(DBConfig::Get(db));
	if (entry_limit > 0 && GetWALEntriesCount() >= entry_limit) {
		return true;
	}

	return false;
}

shared_ptr<TableIOManager> DuckStorageManager::GetTableIOManager(BoundCreateTableInfo *info /*info*/) {
	// This is an unmanaged reference. No ref/deref overhead. Lifetime of the
	// TableIoManager follows lifetime of the StorageManager (this).
	return shared_ptr<TableIOManager>(shared_ptr<char>(nullptr), table_io_manager.get());
}

BlockManager &DuckStorageManager::GetBlockManager() {
	return *block_manager;
}

} // namespace duckdb
