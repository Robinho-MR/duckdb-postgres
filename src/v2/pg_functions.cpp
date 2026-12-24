#include "pg_column_check.hpp"
#include "pg_scan.hpp"
#include "pg_writer.hpp"

#include <cctype>
#include <cstring>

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

void AppendBigEndian(std::string &out, uint64_t value, idx_t bytes) {
	for (idx_t i = bytes; i > 0; i--) {
		out.push_back(static_cast<char>((value >> ((i - 1) * 8)) & 0xFF));
	}
}

//! A query parameter as the original sends it: strings as text, integers and floats in the binary format
void AddQueryParam(PgQueryParams &params, const Value &value, Oid type) {
	params.types.push_back(type);
	params.formats.push_back(1);
	params.is_null.push_back(value.IsNull());
	params.values.emplace_back();
	if (value.IsNull()) {
		return;
	}
	auto &data = params.values.back();
	switch (value.GetLogicalType().GetTypeId()) {
	case LogicalTypeId::VARCHAR:
		data = std::string(value.Get<varchar_t>().view());
		params.formats.back() = 0;
		break;
	case LogicalTypeId::TINYINT:
		AppendBigEndian(data, static_cast<uint16_t>(value.Get<int8_t>()), 2);
		break;
	case LogicalTypeId::UTINYINT:
		AppendBigEndian(data, value.Get<uint8_t>(), 2);
		break;
	case LogicalTypeId::SMALLINT:
		AppendBigEndian(data, static_cast<uint16_t>(value.Get<int16_t>()), 2);
		break;
	case LogicalTypeId::USMALLINT:
		AppendBigEndian(data, value.Get<uint16_t>(), 4);
		break;
	case LogicalTypeId::INTEGER:
		AppendBigEndian(data, static_cast<uint32_t>(value.Get<int32_t>()), 4);
		break;
	case LogicalTypeId::UINTEGER:
		AppendBigEndian(data, value.Get<uint32_t>(), 8);
		break;
	case LogicalTypeId::BIGINT:
		AppendBigEndian(data, static_cast<uint64_t>(value.Get<int64_t>()), 8);
		break;
	case LogicalTypeId::FLOAT: {
		auto number = value.Get<float>();
		uint32_t bits;
		std::memcpy(&bits, &number, sizeof(bits));
		AppendBigEndian(data, bits, 4);
		break;
	}
	case LogicalTypeId::DOUBLE: {
		auto number = value.Get<double>();
		uint64_t bits;
		std::memcpy(&bits, &number, sizeof(bits));
		AppendBigEndian(data, bits, 8);
		break;
	}
	default:
		ThrowError(ErrorCode::BINDER, "Unsupported parameter type: " + value.GetLogicalType().ToText());
	}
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

//! A pinned connection taken out of its pool for the duration of a call, pinned back when it ends
struct PinnedConnectionHolder {
	PgPooledConnection connection;
	~PinnedConnectionHolder() {
		if (connection) {
			try {
				connection.PinBack();
			} catch (...) {
				// the pool of the connection is gone
			}
		}
	}
};

//! Prepares and describes the query together with the statements that check the columns it was written for: one
//! round trip. The checked columns come first, when their types have changed the query itself can be invalid
std::unique_ptr<PGResult> DescribeWithCheck(Context &context, PGConnection &connection, const PgColumnCheck &check,
                                            const std::string &sql,
                                            const std::shared_ptr<PgPreparedStatement> &statement) {
	auto commands = check.GetCommands();
	auto name = statement ? statement->name : std::string();
	commands.emplace_back(name, sql);
	connection.PrepareAndDescribe(&context, commands);
	auto &command = commands.back();
	bool prepared = command.prepare_result && PQresultStatus(command.prepare_result->res) == PGRES_COMMAND_OK;
	auto close_statement = [&]() {
		if (prepared && !name.empty()) {
			try {
				connection.ClosePrepared(name);
			} catch (...) {
				// the statement is dropped with the session at the latest
			}
		}
	};
	try {
		check.Verify(context, connection, commands);
	} catch (...) {
		close_statement();
		throw;
	}
	if (!prepared) {
		connection.ThrowOwnedResultError(command.prepare_result ? command.prepare_result->res : nullptr,
		                                 ErrorCode::INVALID, "Failed to prepare query: ");
	}
	if (!command.describe_result || PQresultStatus(command.describe_result->res) != PGRES_COMMAND_OK) {
		close_statement();
		connection.ThrowOwnedResultError(command.describe_result ? command.describe_result->res : nullptr,
		                                 ErrorCode::INVALID, "Failed to describe prepared statement: ");
	}
	return std::move(command.describe_result);
}

void PostgresQueryBind(TableFunction::BindInput &input, bool execute) {
	const char *function_name = execute ? "postgres_execute" : "postgres_query";
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	PgScanBindData bind;
	bind.database_name = TextArgument(input, 0, function_name);
	bind.sql = StripTrailingSemicolon(TextArgument(input, 1, function_name));
	auto database = &PgDatabase::FindOrThrow(context, bind.database_name);
	bool prepare = true;
	bool suppress_output = false;
	bool return_changed_rows = false;
	std::optional<bool> modifies_database;
	std::optional<PgQueryMode> query_mode;
	bool has_params = false;
	std::vector<Value> param_values;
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
				param_values.push_back(value.GetChild(i));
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
			bind.pinned_connection_id = value.Get<uint64_t>();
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
	} else if (!param_values.empty()) {
		mode = PgQueryMode::PLAIN_QUERY_BINARY;
	}
	bind.query_mode = mode;
	bind.use_text_protocol =
	    mode == PgQueryMode::AUTO ? database->UseTextProtocol(context) : mode == PgQueryMode::PLAIN_QUERY_TEXT;
	bind.type_config = PgTypeConfig::FromContext(context);
	bind.check_column_types = PgColumnCheck::IsEnabled(context);
	bind.redshift = database->GetVersion().type_v == PostgresInstanceType::REDSHIFT;
	bind.bind_transaction = PgDatabase::GetTransaction(context, bind.database_name, false).GetSerial();
	// the columns that a query that is pushed down was written for
	std::shared_ptr<PgColumnCheck> column_check;
	if (bind.pinned_connection_id == 0 && bind.use_transaction) {
		column_check = PgDatabase::GetTransaction(context, bind.database_name, false).TakeColumnCheck(bind.sql);
	}

	// as in the original, the query is prepared: a query of more than one statement fails to prepare
	bool command = !prepare;
	if (!prepare && !param_values.empty()) {
		ThrowError(ErrorCode::BINDER, "query parameters cannot be used with 'prepare=FALSE'");
	}
	std::vector<std::string> names;
	if (!command) {
		// prepare the query to read the types of its parameters and of its result
		PinnedConnectionHolder pinned;
		PgPooledConnection own_connection;
		PGConnection *connection;
		std::unique_lock<std::recursive_mutex> guard;
		if (bind.pinned_connection_id > 0) {
			pinned.connection = UnpinConnection(*database, bind.pinned_connection_id);
			connection = &pinned.connection.GetConnection();
		} else if (bind.use_transaction) {
			guard = PgDatabase::GetTransaction(context, bind.database_name, false).LockConnection(&context, connection);
		} else {
			PgDatabase::GetTransaction(context, bind.database_name, false).CheckExecutionWithoutTransaction();
			own_connection = database->GetPool().Acquire();
			connection = &own_connection.GetConnection();
		}
		// a COPY does not execute the statement, it only needs the description of the unnamed one. Otherwise the
		// scan executes the named statement when it runs the same query on the same session
		bool copy = !(bind.use_text_protocol || mode == PgQueryMode::PLAIN_QUERY_BINARY);
		std::shared_ptr<PgPreparedStatement> statement;
		if (!copy || !param_values.empty()) {
			statement = std::make_shared<PgPreparedStatement>();
			statement->name = PgPreparedStatement::GenerateName();
			statement->query = bind.sql;
			statement->connection = connection;
			statement->session_id = connection->GetSessionId();
		}
		auto description = column_check
		                       ? DescribeWithCheck(context, *connection, *column_check, bind.sql, statement)
		                       : connection->Describe(&context, bind.sql, statement ? statement->name : std::string());
		// the statement is closed when the bind fails after it was prepared
		struct CloseOnFailure {
			std::shared_ptr<PgPreparedStatement> statement;
			PGConnection *connection;
			~CloseOnFailure() {
				if (statement && statement->IsUsableOn(*connection)) {
					statement->closed = true;
					try {
						connection->ClosePrepared(statement->name);
					} catch (...) {
						// the statement is dropped with the session at the latest
					}
				}
			}
		} close_on_failure {statement, connection};
		auto nparams = static_cast<idx_t>(PQnparams(description->res));
		if (nparams != param_values.size()) {
			ThrowError(ErrorCode::BINDER,
			           "Incorrect number of parameters specified, expected: " + std::to_string(nparams) +
			               ", actual: " + std::to_string(param_values.size()));
		}
		for (idx_t p = 0; p < nparams; p++) {
			AddQueryParam(bind.params, param_values[p], PQparamtype(description->res, static_cast<int>(p)));
		}
		auto nfields = PQnfields(description->res);
		if (nfields > 0 && copy && database->GetVersion().type_v == PostgresInstanceType::REDSHIFT) {
			ThrowError(ErrorCode::BINDER,
			           "Redshift does not support the binary COPY protocol (requested with the 'COPY_BINARY' query "
			           "mode or the USE_TEXT_PROTOCOL FALSE attach option), use query mode 'PLAIN_QUERY_BINARY' or "
			           "'PLAIN_QUERY_TEXT'");
		}
		bind.prepared_statement = std::move(close_on_failure.statement);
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
			PgColumnType column_type;
			column_type.oid = PQftype(description->res, c);
			column_type.type_modifier = PQfmod(description->res, c);
			bind.column_types.push_back(column_type);
		}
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
	PgDatabase::ClearAllCaches();
	state.finished = true;
}

