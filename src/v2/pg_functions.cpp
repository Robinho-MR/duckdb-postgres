#include "pg_scan.hpp"
#include "pg_writer.hpp"

#include <cctype>

namespace postgres_scanner {

namespace {

std::string TextArgument(FunctionBindInput &input, idx_t index, const char *function_name) {
	auto value = input.GetConstantArgument(index);
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, std::string("Parameters to ") + function_name + " cannot be NULL");
	}
	return value.ToText();
}

std::string StripTrailingSemicolon(std::string sql) {
	while (!sql.empty() && (std::isspace(static_cast<unsigned char>(sql.back())) || sql.back() == ';')) {
		sql.pop_back();
	}
	return sql;
}

//! Whether the SQL holds more than one statement, which cannot be prepared
bool HasMultipleStatements(const std::string &sql) {
	idx_t i = 0;
	auto size = sql.size();
	while (i < size) {
		auto c = sql[i];
		if (c == '\'' || c == '"') {
			bool backslash_escapes = c == '\'' && i > 0 && (sql[i - 1] == 'E' || sql[i - 1] == 'e');
			i++;
			while (i < size) {
				if (backslash_escapes && sql[i] == '\\') {
					i += 2;
					continue;
				}
				if (sql[i] == c) {
					if (i + 1 < size && sql[i + 1] == c) {
						i += 2;
						continue;
					}
					break;
				}
				i++;
			}
			i++;
		} else if (c == '-' && i + 1 < size && sql[i + 1] == '-') {
			while (i < size && sql[i] != '\n') {
				i++;
			}
		} else if (c == '/' && i + 1 < size && sql[i + 1] == '*') {
			idx_t depth = 1;
			i += 2;
			while (i < size && depth > 0) {
				if (sql[i] == '/' && i + 1 < size && sql[i + 1] == '*') {
					depth++;
					i += 2;
				} else if (sql[i] == '*' && i + 1 < size && sql[i + 1] == '/') {
					depth--;
					i += 2;
				} else {
					i++;
				}
			}
		} else if (c == '$') {
			// a dollar-quoted string: $tag$ ... $tag$
			auto end = i + 1;
			while (end < size && (std::isalnum(static_cast<unsigned char>(sql[end])) || sql[end] == '_')) {
				end++;
			}
			if (end < size && sql[end] == '$' &&
			    !(end > i + 1 && std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
				auto tag = sql.substr(i, end - i + 1);
				auto close = sql.find(tag, end + 1);
				i = close == std::string::npos ? size : close + tag.size();
			} else {
				i = end;
			}
		} else if (c == ';') {
			return true;
		} else {
			i++;
		}
	}
	return false;
}

std::vector<std::string> ExtractPreliminaryQueries(const Value &value) {
	std::vector<std::string> result;
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, "Specified preliminary queries LIST must be not NULL");
	}
	if (value.GetLogicalType().GetTypeId() != LogicalTypeId::LIST) {
		ThrowError(ErrorCode::BINDER, "Preliminary queries must be specified in a LIST");
	}
	for (idx_t i = 0; i < value.GetChildCount(); i++) {
		auto child = value.GetChild(i);
		if (child.IsNull()) {
			ThrowError(ErrorCode::BINDER, "All preliminary queries must be not NULL");
		}
		if (child.GetLogicalType().GetTypeId() != LogicalTypeId::VARCHAR) {
			ThrowError(ErrorCode::BINDER, "All preliminary queries must be of type VARCHAR");
		}
		result.push_back(child.ToText());
	}
	return result;
}

PgQueryMode ParseQueryMode(const std::string &text) {
	auto lower = pgutil::Lower(text);
	if (lower == "copy_binary") {
		return PgQueryMode::COPY_BINARY;
	}
	if (lower == "plain_query_binary") {
		return PgQueryMode::PLAIN_QUERY_BINARY;
	}
	if (lower == "plain_query_text") {
		return PgQueryMode::PLAIN_QUERY_TEXT;
	}
	if (lower == "auto") {
		return PgQueryMode::AUTO;
	}
	ThrowError(ErrorCode::BINDER, "Unsupported query mode \"" + text +
	                                  "\", expected one of: AUTO, COPY_BINARY, PLAIN_QUERY_BINARY, PLAIN_QUERY_TEXT");
}

struct ConnectionHolder {
	PgDatabase &database;
	std::unique_ptr<PGConnection> connection;
	~ConnectionHolder() {
		if (connection) {
			database.GetPool().Release(std::move(connection));
		}
	}
};

