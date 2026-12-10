// A V2 C API extension linked straight into the test binary, registering the kinds of objects only an extension can:
// a secret storage, forwarding database types and an external resource type. It also takes a weak reference to its
// database, which outlives it.

#include "duckdb_cpp_extension.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace duckdb::cxx;

namespace {

//! The secrets of the demo storage, by name
struct DemoStore {
	std::mutex lock;
	std::map<std::string, Secret> secrets;
};

std::vector<Secret> CopyAll(SecretStorage::Info &info, const std::vector<const Secret *> &secrets) {
	std::vector<Secret> result;
	for (auto secret : secrets) {
		auto copy = Secret::Create(info.GetFactory());
		copy.SetType(secret->GetType()).SetProvider(secret->GetProvider()).SetName(secret->GetName());
		copy.SetStorage(secret->GetStorage()).SetPersistType(secret->GetPersistType());
		for (auto &scope : secret->GetScopes()) {
			copy.AddScope(scope);
		}
		for (auto &key : secret->GetKeys()) {
			copy.SetValue(key, *secret->GetValue(key));
			if (secret->IsKeyRedacted(key)) {
				copy.AddRedactedKey(key);
			}
		}
		result.push_back(std::move(copy));
	}
	return result;
}

std::vector<Secret> StoreLookup(SecretStorage::Info &info, std::string_view, std::string_view type) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	std::vector<const Secret *> matches;
	for (auto &entry : store.secrets) {
		if (entry.second.GetType() == type) {
			matches.push_back(&entry.second);
		}
	}
	return CopyAll(info, matches);
}

std::vector<Secret> StoreList(SecretStorage::Info &info) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	std::vector<const Secret *> all;
	for (auto &entry : store.secrets) {
		all.push_back(&entry.second);
	}
	return CopyAll(info, all);
}

std::optional<Secret> StoreGet(SecretStorage::Info &info, std::string_view name) {
	auto &store = info.GetUserData<DemoStore>();
	std::lock_guard<std::mutex> guard(store.lock);
	auto entry = store.secrets.find(std::string(name));
	if (entry == store.secrets.end()) {
		return std::nullopt;
	}
	return std::move(CopyAll(info, {&entry->second})[0]);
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
			return std::move(CopyAll(info, {&existing->second})[0]);
		}
		store.secrets.erase(existing);
	}
	auto stored = std::move(CopyAll(info, {&secret})[0]);
	// stamps what the storage saw, so the test can tell it went through here
	stored.SetValue("stored_persist_type", Value::Create(info.GetFactory(), varchar_t(secret.GetPersistType())));
	stored.SetValue("stored_with_context", Value::Create(info.GetFactory(), info.TryGetContext() != nullptr));
	auto result = std::move(CopyAll(info, {&stored})[0]);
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

//! Rewrites the attach and hands it on to the type the `target` option names: the path gets a prefix, `drop_me` is
//! removed and `added` is added. With `twice` it forwards a second time.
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
	// read before forwarding, which hands the options to the target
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

//! The type name its argument names is registered as: the extension that registered it, '' or NULL
void FindTypeExec(ScalarFunction::ExecInput &input) {
	auto count = input.GetRowCount();
	auto names = input.GetArg(0);
	auto result = input.GetResult();
	result.SetSize(count);
	auto &context = input.GetContext();
	for (idx_t i = 0; i < count; i++) {
		auto found = context.FindDatabaseType(names.GetValue(i).ToText());
		if (!found) {
			result.SetNull(i);
			continue;
		}
		result.SetValue(i, Value::Create(context.GetFactory(), varchar_t(*found)));
	}
}

