#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/token_iterator.hpp"

namespace duckdb::capiv2 {

struct CV2GrammarStatement {
	string rule_name;
	string definition;
	duckdb_v2_grammar_statement_callback_fn callback = nullptr;
	shared_ptr<CV2UserData> user_data;
};

class CV2GrammarStatementInfo;

//! A node of the match handed to a statement callback, with the text the offsets of the node index into.
class CV2GrammarMatch {
public:
	CV2GrammarMatch(CV2GrammarStatementInfo &info, ParseResult &result) : info(info), result(result) {
	}

	CV2GrammarStatementInfo &info;
	ParseResult &result;
};

class CV2GrammarStatementInfo {
public:
	CV2GrammarStatementInfo(const CV2GrammarStatement &statement, const string &source)
	    : statement(statement), source(source) {
	}

	//! Match handles live as long as the info, so children handed out stay valid for the whole callback.
	CV2GrammarMatch &MakeMatch(ParseResult &result) {
		matches.push_back(make_uniq<CV2GrammarMatch>(*this, result));
		return *matches.back();
	}

	const CV2GrammarStatement &statement;
	const string &source;
	optional_ptr<CV2GrammarMatch> root;
	vector<unique_ptr<CV2GrammarMatch>> matches;
	bool has_sql = false;
	string sql;
};

static auto Convert(duckdb_v2_grammar_statement_info_handle info) -> CV2GrammarStatementInfo * {
	return reinterpret_cast<CV2GrammarStatementInfo *>(info);
}
static auto Convert(CV2GrammarStatementInfo *info) -> duckdb_v2_grammar_statement_info_handle {
	return reinterpret_cast<duckdb_v2_grammar_statement_info_handle>(info);
}
static auto Convert(duckdb_v2_grammar_match_handle match) -> CV2GrammarMatch * {
	return reinterpret_cast<CV2GrammarMatch *>(match);
}
static auto Convert(CV2GrammarMatch *match) -> duckdb_v2_grammar_match_handle {
	return reinterpret_cast<duckdb_v2_grammar_match_handle>(match);
}

static auto GetMatchChildren(ParseResult &result) -> vector<reference<ParseResult>> {
	vector<reference<ParseResult>> children;
	switch (result.type) {
	case ParseResultType::LIST:
		for (auto &child : result.Cast<ListParseResult>().GetChildren()) {
			children.push_back(child.get());
		}
		break;
	case ParseResultType::REPEAT:
		for (auto &child : result.Cast<RepeatParseResult>().GetChildren()) {
			children.push_back(child.get());
		}
		break;
	case ParseResultType::OPTIONAL: {
		auto &optional = result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			children.push_back(optional.GetResult());
		}
		break;
	}
	case ParseResultType::CHOICE:
		children.push_back(result.Cast<ChoiceParseResult>().GetResult());
		break;
	default:
		break;
	}
	return children;
}

static auto TransformStatement(const CV2GrammarStatement &statement, PEGTransformer &transformer,
                               ParseResult &parse_result) -> arena_ptr<TransformResultValue> {
	auto source = transformer.token_iterator.Source();
	if (!source) {
		throw InternalException("Grammar extension statement \"%s\" was matched without its source text",
		                        statement.rule_name);
	}
	CV2GrammarStatementInfo info(statement, *source);
	info.root = info.MakeMatch(parse_result);

	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	statement.callback(Convert(&info), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
	if (!info.has_sql) {
		throw ParserException("Grammar extension statement \"%s\" did not set the SQL text it stands for",
		                      statement.rule_name);
	}

	Parser parser(transformer.options);
	parser.ParseQuery(info.sql);
	if (parser.statements.size() != 1) {
		throw ParserException("Grammar extension statement \"%s\" must stand for exactly one statement, got %llu",
		                      statement.rule_name, parser.statements.size());
	}
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(parser.statements[0]));
}

class CV2RegisteredGrammarExtension final : public GrammarExtension {
public:
	CV2RegisteredGrammarExtension(string name, string description, vector<string> rules_p,
	                              vector<shared_ptr<const CV2GrammarStatement>> statements_p)
	    : GrammarExtension(std::move(name), std::move(description)), rules(std::move(rules_p)),
	      statements(std::move(statements_p)) {
	}