void PostgresQueryBind(TableFunction::BindInput &input, bool execute) {
	const char *function_name = execute ? "postgres_execute" : "postgres_query";
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	PgScanBindData bind;
	bind.database_name = TextArgument(input, 0, function_name);
	bind.sql = StripTrailingSemicolon(TextArgument(input, 1, function_name));
	auto database = PgDatabase::Find(context, bind.database_name);
	if (!database) {
		ThrowError(ErrorCode::BINDER,
		           "Failed to find attached database \"" + bind.database_name + "\" referenced in " + function_name);
	}
	bool prepare = true;
	bool suppress_output = false;
	bool return_changed_rows = false;
	std::optional<bool> modifies_database;
	std::optional<PgQueryMode> query_mode;
	bool has_params = false;
	auto flag = [](const Value &value, bool default_value) {
		return value.IsNull() ? default_value : value.Get<bool>();
	};
	auto counts = input.GetArgumentCounts();
	for (auto index = counts.NamedOffset() + counts.named_fixed; index < counts.Total(); index++) {
		auto name = pgutil::Lower(input.GetArgName(index));
		auto value = input.GetConstantArgument(index);
		if (name == "use_transaction") {
			bind.use_transaction = flag(value, true);
		} else if (name == "params") {
			if (value.IsNull()) {
				ThrowError(ErrorCode::BINDER, "Parameters to postgres_query cannot be NULL");
			}
			auto type_id = value.GetLogicalType().GetTypeId();
			if (type_id != LogicalTypeId::STRUCT && type_id != LogicalTypeId::TUPLE) {
				ThrowError(ErrorCode::BINDER, "Query parameters must be specified in a STRUCT");
			}
			has_params = true;
			for (idx_t i = 0; i < value.GetChildCount(); i++) {
				auto child = value.GetChild(i);
				if (child.IsNull()) {
					bind.params.emplace_back();
				} else {
					bind.params.emplace_back(PostgresText(child, 0, false));
				}
			}
		} else if (name == "suppress_dml_output" && !execute) {
			suppress_output = flag(value, false);
		} else if (name == "prepare") {
			prepare = flag(value, true);
		} else if (name == "query_mode") {
			if (!value.IsNull()) {
				if (value.GetLogicalType().GetTypeId() != LogicalTypeId::VARCHAR) {
					ThrowError(ErrorCode::BINDER, "Invalid non-VARCHAR 'query_mode' parameter specified");
				}
				query_mode = ParseQueryMode(value.ToText());
			}
		} else if (name == "connection") {
			if (value.IsNull()) {
				ThrowError(ErrorCode::BINDER, "Specified connection must be not null");
			}
			ThrowError(ErrorCode::NOT_IMPLEMENTED,
			           "Pinned connections are not supported by this build of the Postgres extension");
		} else if (name == "preliminary_queries") {
			bind.preliminary_queries = ExtractPreliminaryQueries(value);
		} else if (name == "clear_catalog_cache") {
			bind.clear_catalog_cache = flag(value, false);
		} else if (name == "return_changed_rows") {
			return_changed_rows = flag(value, false);
		} else if (name == "modifies_database") {
			if (!value.IsNull()) {
				modifies_database = value.Get<bool>();
			}
		} else {
			ThrowError(ErrorCode::BINDER,
			           std::string("Invalid named parameter \"") + name + "\" for function " + function_name);
		}
	}
	(void)has_params;
	// the query mode: the parameter, the setting, the text protocol, or a binary query for parameters
	PgQueryMode mode = PgQueryMode::AUTO;
	if (query_mode && *query_mode != PgQueryMode::AUTO) {
		mode = *query_mode;
	} else if (GetQueryMode(context) != PgQueryMode::AUTO) {
		mode = GetQueryMode(context);
	} else if (BooleanSetting(context, "pg_use_text_protocol", false)) {
		mode = PgQueryMode::PLAIN_QUERY_TEXT;
	} else if (!bind.params.empty()) {
		mode = PgQueryMode::PLAIN_QUERY_BINARY;
	}
	bind.query_mode = mode;
	bind.use_text_protocol =
	    mode == PgQueryMode::AUTO ? database->UseTextProtocol(context) : mode == PgQueryMode::PLAIN_QUERY_TEXT;
	bind.type_config = PgTypeConfig::FromContext(context);

	bool command = !prepare || HasMultipleStatements(bind.sql);
	if (!prepare && !bind.params.empty()) {
		ThrowError(ErrorCode::BINDER, "query parameters cannot be used with 'prepare=FALSE'");
	}
	std::vector<std::string> names;
	if (!command) {
		// prepare the query to read the types of its parameters and of its result
		ConnectionHolder holder {*database, nullptr};
		PGConnection *connection;
		std::unique_lock<std::recursive_mutex> guard;
		if (bind.use_transaction) {
			guard = PgDatabase::GetTransaction(context, bind.database_name, false).LockConnection(&context, connection);
		} else {
			holder.connection = database->GetPool().Acquire();
			connection = holder.connection.get();
		}
		auto description = connection->Describe(&context, bind.sql);
		auto nparams = static_cast<idx_t>(PQnparams(description->res));
		if (nparams != bind.params.size()) {
			ThrowError(ErrorCode::BINDER,
			           "Incorrect number of parameters specified, expected: " + std::to_string(nparams) +
			               ", actual: " + std::to_string(bind.params.size()));
		}
		auto nfields = PQnfields(description->res);
		if (nfields <= 0) {
			command = true;
		}
		for (int c = 0; c < nfields; c++) {
			auto type =
			    PostgresOidToDuckDB(bind.type_config, PQftype(description->res, c), PQfmod(description->res, c));
			auto name_ptr = PQfname(description->res, c);
			std::string name = name_ptr ? name_ptr : "unnamed";
			bind.names.push_back(name);
			bind.types.push_back(std::move(type));
		}
	} else if (!bind.params.empty() && HasMultipleStatements(bind.sql)) {
		ThrowError(ErrorCode::BINDER, "query parameters cannot be used with multiple statements");
	}
	if (command) {
		bind.command_only = true;
		bind.names.clear();
		bind.types.clear();
		input.AddResultColumn("rowcount", factory.ParseType("BIGINT"));
		if (suppress_output) {
			input.SetStatementResult(duckdb::cxx::StatementResult::NOTHING);
		} else if (return_changed_rows) {
			input.SetStatementResult(duckdb::cxx::StatementResult::CHANGED_ROWS);
		}
	} else {
		// DuckDB matches column names case-insensitively: duplicates get a suffix
		for (idx_t c = 0; c < bind.names.size(); c++) {
			auto name = bind.names[c];
			for (idx_t suffix = 1;; suffix++) {
				bool duplicate = false;
				for (auto &existing : names) {
					duplicate = duplicate || pgutil::CIEquals(existing, name);
				}
				if (!duplicate) {
					break;
				}
				name = bind.names[c] + "_" + std::to_string(suffix);
			}
			names.push_back(name);
			input.AddResultColumn(name, bind.types[c].ToLogicalType(factory));
		}
	}
	bind.SetTablePages(context, *database, 0, false);
	if (modifies_database) {
		using duckdb::cxx::DatabaseAccess;
		input.RegisterDatabaseAccess(bind.database_name, !*modifies_database        ? DatabaseAccess::READ
		                                                 : bind.clear_catalog_cache ? DatabaseAccess::ALTER_CATALOG
		                                                                            : DatabaseAccess::MODIFY_DATA);
		if (*modifies_database) {
			PgDatabase::GetTransaction(context, bind.database_name, true);
		}
	}
	input.SetBindData<PgScanBindData>(std::move(bind));
}

