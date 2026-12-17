// A V2 C API extension linked straight into the test binary. Statically linked extensions bind DuckDB's symbols at
// link time, so there is no vtable and get_api is never called -- but the entrypoint still receives a context, and it
// is DuckDB that has to supply one, since a static extension loads before any client connection exists.

#include "duckdb_cpp_extension.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace {

// The three data slots of a scalar function, one struct per slot: user data
// (set at registration), bind data (planted by bind), init data (planted by
// init). Exec reads all three.
struct Factor {
	int value;
};

// Bind data must be equality-comparable: the engine compares it when it compares expressions.
struct Offset {
	int value;
	bool operator==(const Offset &other) const {
		return value == other.value;
	}
};

void MaddBind(duckdb::cxx::ScalarFunction::BindInput &input) {
	const auto &factor = input.GetUserData<Factor>();
	input.SetBindData<Offset>(Offset {factor.value + 7});
}

void MaddInit(duckdb::cxx::ScalarFunction::InitInput &input) {
	input.SetInitData<int>(input.GetBindData<Offset>().value);
}

// out[i] = a[i] * factor + b[i] + offset
void MaddExec(duckdb::cxx::ScalarFunction::ExecInput &input) {
	const auto factor = input.GetUserData<Factor>().value;
	const auto offset = input.GetInitData<int>();
	const auto a = input.GetArg(0).GetView();
	const auto b = input.GetArg(1).GetView();
	auto result = input.GetResult();
	auto *out = static_cast<int32_t *>(result.GetDataMutable());
	const auto count = input.GetRowCount();
	for (duckdb::cxx::idx_t i = 0; i < count; i++) {
		out[i] = a.Data<int32_t>()[a.SelAt(i)] * factor + b.Data<int32_t>()[b.SelAt(i)] + offset;
	}
}

void DropEntry(duckdb::cxx::LogSink::Entry &) {
}

// Claims the single name cpp_demo_scan_target with a one-row query and declines every other name.
void ClaimDemoTarget(duckdb::cxx::ReplacementScan::Input &input) {
	const auto name = input.GetName();
	if (name.GetPart(name.GetPartCount() - 1) != "cpp_demo_scan_target") {
		return;
	}
	input.SetSubquery("SELECT 42 AS answer");
}

// cpp_demo_rows(path): the BIGINT column i holding 0, 1 and 2, whatever the path.
struct RowsState {
	bool done = false;
};

void RowsBind(duckdb::cxx::TableFunction::BindInput &input) {
	input.AddResultColumn("i", input.GetContext().GetFactory().CreateType(duckdb::cxx::LogicalTypeId::BIGINT));
}

void RowsInitGlobal(duckdb::cxx::TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<RowsState>();
}

void RowsExec(duckdb::cxx::TableFunction::ExecInput &input) {
	auto &state = input.GetGlobalState<RowsState>();
	auto vector = input.GetOutputChunk().GetVector(0);
	const duckdb::cxx::idx_t count = state.done ? 0 : 3;
	vector.SetSize(count);
	auto *data = vector.GetDataMutable<int64_t>();
	for (duckdb::cxx::idx_t row = 0; row < count; row++) {
		data[row] = static_cast<int64_t>(row);
	}
	state.done = true;
}

void DiscardBatch(duckdb::cxx::CopyFunction::CopyToBatchInput &) {
}

void DiscardFlush(duckdb::cxx::CopyFunction::CopyToFlushInput &) {
}

} // namespace

//! What registering a second storage under the tie-break offset of the first threw
std::string cpp_api_static_demo_storage_offset_error;

// A secret storage holding its secrets in memory, and a secret type to store in it.
namespace demo_storage {

using namespace duckdb::cxx;

struct DemoStore {
	std::mutex lock;
	std::map<std::string, Secret> secrets;
};

Secret CopySecret(SecretStorage::Info &info, const Secret &secret) {
	auto copy = Secret::Create(info.GetFactory());
	copy.SetType(secret.GetType()).SetProvider(secret.GetProvider()).SetName(secret.GetName());
	copy.SetStorage(secret.GetStorage()).SetPersistType(secret.GetPersistType());
	for (auto &scope : secret.GetScopes()) {
		copy.AddScope(scope);
	}
	for (auto &key : secret.GetKeys()) {
		copy.SetValue(key, *secret.GetValue(key));
		if (secret.IsKeyRedacted(key)) {
			copy.AddRedactedKey(key);
		}
	}
	return copy;
}

std::vector<Secret> StoreLookup(SecretStorage::Info &info, std::string_view, std::string_view type) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	std::vector<Secret> result;
	for (auto &entry : store.secrets) {
		if (entry.second.GetType() == type) {
			result.push_back(CopySecret(info, entry.second));
		}
	}
	return result;
}

