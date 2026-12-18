// A minimal extension built against the V2 C API through the stable C++ API. It exists to exercise the V2 loader
// end-to-end: the entrypoint, the vtable handed out by get_api, and the context DuckDB lends for the duration of the
// load. It reads through the context, logs, and registers macro functions, which only an extension can register, a
// custom type with a cast function, and a log sink, which the listing attributes to the name it was loaded under.
// It also registers an index type whose indexes are stored in the database file.

#include "duckdb_cpp_extension.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

static constexpr const char *LOG_TYPE = "CppApiDemo";

using namespace duckdb::cxx;

// Registers a macro that must be refused, logging why.
template <class F>
static void RegisterRefusedMacro(Extension &extension, Context &context, const std::string &name, bool table,
                                 F &&configure) {
	auto &factory = context.GetFactory();
	auto macro = table ? MacroFunction::CreateTable(factory) : MacroFunction::CreateScalar(factory);
	macro.SetName(name);
	configure(macro);
	try {
		extension.Register(macro);
		context.Log(LogLevel::LOG_INFO, name + " registered", LOG_TYPE);
	} catch (const std::exception &ex) {
		context.Log(LogLevel::LOG_INFO, name + " refused: " + ex.what(), LOG_TYPE);
	}
}

// VARCHAR -> CPP_DEMO_CELSIUS: '21 C' is 21. A row that does not parse is left NULL and reported by throwing: a
// normal cast aborts on the exception, a try cast keeps the NULL.
static void TextToCelsius(ScalarFunction::ExecInput &input) {
	auto view = input.GetArg(0).GetView();
	auto out = input.GetResult();
	auto validity = out.GetValidityMutable();
	auto *values = out.GetDataMutable<int32_t>();

	// the first value that does not convert, which can be an empty string
	bool failed = false;
	std::string failure;
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			validity.SetInvalid(i);
			continue;
		}
		const auto text = std::string(view.Data<varchar_t>()[view.SelAt(i)].view());
		try {
			size_t parsed = 0;
			values[i] = std::stoi(text, &parsed);
			if (text.compare(parsed, std::string::npos, " C") == 0) {
				continue;
			}
		} catch (const std::exception &) {
			// reported below
		}
		validity.SetInvalid(i);
		if (!failed) {
			failed = true;
			failure = text;
		}
	}
	if (failed) {
		throw InvalidInputException("could not convert '" + failure + "' to CPP_DEMO_CELSIUS");
	}
}

// The init data of the cast from CPP_DEMO_CELSIUS to VARCHAR
struct CelsiusFormat {
	// the lowest reading that converts: absolute zero
	int32_t lowest;
	std::string suffix;
};

static void CelsiusToTextInit(ScalarFunction::InitInput &input) {
	input.SetInitData<CelsiusFormat>(CelsiusFormat {-273, " C"});
}

// CPP_DEMO_CELSIUS -> VARCHAR: 21 is '21 C'. A reading below absolute zero does not convert.
static void CelsiusToText(ScalarFunction::ExecInput &input) {
	const auto &format = input.GetInitData<CelsiusFormat>();
	auto view = input.GetArg(0).GetView();
	auto out = input.GetResult();
	auto validity = out.GetValidityMutable();

	bool failed = false;
	int32_t failure = 0;
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			validity.SetInvalid(i);
			continue;
		}
		const auto reading = view.Data<int32_t>()[view.SelAt(i)];
		if (reading >= format.lowest) {
			out.AssignString(i, std::to_string(reading) + format.suffix);
			continue;
		}
		validity.SetInvalid(i);
		if (!failed) {
			failed = true;
			failure = reading;
		}
	}
	if (failed) {
		throw InvalidInputException("could not convert " + std::to_string(failure) +
		                            " to VARCHAR: below absolute zero");
	}
}

// CPP_DEMO_CELSIUS -> VARIANT: a reading has no VARIANT form, so only NULL converts. The error is reported before
// any row is written: the rows of a try cast keep the zero values the result starts out with, a VARIANT holding 0.
static void CelsiusToVariant(ScalarFunction::ExecInput &input) {
	auto view = input.GetArg(0).GetView();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (view.IsValid(i)) {
			throw InvalidInputException("a CPP_DEMO_CELSIUS has no VARIANT form");
		}
	}
	auto validity = input.GetResult().GetValidityMutable();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		validity.SetInvalid(i);
	}
}