void PostgresQueryBindQuery(TableFunction::BindInput &input) {
	PostgresQueryBind(input, false);
}

void PostgresQueryBindExecute(TableFunction::BindInput &input) {
	PostgresQueryBind(input, true);
}

void PostgresQueryToString(TableFunction::ToStringInput &input) {
	auto &bind = input.GetBindData<PgScanBindData>();
	if (!bind.preliminary_queries.empty()) {
		std::string queries;
		for (auto &query : bind.preliminary_queries) {
			queries += (queries.empty() ? "" : "\n") + query;
		}
		input.Set("Preliminary Queries", queries);
	}
	input.Set("SQL", bind.sql);
}

//===--------------------------------------------------------------------===//
// postgres_clear_cache
//===--------------------------------------------------------------------===//
struct ClearCacheState {
	bool finished = false;
};

void ClearCacheBind(TableFunction::BindInput &input) {
	input.AddResultColumn("Success", input.GetContext().GetFactory().ParseType("BOOLEAN"));
	input.SetBindData<bool>(true);
}

void ClearCacheInit(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<ClearCacheState>();
}

void ClearCacheExec(TableFunction::ExecInput &input) {
	auto &state = input.GetGlobalState<ClearCacheState>();
	if (state.finished) {
		return;
	}
	// the catalog of an attached Postgres database is read per transaction: nothing is kept across statements
	state.finished = true;
}

} // namespace

void RegisterPostgresFunctions(Extension &extension, Factory &factory) {
	auto varchar = factory.ParseType("VARCHAR");
	auto any = factory.CreateType(LogicalTypeId::ANY);

	for (bool execute : {false, true}) {
		auto function = CreatePostgresScanFunction(factory);
		function.SetName(execute ? "postgres_execute" : "postgres_query")
		    .SetBindCallback(execute ? PostgresQueryBindExecute : PostgresQueryBindQuery)
		    .SetToStringCallback(PostgresQueryToString);
		function.GetSignature()
		    .AddParameter("database", varchar)
		    .AddParameter("sql", varchar)
		    .AddKwargs("options", any);
		function.GetDocs().SetDescription(execute ? "Runs a statement in an attached Postgres database"
		                                          : "Runs a query in an attached Postgres database");
		extension.Register(function);
	}

	auto clear_cache = TableFunction::Create(factory);
	clear_cache.SetName("postgres_clear_cache")
	    .SetBindCallback(ClearCacheBind)
	    .SetInitGlobalCallback(ClearCacheInit)
	    .SetExecCallback(ClearCacheExec);
	clear_cache.GetDocs().SetDescription("Clears the cached catalog of the attached Postgres databases");
	extension.Register(clear_cache);
}

} // namespace postgres_scanner