std::vector<Secret> StoreList(SecretStorage::Info &info) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	std::vector<Secret> result;
	for (auto &entry : store.secrets) {
		result.push_back(CopySecret(info, entry.second));
	}
	return result;
}

std::optional<Secret> StoreGet(SecretStorage::Info &info, std::string_view name) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	auto entry = store.secrets.find(std::string(name));
	if (entry == store.secrets.end()) {
		return std::nullopt;
	}
	return CopySecret(info, entry->second);
}

Secret StoreStore(SecretStorage::Info &info, const Secret &secret, SecretOnConflict on_conflict) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	auto name = secret.GetName();
	auto existing = store.secrets.find(name);
	if (existing != store.secrets.end()) {
		if (on_conflict == SecretOnConflict::FAIL) {
			throw InvalidInputException("cpp_demo_store already holds " + name);
		}
		if (on_conflict == SecretOnConflict::KEEP) {
			return CopySecret(info, existing->second);
		}
		store.secrets.erase(existing);
	}
	auto stored = CopySecret(info, secret);
	// stamps what the storage saw, so the test can tell the secret went through here
	stored.SetValue("stored_persist_type", Value::Create(info.GetFactory(), varchar_t(secret.GetPersistType())));
	stored.SetValue("stored_with_context", Value::Create(info.GetFactory(), info.TryGetContext() != nullptr));
	auto result = CopySecret(info, stored);
	store.secrets.emplace(name, std::move(stored));
	return result;
}

bool StoreDrop(SecretStorage::Info &info, std::string_view name) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	return store.secrets.erase(std::string(name)) > 0;
}

void CreateDemoToken(SecretFunction::CreateInput &input) {
	auto token = input.GetInput().GetValue("token");
	if (token) {
		input.GetOutput().SetValue("token", *token).AddRedactedKey("token");
	}
}

void Register(Extension &extension, Factory &factory) {
	auto token = SecretFunction::Create(factory);
	token.SetType("cpp_demo_token").SetProvider("config").SetDefault();
	token.AddNamedParameter("token", factory.ParseType("VARCHAR")).SetCreateCallback(CreateDemoToken);
	extension.Register(token);

	// registered without a tie-break offset, so it gets the lowest free one from 100 on
	auto storage = SecretStorage::Create(factory);
	storage.SetName("cpp_demo_store")
	    .SetLookupCallback(StoreLookup)
	    .SetListCallback(StoreList)
	    .SetGetCallback(StoreGet)
	    .SetStoreCallback(StoreStore)
	    .SetDropCallback(StoreDrop)
	    .SetUserData<DemoStore>();
	extension.Register(storage);

	// a second storage asking for the offset the first one got
	try {
		auto clash = SecretStorage::Create(factory);
		clash.SetName("cpp_demo_store_clash").SetTieBreakOffset(100);
		extension.Register(clash);
	} catch (const std::exception &ex) {
		cpp_api_static_demo_storage_offset_error = ex.what();
	}
}

} // namespace demo_storage

// Database types that rewrite an attach and forward it to another type.
namespace demo_forward {

using namespace duckdb::cxx;

//! Hands the attach on to the type the `target` option names: the path gets a prefix, `drop_me` is removed and `added`
//! is added. With `twice` it forwards a second time.
void ForwardAttach(ForwardingDatabaseType::AttachInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto target = input.GetOption("target");
	if (!target) {
		// leaves the attach unforwarded
		return;
	}
	auto original = input.GetOriginalPath();
	input.SetPath("forwarded:" + input.GetPath());
	input.RemoveOption("target");
	input.RemoveOption("drop_me");
	input.SetOption("added", Value::Create(factory, varchar_t(input.GetName() + "|" + original.value_or("<none>"))));
	auto target_name = target->ToText();
	auto twice = input.GetOption("twice").has_value();
	input.Forward(target_name);
	if (twice) {
		input.Forward(target_name);
	}
}

//! Refuses every attach, describing what it was handed
void DescribeAttach(ForwardingDatabaseType::AttachInput &input) {
	auto names = input.GetOptionNames();
	std::sort(names.begin(), names.end());
	std::string description = "path=" + input.GetPath() + " options=";
	for (auto &name : names) {
		description += name + ":" + input.GetOption(name)->ToText() + ";";
	}
	description += " user_data=" + input.GetUserData<std::string>();
	throw InvalidInputException(description);
}

void Register(Extension &extension, Factory &factory) {
	auto forward = ForwardingDatabaseType::Create(factory);
	forward.SetName("cpp_demo_forward").SetAttachCallback(ForwardAttach);
	extension.Register(forward);

	auto describe = ForwardingDatabaseType::Create(factory);
	describe.SetName("cpp_demo_describe").SetAttachCallback(DescribeAttach).SetUserData<std::string>("described");
	extension.Register(describe);
}

} // namespace demo_forward