	vector<GrammarChange> GetChanges() const override {
		vector<GrammarChange> changes;
		for (auto &rule : rules) {
			changes.push_back(GrammarChange::AddRule(rule));
		}
		for (auto &statement : statements) {
			// The compiled grammar keeps the statement alive through this capture; the process only borrows it.
			auto transform = [statement](PEGTransformer &transformer, ParseResult &parse_result) {
				auto &borrowed = *statement;
				return transformer.MakeProcess<FinalizeTransformProcess>(
				    transformer, parse_result, [&borrowed](PEGTransformer &transformer_p, ParseResult &result) {
					    return TransformStatement(borrowed, transformer_p, result);
				    });
			};
			changes.push_back(GrammarChange::AddRule(statement->definition, std::move(transform)));
			changes.push_back(GrammarChange::PrependChoice("Statement", statement->rule_name));
			// EXPLAIN takes the statements it explains from a rule of its own
			changes.push_back(GrammarChange::PrependChoice("ExplainableStatements", statement->rule_name));
		}
		return changes;
	}

private:
	vector<string> rules;
	vector<shared_ptr<const CV2GrammarStatement>> statements;
};

class CV2GrammarExtension {
public:
	explicit CV2GrammarExtension(DatabaseInstance &db) : db(db) {
	}

	//! Validates the configuration and registers the grammar extension on `target`.
	void Register(DatabaseInstance &target) {
		CheckRegistrationTarget(db, target, "grammar extension");
		if (name.empty()) {
			throw InvalidInputException("Grammar extension name cannot be empty.");
		}
		if (statements.empty()) {
			throw InvalidInputException("Grammar extension \"%s\" needs at least one statement rule.", name);
		}
		if (registered) {
			throw InvalidInputException("Grammar extension \"%s\" is already registered.", name);
		}
		vector<shared_ptr<const CV2GrammarStatement>> registered_statements;
		for (auto &statement : statements) {
			auto copy = make_shared_ptr<CV2GrammarStatement>(statement);
			copy->user_data = user_data;
			registered_statements.push_back(std::move(copy));
		}
		GrammarExtension::Register(target, make_shared_ptr<CV2RegisteredGrammarExtension>(
		                                       name, description, rules, std::move(registered_statements)));
		registered = true;
	}

public:
	//! The database it was created for: the only one it can be registered on.
	DatabaseInstance &db;
	string name;
	string description;
	vector<string> rules;
	vector<CV2GrammarStatement> statements;
	shared_ptr<CV2UserData> user_data;
	bool registered = false;
};

static auto Convert(duckdb_v2_grammar_extension_handle grammar_extension) -> CV2GrammarExtension * {
	return reinterpret_cast<CV2GrammarExtension *>(grammar_extension);
}
static auto Convert(CV2GrammarExtension *grammar_extension) -> duckdb_v2_grammar_extension_handle {
	return reinterpret_cast<duckdb_v2_grammar_extension_handle>(grammar_extension);
}