// Registers the type CPP_DEMO_CELSIUS, an INTEGER, and its cast functions: from VARCHAR, to VARCHAR with an init
// callback, and to VARIANT.
static void RegisterCelsius(Extension &extension, Factory &factory) {
	const auto varchar = factory.ParseType("VARCHAR");
	const auto integer = factory.ParseType("INTEGER");

	auto type = CustomType::Create(factory);
	type.SetName("CPP_DEMO_CELSIUS").SetBaseType(integer);
	extension.Register(type);
	const auto celsius = integer.WithAlias(factory, "CPP_DEMO_CELSIUS");

	// a cast is a pair of scalar functions of one parameter, one for CAST and one for TRY_CAST
	auto register_cast = [&](const char *name, const LogicalType &source, const LogicalType &target,
	                         ScalarFunction::InitCallback init, ScalarFunction::ExecCallback exec) {
		auto make_function = [&]() {
			auto function = ScalarFunction::Create(factory);
			function.SetName(name);
			function.WithSignature([&](FunctionSignature &sig) {
				sig.AddParameter("value", source);
				sig.SetReturnType(target);
			});
			if (init) {
				function.SetInitCallback(init);
			}
			function.SetExecCallback(exec);
			return function;
		};
		auto function = make_function();
		auto try_function = make_function();

		auto cast = CastFunction::Create(factory);
		cast.SetSourceType(source).SetTargetType(target);
		cast.SetFunction(function).SetTryFunction(try_function);
		extension.Register(cast);
	};
	register_cast("cpp_demo_text_to_celsius", varchar, celsius, nullptr, TextToCelsius);
	register_cast("cpp_demo_celsius_to_text", celsius, varchar, CelsiusToTextInit, CelsiusToText);
	register_cast("cpp_demo_celsius_to_variant", celsius, factory.ParseType("VARIANT"), nullptr, CelsiusToVariant);
}

// The index type cpp_demo_sorted: a multiset of (key, row id) pairs over an INTEGER key, stored in the database file.
class DemoSortedIndex : public Index {
public:
	static constexpr uint32_t FORMAT_VERSION = 1;

	explicit DemoSortedIndex(IndexType::CreateInput &input) {
		if (input.GetKeyCount() != 1 || input.GetKeyType(0).GetTypeId() != LogicalTypeId::INTEGER) {
			throw InvalidInputException("cpp_demo_sorted takes one INTEGER key");
		}
		auto fail = input.GetOption("fail_restore");
		auto reader = input.GetReader();
		if (!reader) {
			return;
		}
		restored = true;
		if (fail && fail->Get<bool>()) {
			throw InvalidInputException("cpp_demo_sorted refuses to restore the index");
		}
		if (reader->ReadHeader() != FORMAT_VERSION) {
			throw InvalidInputException("cpp_demo_sorted cannot read this version of its format");
		}
		auto count = reader->Read<uint64_t>();
		rows.reserve(count);
		for (uint64_t i = 0; i < count; i++) {
			auto key = reader->Read<int32_t>();
			auto row_id = reader->Read<int64_t>();
			rows.emplace_back(key, row_id);
		}
		uint8_t extra;
		if (reader->Read(&extra, 1) != 0) {
			throw InvalidInputException("cpp_demo_sorted found bytes after its rows");
		}
	}

	auto Append(const DataChunk &keys, const Vector &row_ids) -> void override {
		auto key_view = keys.GetVector(0).GetView();
		auto row_id_view = row_ids.GetView();
		for (idx_t i = 0; i < keys.GetRowCount(); i++) {
			rows.emplace_back(key_view.Data<int32_t>()[key_view.SelAt(i)],
			                  row_id_view.Data<int64_t>()[row_id_view.SelAt(i)]);
		}
	}
	auto Delete(const DataChunk &keys, const Vector &row_ids) -> void override {
		auto key_view = keys.GetVector(0).GetView();
		auto row_id_view = row_ids.GetView();
		for (idx_t i = 0; i < keys.GetRowCount(); i++) {
			auto row = std::make_pair(key_view.Data<int32_t>()[key_view.SelAt(i)],
			                          row_id_view.Data<int64_t>()[row_id_view.SelAt(i)]);
			for (auto &entry : rows) {
				if (entry == row) {
					entry = rows.back();
					rows.pop_back();
					break;
				}
			}
		}
	}
	auto Clear() -> void override {
		rows.clear();
	}
	auto Serialize(IndexWriter &writer) const -> void override {
		serializes++;
		writer.WriteHeader(FORMAT_VERSION);
		writer.Write(static_cast<uint64_t>(rows.size()));
		for (auto &row : rows) {
			writer.Write(row.first);
			writer.Write(row.second);
		}
	}