// An external resource type, described by the names of its lifecycle functions.
namespace demo_resource {

using namespace duckdb::cxx;

void Register(Extension &extension, Factory &factory) {
	auto resource = ExternalResourceType::Create(factory);
	resource.SetName("cpp_demo.thing").SetKind("storage").SetCreateFunction("cpp_demo_thing_create");
	resource.SetStatusFunction("cpp_demo_thing_status").SetListFunction("cpp_demo_thing_list");
	extension.Register(resource);
}

} // namespace demo_resource

DUCKDB_CPP_EXTENSION_ENTRYPOINT(duckdb::cxx::Extension &extension, duckdb::cxx::Context &context) {
	const auto type = context.GetFactory().ParseType("DECIMAL(18, 3)");
	context.Log(duckdb::cxx::LogLevel::LOG_INFO, "cpp_api_static_demo loaded, parsed " + type.ToText(),
	            "CppApiStaticDemo");

	// Register a scalar function through the C++ wrapper, exercising every data slot.
	const auto integer = context.GetFactory().ParseType("INTEGER");
	auto function = duckdb::cxx::ScalarFunction::Create(context.GetFactory());
	function.SetName("cpp_demo_madd");
	function.GetSignature().AddParameter("a", integer).AddParameter("b", integer).SetReturnType(integer);
	function.SetUserData<Factor>(Factor {3});
	function.SetBindCallback(MaddBind);
	function.SetInitCallback(MaddInit);
	function.SetExecCallback(MaddExec);
	extension.Register(function);

	// Register a log sink through the extension, so the listing attributes it to this extension.
	auto sink = duckdb::cxx::LogSink::Create(context.GetFactory());
	sink.SetName("cpp_demo_sink").SetWriteCallback(DropEntry);
	extension.Register(sink);

	// Register a replacement scan through the extension, so the listing attributes it to this extension.
	auto scan = duckdb::cxx::ReplacementScan::Create(context.GetFactory());
	scan.SetCallback(ClaimDemoTarget);
	extension.Register(scan);

	// Register an index type through the extension, so the listing attributes it to this extension.
	auto index_type = duckdb::cxx::IndexType::Create(context.GetFactory());
	index_type.SetName("cpp_demo_index");
	extension.Register(index_type);

	// Register a COPY TO only copy function, and one that reads COPY FROM through a table function of the extension.
	auto rows = duckdb::cxx::TableFunction::Create(context.GetFactory());
	rows.SetName("cpp_demo_rows");
	rows.GetSignature().AddParameter("path", context.GetFactory().CreateType(duckdb::cxx::LogicalTypeId::VARCHAR));
	rows.SetBindCallback(RowsBind).SetInitGlobalCallback(RowsInitGlobal).SetExecCallback(RowsExec);
	extension.Register(rows);
	auto copy_to = duckdb::cxx::CopyFunction::Create(context.GetFactory());
	copy_to.SetName("cpp_demo_copy_to").SetCopyToBatchCallback(DiscardBatch).SetCopyToFlushCallback(DiscardFlush);
	extension.Register(copy_to);
	auto copy_from = duckdb::cxx::CopyFunction::Create(context.GetFactory());
	copy_from.SetName("cpp_demo_copy_from").SetCopyFromTableFunction("cpp_demo_rows");
	extension.Register(copy_from);

	demo_storage::Register(extension, context.GetFactory());
	demo_forward::Register(extension, context.GetFactory());
	demo_resource::Register(extension, context.GetFactory());
}