//===--------------------------------------------------------------------===//
// postgres_configure_pool
//===--------------------------------------------------------------------===//
struct DoneState {
	bool done = false;
};

void DoneInit(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<DoneState>();
}

struct ConfigurePoolBindData {
	std::optional<std::string> catalog_name;
	std::optional<std::string> acquire_mode;
	std::optional<uint64_t> max_connections;
	std::optional<uint64_t> wait_timeout_millis;
	std::optional<bool> enable_thread_local_cache;
	std::optional<uint64_t> max_lifetime_millis;
	std::optional<uint64_t> idle_timeout_millis;
	std::optional<bool> enable_reaper_thread;
	std::optional<std::string> health_check_query;
	std::optional<uint64_t> alive_bypass_window_millis;
};

const char *const POOL_COLUMNS[][2] = {{"catalog_name", "VARCHAR"},
                                       {"acquire_mode", "VARCHAR"},
                                       {"available_connections", "UBIGINT"},
                                       {"total_connections", "UBIGINT"},
                                       {"max_connections", "UBIGINT"},
                                       {"wait_timeout_millis", "UBIGINT"},
                                       {"cache_hits", "UBIGINT"},
                                       {"cache_misses", "UBIGINT"},
                                       {"try_failures", "UBIGINT"},
                                       {"thread_local_cache_enabled", "BOOLEAN"},
                                       {"thread_local_cache_hits", "UBIGINT"},
                                       {"thread_local_cache_misses", "UBIGINT"},
                                       {"max_lifetime_millis", "UBIGINT"},
                                       {"idle_timeout_millis", "UBIGINT"},
                                       {"reaper_thread_running", "BOOLEAN"},
                                       {"reaper_thread_period_millis", "UBIGINT"},
                                       {"health_check_query", "VARCHAR"},
                                       {"alive_bypass_window_millis", "UBIGINT"}};