	std::vector<std::pair<int32_t, int64_t>> rows;
	//! Whether the index was restored from the database file
	bool restored = false;
	//! How often the index was written since it was created or restored
	mutable int64_t serializes = 0;
};

// One row of cpp_demo_sorted_info()
struct DemoSortedInfoRow {
	std::string index_name;
	int64_t row_count;
	int64_t key_sum;
	bool restored;
	int64_t serializes;
};

struct DemoSortedInfo {
	std::vector<DemoSortedInfoRow> rows;
	bool operator==(const DemoSortedInfo &) const {
		return false;
	}
};

struct DemoSortedInfoPosition {
	idx_t position = 0;
};

static void DemoSortedInfoBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	input.AddResultColumn("index_name", factory.ParseType("VARCHAR"));
	input.AddResultColumn("row_count", factory.ParseType("BIGINT"));
	input.AddResultColumn("key_sum", factory.ParseType("BIGINT"));
	input.AddResultColumn("restored", factory.ParseType("BOOLEAN"));
	input.AddResultColumn("serializes", factory.ParseType("BIGINT"));
	DemoSortedInfo info;
	input.GetContext().VisitIndexes("cpp_demo_sorted", [&](VisitedIndex &visited) {
		auto &index = visited.GetIndex<DemoSortedIndex>();
		int64_t key_sum = 0;
		for (auto &row : index.rows) {
			key_sum += row.first;
		}
		info.rows.push_back({std::string(visited.GetIndexName()), static_cast<int64_t>(index.rows.size()), key_sum,
		                     index.restored, index.serializes});
	});
	input.SetBindData<DemoSortedInfo>(std::move(info));
}

static void DemoSortedInfoInit(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<DemoSortedInfoPosition>();
}

static void DemoSortedInfoExec(TableFunction::ExecInput &input) {
	auto &info = input.GetBindData<DemoSortedInfo>();
	auto &position = input.GetGlobalState<DemoSortedInfoPosition>();
	auto &factory = input.GetContext().GetFactory();
	auto chunk = input.GetOutputChunk();
	// A few rows at a time: within the smallest vector size the engine can be built with
	auto count = std::min<idx_t>(2, info.rows.size() - position.position);
	for (idx_t col = 0; col < 5; col++) {
		chunk.GetVector(col).SetSize(count);
	}
	for (idx_t i = 0; i < count; i++) {
		auto &row = info.rows[position.position++];
		chunk.GetVector(0).SetValue(i, Value::Create(factory, varchar_t(row.index_name)));
		chunk.GetVector(1).SetValue(i, Value::Create(factory, row.row_count));
		chunk.GetVector(2).SetValue(i, Value::Create(factory, row.key_sum));
		chunk.GetVector(3).SetValue(i, Value::Create(factory, row.restored));
		chunk.GetVector(4).SetValue(i, Value::Create(factory, row.serializes));
	}
}

static void RegisterSortedIndexType(Extension &extension, Factory &factory) {
	auto index_type = IndexType::Create<DemoSortedIndex>(factory, "cpp_demo_sorted");
	extension.Register(index_type);

	auto info = TableFunction::Create(factory);
	info.SetName("cpp_demo_sorted_info");
	info.SetBindCallback(DemoSortedInfoBind)
	    .SetInitGlobalCallback(DemoSortedInfoInit)
	    .SetExecCallback(DemoSortedInfoExec);
	extension.Register(info);
}

// The write callback of the demo log sink: the sink exists to be listed, not to store anything.
static void DropEntry(LogSink::Entry &) {
}

DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();

	// Binding a type proves the context is live and has a transaction: this reaches into the catalog.
	const auto type = factory.ParseType("STRUCT(a INTEGER, b VARCHAR)");

	context.Log(LogLevel::LOG_INFO, "cpp_api_demo loaded, parsed " + type.ToText(), LOG_TYPE);

	// A scalar macro with a typed parameter, an untyped one, and one with a default value.
	auto scale = MacroFunction::CreateScalar(factory);
	scale.SetName("cpp_demo_scale")
	    .SetBody("(x + shift) * factor")
	    .WithSignature([&](FunctionSignature &sig) {
		    sig.AddParameter("x", factory.ParseType("INTEGER"));
		    sig.AddParameter("shift", factory.CreateType(LogicalTypeId::ANY));
		    sig.AddParameter("factor", factory.ParseType("INTEGER"), Value::Create(factory, int32_t {2}));
	    })
	    .WithDocs([](FunctionDocs &docs) { docs.SetDescription("Shifts x by shift, then scales it by factor"); });
	extension.Register(scale);

	// A table macro whose body is a query over its parameters.
	auto numbers = MacroFunction::CreateTable(factory);
	numbers.SetName("cpp_demo_numbers").SetBody("SELECT i * step AS n FROM range(count) t(i)");
	numbers.GetSignature()
	    .AddParameter("count", factory.ParseType("BIGINT"))
	    .AddParameter("step", factory.ParseType("BIGINT"), Value::Create(factory, int64_t {1}));
	extension.Register(numbers);

	// What a macro cannot be, each refused at registration.
	RegisterRefusedMacro(extension, context, "cpp_demo_variadic", false, [&](MacroFunction &macro) {
		macro.SetBody("1").GetSignature().AddArgs("rest", factory.CreateType(LogicalTypeId::ANY));
	});
	RegisterRefusedMacro(extension, context, "cpp_demo_named_only", false, [&](MacroFunction &macro) {
		macro.SetBody("x").GetSignature().AddParameter("x", factory.CreateType(LogicalTypeId::ANY),
		                                               FunctionParameterKind::NAMED_ONLY);
	});
	RegisterRefusedMacro(extension, context, "cpp_demo_typed_result", false, [&](MacroFunction &macro) {
		macro.SetBody("1").GetSignature().SetReturnType(factory.ParseType("INTEGER"));
	});
	RegisterRefusedMacro(extension, context, "cpp_demo_bad_body", false,
	                     [&](MacroFunction &macro) { macro.SetBody("1 +"); });
	RegisterRefusedMacro(extension, context, "cpp_demo_two_expressions", false,
	                     [&](MacroFunction &macro) { macro.SetBody("1, 2"); });
	RegisterRefusedMacro(extension, context, "cpp_demo_not_a_query", true,
	                     [&](MacroFunction &macro) { macro.SetBody("CREATE TABLE t (i INTEGER)"); });
	RegisterRefusedMacro(extension, context, "cpp_demo_no_body", false, [&](MacroFunction &) {});
	RegisterRefusedMacro(extension, context, "cpp_demo_scale", false,
	                     [&](MacroFunction &macro) { macro.SetBody("1"); });

	RegisterCelsius(extension, factory);
	RegisterSortedIndexType(extension, factory);

	// A log sink registered through the extension: duckdb_log_sink_types() attributes it to the extension by the
	// name it was loaded under, an alias included, the same name duckdb_extensions() reports.
	auto sink = LogSink::Create(factory);
	sink.SetName("cpp_api_demo_sink").SetWriteCallback(DropEntry);
	extension.Register(sink);

	// An option of the extension. Loading it again into a database that reuses this one's configuration, as a restart
	// does, registers it again.
	auto level = CustomOption::Create(factory);
	level.SetName("cpp_demo_level").SetDefaultValue(Value::Create(factory, int64_t {7}));
	extension.Register(level);

	// A file system of empty files, registered under the extension's name.
	VirtualFileSystem vfs;
	vfs.SetName("cpp_demo_fs")
	    .AddPrefix("cppdemo://")
	    .SetFileOpenCallback([](VirtualFileSystem::OpenInput &) { return std::make_unique<VirtualFile>(); })
	    .SetFileReadAtCallback(
	        [](VirtualFileSystem::Info &, VirtualFile &, void *, idx_t, idx_t) -> idx_t { return 0; });
	vfs.Register(extension);
}