//! The names of the secrets of the type the context lists for a path, best match first, with their scores
void ScoreExec(ScalarFunction::ExecInput &input) {
	auto count = input.GetRowCount();
	auto paths = input.GetArg(0);
	auto result = input.GetResult();
	result.SetSize(count);
	auto &context = input.GetContext();
	auto secrets = context.ListSecrets();
	for (idx_t i = 0; i < count; i++) {
		auto path = paths.GetValue(i).ToText();
		std::vector<std::pair<int64_t, std::string>> scored;
		for (auto &secret : secrets) {
			auto score = secret.MatchScore(path);
			if (score) {
				scored.emplace_back(*score, secret.GetName() + "@" + secret.GetStorage());
			}
		}
		std::sort(scored.begin(), scored.end(),
		          [](auto &a, auto &b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
		std::string text;
		for (auto &entry : scored) {
			text += entry.second + "=" + std::to_string(entry.first) + ";";
		}
		result.SetValue(i, Value::Create(context.GetFactory(), varchar_t(text)));
	}
}

} // namespace

//! What registering a provider as the default of a type another extension defines threw, empty when it did not
std::string cpp_api_static_storage_demo_default_error;

namespace {

//! A weak reference to the database the extension was loaded into
std::optional<InstanceRef> &DemoInstance() {
	static std::optional<InstanceRef> instance;
	return instance;
}

} // namespace

//! Probes the weak reference to the database the extension was last loaded into
std::string cpp_api_static_storage_demo_instance_report() {
	auto &stored = DemoInstance();
	if (!stored) {
		return "unset";
	}
	auto instance = *stored;
	std::string report =
	    "alive=" + std::to_string(instance.IsAlive()) + " same=" + std::to_string(instance.IsSame(*stored));
	try {
		auto threads = instance.GetSetting("threads");
		report += " threads=" + (threads ? threads->ToText() : std::string("<none>"));
		report += " missing=" + std::to_string(instance.GetSetting("cpp_demo_no_such_setting").has_value());
		report += " transport=" + std::to_string(!instance.GetHttpTransportName().empty());
		HttpRequest request;
		request.url = "http://127.0.0.1:1/";
		auto response = instance.SendHttpRequest(request);
		report += " http_error=" + std::to_string(!response.error.empty());
	} catch (const std::exception &) {
		report += " threw";
	}
	return report;
}

DUCKDB_CPP_EXTENSION_ENTRYPOINT(duckdb::cxx::Extension &extension, duckdb::cxx::Context &context) {
	auto &factory = context.GetFactory();
	const auto varchar = factory.ParseType("VARCHAR");

	auto token = SecretFunction::Create(factory);
	token.SetType("cpp_demo_token").SetProvider("config").SetDefault();
	token.AddNamedParameter("token", varchar).SetCreateCallback(CreateDemoToken);
	extension.Register(token);

	// A provider of a type httpfs defines joins the type without loading httpfs
	auto foreign = SecretFunction::Create(factory);
	foreign.SetType("s3").SetProvider("cpp_demo").SetCreateCallback(CreateDemoToken);
	extension.Register(foreign);
	try {
		auto foreign_default = SecretFunction::Create(factory);
		foreign_default.SetType("gcs").SetProvider("cpp_demo").SetDefault().SetCreateCallback(CreateDemoToken);
		extension.Register(foreign_default);
	} catch (const std::exception &ex) {
		cpp_api_static_storage_demo_default_error = ex.what();
	}

	auto storage = SecretStorage::Create(factory);
	storage.SetName("cpp_demo_store")
	    .SetTieBreakOffset(50)
	    .SetLookupCallback(StoreLookup)
	    .SetListCallback(StoreList)
	    .SetGetCallback(StoreGet)
	    .SetStoreCallback(StoreStore)
	    .SetDropCallback(StoreDrop)
	    .SetUserData<DemoStore>();
	extension.Register(storage);

	auto forward = ForwardingDatabaseType::Create(factory);
	forward.SetName("cpp_demo_forward").SetAttachCallback(ForwardAttach);
	extension.Register(forward);

	auto describe = ForwardingDatabaseType::Create(factory);
	describe.SetName("cpp_demo_describe").SetAttachCallback(DescribeAttach).SetUserData<std::string>("described");
	extension.Register(describe);

	auto find_type = ScalarFunction::Create(factory);
	find_type.SetName("cpp_demo_find_type");
	find_type.GetSignature().AddParameter("name", varchar).SetReturnType(varchar);
	find_type.SetExecCallback(FindTypeExec);
	extension.Register(find_type);

	auto score = ScalarFunction::Create(factory);
	score.SetName("cpp_demo_secret_scores");
	score.GetSignature().AddParameter("path", varchar).SetReturnType(varchar);
	score.SetExecCallback(ScoreExec);
	extension.Register(score);

	auto resource = ExternalResourceType::Create(factory);
	resource.SetName("cpp_demo.thing").SetKind("storage").SetCreateFunction("cpp_demo_thing_create");
	resource.SetStatusFunction("cpp_demo_thing_status").SetListFunction("cpp_demo_thing_list");
	extension.Register(resource);

	DemoInstance() = context.GetInstanceRef();
}