const char *const POOL_OPTIONS[][2] = {{"catalog_name", "VARCHAR"},
                                       {"acquire_mode", "VARCHAR"},
                                       {"max_connections", "UBIGINT"},
                                       {"wait_timeout_millis", "UBIGINT"},
                                       {"enable_thread_local_cache", "BOOLEAN"},
                                       {"max_lifetime_millis", "UBIGINT"},
                                       {"idle_timeout_millis", "UBIGINT"},
                                       {"enable_reaper_thread", "BOOLEAN"},
                                       {"health_check_query", "VARCHAR"},
                                       {"alive_bypass_window_millis", "UBIGINT"}};

void ConfigurePoolBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	for (auto &column : POOL_COLUMNS) {
		input.AddResultColumn(column[0], factory.ParseType(column[1]));
	}
	ConfigurePoolBindData bind;
	bool any_option = false;
	auto counts = input.GetArgumentCounts();
	for (auto index = counts.NamedOffset() + counts.named_fixed; index < counts.Total(); index++) {
		auto name = pgutil::Lower(input.GetArgName(index));
		auto value = input.GetConstantArgument(index);
		if (value.IsNull()) {
			continue;
		}
		if (name == "catalog_name") {
			bind.catalog_name = value.ToText();
			continue;
		}
		any_option = true;
		if (name == "acquire_mode") {
			auto mode = value.ToText();
			try {
				dbconnector::pool::AcquireModeHelpers::FromString(mode);
			} catch (std::exception &ex) {
				ThrowError(ErrorCode::BINDER, ex.what());
			}
			bind.acquire_mode = mode;
		} else if (name == "max_connections") {
			bind.max_connections = value.Get<uint64_t>();
		} else if (name == "wait_timeout_millis") {
			bind.wait_timeout_millis = value.Get<uint64_t>();
		} else if (name == "enable_thread_local_cache") {
			bind.enable_thread_local_cache = value.Get<bool>();
		} else if (name == "max_lifetime_millis") {
			bind.max_lifetime_millis = value.Get<uint64_t>();
		} else if (name == "idle_timeout_millis") {
			bind.idle_timeout_millis = value.Get<uint64_t>();
		} else if (name == "enable_reaper_thread") {
			bind.enable_reaper_thread = value.Get<bool>();
		} else if (name == "health_check_query") {
			bind.health_check_query = value.ToText();
		} else if (name == "alive_bypass_window_millis") {
			bind.alive_bypass_window_millis = value.Get<uint64_t>();
		}
	}
	if (!bind.catalog_name && any_option) {
		ThrowError(ErrorCode::BINDER, "'catalog_name' argument must be specified to change any option value on the "
		                              "connection pool of this catalog");
	}
	input.SetBindData<ConfigurePoolBindData>(std::move(bind));
}

void ConfigurePoolExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<ConfigurePoolBindData>();
	auto &state = input.GetGlobalState<DoneState>();
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto output = input.GetOutputChunk();
	if (state.done) {
		for (idx_t c = 0; c < output.GetVectorCount(); c++) {
			output.GetVector(c).SetSize(0);
		}
		return;
	}
	state.done = true;
	std::vector<PgDatabase *> databases;
	for (auto database : PgDatabase::ListAttached(context)) {
		if (!bind.catalog_name || database->GetName() == *bind.catalog_name) {
			databases.push_back(database);
		}
	}
	if (bind.catalog_name && databases.empty()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Catalog not found, name: '" + *bind.catalog_name + "'");
	}
	if (bind.catalog_name) {
		auto &pool = databases[0]->GetPool();
		if (bind.acquire_mode) {
			pool.SetAcquireMode(*bind.acquire_mode);
		}
		if (bind.max_connections) {
			pool.SetMaxConnections(*bind.max_connections);
		}
		if (bind.wait_timeout_millis) {
			pool.SetWaitTimeoutMillis(*bind.wait_timeout_millis);
		}
		if (bind.enable_thread_local_cache) {
			pool.SetThreadLocalCacheEnabled(*bind.enable_thread_local_cache);
		}
		if (bind.max_lifetime_millis) {
			pool.SetMaxLifetimeMillis(*bind.max_lifetime_millis);
		}
		if (bind.idle_timeout_millis) {
			pool.SetIdleTimeoutMillis(*bind.idle_timeout_millis);
		}
		if (bind.enable_reaper_thread) {
			if (*bind.enable_reaper_thread) {
				pool.EnsureReaperRunning();
			} else {
				pool.ShutdownReaper();
			}
		}
		if (bind.health_check_query) {
			pool.SetHealthCheckQuery(*bind.health_check_query);
		}
		if (bind.alive_bypass_window_millis) {
			pool.SetAliveBypassWindowMillis(*bind.alive_bypass_window_millis);
		}
	}
	auto rows = databases.size();
	for (idx_t c = 0; c < output.GetVectorCount(); c++) {
		output.GetVector(c).SetSize(rows);
	}
	for (idx_t r = 0; r < rows; r++) {
		auto &pool = databases[r]->GetPool();
		idx_t c = 0;
		auto set = [&](const Value &value) {
			output.GetVector(c++).SetValue(r, value);
		};
		auto u64 = [&](uint64_t value) {
			set(Value::Create(factory, value));
		};
		set(Value::Create(factory, varchar_t(databases[r]->GetName())));
		set(Value::Create(factory, varchar_t(dbconnector::pool::AcquireModeHelpers::ToString(pool.GetAcquireMode()))));
		u64(pool.GetAvailableConnections());
		u64(pool.GetTotalConnections());
		u64(pool.GetMaxConnections());
		u64(pool.GetWaitTimeoutMillis());
		u64(pool.GetCacheHits());
		u64(pool.GetCacheMisses());
		u64(pool.GetTryFailures());
		set(Value::Create(factory, pool.IsThreadLocalCacheEnabled()));
		u64(pool.GetThreadLocalCacheHits());
		u64(pool.GetThreadLocalCacheMisses());
		u64(pool.GetMaxLifetimeMillis());
		u64(pool.GetIdleTimeoutMillis());
		set(Value::Create(factory, pool.IsReaperRunning()));
		u64(pool.GetReaperPeriodMillis());
		set(Value::Create(factory, varchar_t(pool.GetHealthCheckQuery())));
		u64(pool.GetAliveBypassWindowMillis());
	}
}