//! The name a rule definition `Name <- Expression` defines.
static auto GetRuleName(const string &definition) -> string {
	auto arrow = definition.find("<-");
	if (arrow == string::npos) {
		throw InvalidInputException("Grammar rule \"%s\" is not of the form \"Name <- Expression\"", definition);
	}
	auto rule_name = definition.substr(0, arrow);
	StringUtil::Trim(rule_name);
	if (rule_name.empty()) {
		throw InvalidInputException("Grammar rule \"%s\" has no name", definition);
	}
	for (auto c : rule_name) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '_') {
			throw InvalidInputException("Grammar rule \"%s\" has an invalid name \"%s\"", definition, rule_name);
		}
	}
	return rule_name;
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_grammar_extension_create(duckdb_v2_factory_handle factory,
                                                   duckdb_v2_grammar_extension_handle *grammar_extension,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(grammar_extension);
	*grammar_extension = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2GrammarExtension>(Convert(factory)->GetDatabase());
		*grammar_extension = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_extension_set_name(duckdb_v2_grammar_extension_handle grammar_extension,
                                                     const char *name, idx_t name_length,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(grammar_extension);
	DUCKDB_CHECK_STR_ARG(name, name_length);
	return WithErrorHandler(err, [&]() { Convert(grammar_extension)->name = duckdb::string(name, name_length); });
}

DUCKDB_V2_ERROR duckdb_v2_grammar_extension_set_description(duckdb_v2_grammar_extension_handle grammar_extension,
                                                            const char *description, idx_t description_length,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(grammar_extension);
	DUCKDB_CHECK_STR_ARG(description, description_length);
	return WithErrorHandler(
	    err, [&]() { Convert(grammar_extension)->description = duckdb::string(description, description_length); });
}

DUCKDB_V2_ERROR duckdb_v2_grammar_extension_set_user_data(duckdb_v2_grammar_extension_handle grammar_extension,
                                                          duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(grammar_extension);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(grammar_extension)->user_data =
		    duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_extension_add_rule(duckdb_v2_grammar_extension_handle grammar_extension,
                                                     const char *definition, idx_t definition_length,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(grammar_extension);
	DUCKDB_CHECK_STR_ARG(definition, definition_length);
	return WithErrorHandler(err, [&]() {
		duckdb::string rule(definition, definition_length);
		GetRuleName(rule);
		Convert(grammar_extension)->rules.push_back(std::move(rule));
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_extension_add_statement(duckdb_v2_grammar_extension_handle grammar_extension,
                                                          const char *definition, idx_t definition_length,
                                                          duckdb_v2_grammar_statement_callback_fn callback,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(grammar_extension);
	DUCKDB_CHECK_STR_ARG(definition, definition_length);
	DUCKDB_CHECK_ARG(callback);
	return WithErrorHandler(err, [&]() {
		CV2GrammarStatement statement;
		statement.definition = duckdb::string(definition, definition_length);
		statement.rule_name = GetRuleName(statement.definition);
		statement.callback = callback;
		Convert(grammar_extension)->statements.push_back(std::move(statement));
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_statement_get_user_data(duckdb_v2_grammar_statement_info_handle info, void **data,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		auto &user_data = Convert(info)->statement.user_data;
		*data = user_data ? user_data->GetData() : nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_statement_get_match(duckdb_v2_grammar_statement_info_handle info,
                                                      duckdb_v2_grammar_match_handle *match,
                                                      duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(match);
	*match = nullptr;
	return WithErrorHandler(err, [&]() { *match = Convert(Convert(info)->root.get()); });
}

DUCKDB_V2_ERROR duckdb_v2_grammar_statement_set_sql(duckdb_v2_grammar_statement_info_handle info, const char *sql,
                                                    idx_t sql_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_STR_ARG(sql, sql_length);
	return WithErrorHandler(err, [&]() {
		auto &statement_info = *Convert(info);
		statement_info.sql = duckdb::string(sql, sql_length);
		statement_info.has_sql = true;
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_match_get_rule_name(duckdb_v2_grammar_match_handle match, const char **name,
                                                      idx_t *name_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(match);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(name_length);
	return WithErrorHandler(err, [&]() {
		auto &rule_name = Convert(match)->result.Name();
		*name = rule_name.data();
		*name_length = rule_name.size();
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_match_get_text(duckdb_v2_grammar_match_handle match, const char **text,
                                                 idx_t *text_length, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(match);
	DUCKDB_CHECK_ARG(text);
	DUCKDB_CHECK_ARG(text_length);
	return WithErrorHandler(err, [&]() {
		auto &node = *Convert(match);
		auto &source = node.info.source;
		auto location = node.result.GetLocation();
		*text = source.data();
		*text_length = 0;
		if (!location.IsValid() || location.offset >= source.size()) {
			return;
		}
		*text = source.data() + location.offset;
		*text_length = duckdb::MinValue<idx_t>(location.length, source.size() - location.offset);
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_match_get_child_count(duckdb_v2_grammar_match_handle match, idx_t *count,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(match);
	DUCKDB_CHECK_ARG(count);
	*count = 0;
	return WithErrorHandler(err, [&]() { *count = GetMatchChildren(Convert(match)->result).size(); });
}

DUCKDB_V2_ERROR duckdb_v2_grammar_match_get_child(duckdb_v2_grammar_match_handle match, idx_t index,
                                                  duckdb_v2_grammar_match_handle *child,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(match);
	DUCKDB_CHECK_ARG(child);
	*child = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &node = *Convert(match);
		auto children = GetMatchChildren(node.result);
		if (index >= children.size()) {
			throw duckdb::InvalidInputException("Match child index %llu is out of range: the node has %llu children",
			                                    index, children.size());
		}
		*child = Convert(&node.info.MakeMatch(children[index].get()));
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_register_grammar_extension(duckdb_v2_instance_handle instance,
                                                              duckdb_v2_grammar_extension_handle grammar_extension,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(instance);
	DUCKDB_CHECK_ARG(grammar_extension);
	return WithErrorHandler(
	    err, [&]() { Convert(grammar_extension)->Register(*Convert(instance)->GetDatabase().instance); });
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_grammar_extension(duckdb_v2_extension_handle extension,
                                                               duckdb_v2_grammar_extension_handle grammar_extension,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(grammar_extension);
	return WithErrorHandler(err, [&]() {
		auto &loader = GetExtensionLoader(extension);
		Convert(grammar_extension)->Register(loader.GetDatabaseInstance());
	});
}

DUCKDB_V2_ERROR duckdb_v2_grammar_extension_destroy(duckdb_v2_grammar_extension_handle *grammar_extension) {
	return WithErrorHandler(nullptr, [&]() {
		if (!grammar_extension) {
			return;
		}
		if (*grammar_extension) {
			delete Convert(*grammar_extension);
			*grammar_extension = nullptr;
		}
	});
}