//===--------------------------------------------------------------------===//
// postgres_pin_connection / postgres_close_pinned_connection
//===--------------------------------------------------------------------===//
PgDatabase &FindDatabaseByName(Context &context, const std::string &name) {
	return PgDatabase::FindOrThrow(context, name);
}

void PinConnectionExec(ScalarFunction::ExecInput &input) {
	auto value = input.GetArg(0).GetValue(0);
	if (value.IsNull()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Specified attached database name must be not null");
	}
	auto &context = input.GetContext();
	auto &database = FindDatabaseByName(context, value.ToText());
	auto &pool = database.GetPool();
	auto id = pool.PinConnection(pool.ForceAcquire());
	auto result = input.GetResult();
	auto count = input.GetRowCount();
	result.SetSize(count);
	for (idx_t r = 0; r < count; r++) {
		result.GetDataMutable<uint64_t>()[r] = id;
	}
}

void ClosePinnedConnectionExec(ScalarFunction::ExecInput &input) {
	auto name_value = input.GetArg(0).GetValue(0);
	if (name_value.IsNull()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Specified catalog name must be not null");
	}
	auto id_value = input.GetArg(1).GetValue(0);
	if (id_value.IsNull()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Specified connection ID must be not null");
	}
	auto &context = input.GetContext();
	auto &database = FindDatabaseByName(context, name_value.ToText());
	{ auto connection = UnpinConnection(database, id_value.Get<uint64_t>()); }
	auto result = input.GetResult();
	auto count = input.GetRowCount();
	result.SetSize(count);
	for (idx_t r = 0; r < count; r++) {
		result.GetValidityMutable().SetInvalid(r);
	}
}

} // namespace

PgPooledConnection UnpinConnection(PgDatabase &database, uint64_t connection_id) {
	try {
		return database.GetPool().UnpinConnection(connection_id);
	} catch (dbconnector::pool::PoolException &ex) {
		ThrowError(ErrorCode::INVALID_INPUT, ex.what());
	}
}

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

	auto configure_pool = TableFunction::Create(factory);
	configure_pool.SetName("postgres_configure_pool")
	    .SetBindCallback(ConfigurePoolBind)
	    .SetInitGlobalCallback(DoneInit)
	    .SetExecCallback(ConfigurePoolExec);
	for (auto &option : POOL_OPTIONS) {
		configure_pool.GetSignature().AddTypedKwarg("options", option[0], factory.ParseType(option[1]));
	}
	configure_pool.GetDocs().SetDescription(
	    "Shows and changes the connection pools of the attached Postgres databases");
	extension.Register(configure_pool);

	auto ubigint = factory.ParseType("UBIGINT");
	auto pin = ScalarFunction::Create(factory);
	pin.SetName("postgres_pin_connection").SetExecCallback(PinConnectionExec);
	pin.GetSignature().AddParameter(varchar).SetReturnType(ubigint);
	pin.SetNullHandling(FunctionNullHandling::SPECIAL)
	    .SetFallibility(FunctionFallibility::FALLIBLE)
	    .SetStability(FunctionStability::VOLATILE);
	extension.Register(pin);

	auto close_pinned = ScalarFunction::Create(factory);
	close_pinned.SetName("postgres_close_pinned_connection").SetExecCallback(ClosePinnedConnectionExec);
	close_pinned.GetSignature().AddParameter(varchar).AddParameter(ubigint).SetReturnType(factory.ParseType("BOOLEAN"));
	close_pinned.SetNullHandling(FunctionNullHandling::SPECIAL)
	    .SetFallibility(FunctionFallibility::FALLIBLE)
	    .SetStability(FunctionStability::VOLATILE);
	extension.Register(close_pinned);
}

} // namespace postgres_scanner
