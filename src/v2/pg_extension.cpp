#include "duckdb_cpp_extension.hpp"

#include "pg_catalog.hpp"
#include "pg_scan.hpp"

#include <algorithm>
#include <thread>

using namespace duckdb::cxx;
using namespace postgres_scanner;

namespace {

// clang-format off
const char *const SECRET_OPTION_NAMES[] = {
    "host", "hostaddr", "port", "dbname", "user", "password", "passfile", "require_auth", "channel_binding",
    "connect_timeout", "client_encoding", "options", "application_name", "fallback_application_name", "keepalives",
    "keepalives_idle", "keepalives_interval", "keepalives_count", "tcp_user_timeout", "replication", "gssencmode",
    "sslmode", "requiressl", "sslnegotiation", "sslcompression", "sslcert", "sslkey", "sslkeylogfile", "sslpassword",
    "sslcertmode", "sslrootcert", "sslcrl", "sslcrldir", "sslsni", "requirepeer", "ssl_min_protocol_version",
    "ssl_max_protocol_version", "min_protocol_version", "max_protocol_version", "krbsrvname", "gsslib",
    "gssdelegation", "scram_client_key", "scram_server_key", "service", "target_session_attrs", "load_balance_hosts",
    "oauth_issuer", "oauth_client_id", "oauth_client_secret", "oauth_scope", "uri"};
// clang-format on

const char *ResolveSecretAlias(const std::string &name) {
	if (name == "database") {
		return "dbname";
	}
	if (name == "hostname") {
		return "host";
	}
	if (name == "username") {
		return "user";
	}
	return nullptr;
}

void CreatePostgresSecret(SecretFunction::CreateInput &input) {
	auto &statement = input.GetInput();
	auto &output = input.GetOutput();
	auto &factory = input.GetContext().GetFactory();
	for (auto &key : statement.GetKeys()) {
		auto value = statement.GetValue(key);
		if (!value) {
			continue;
		}
		auto lower = pgutil::Lower(key);
		std::string name = lower;
		auto alias = ResolveSecretAlias(lower);
		if (alias) {
			name = alias;
		}
		bool known = false;
		for (auto option : SECRET_OPTION_NAMES) {
			known = known || name == option;
		}
		if (!known) {
			throw InvalidInputException("Unknown named parameter for a Postgres secret: '" + key + "'");
		}
		output.SetValue(name, Value::Create(factory, varchar_t(value->ToText())));
	}
	for (auto key : {"password", "sslpassword", "oauth_client_secret", "uri"}) {
		output.AddRedactedKey(key);
	}
}

void AddOption(Extension &extension, Factory &factory, const char *name, const char *type, const Value &value,
               const char *description, CustomOption::UpdateCallback update = nullptr, bool global = false,
               bool global_only = false) {
	auto option = CustomOption::Create(factory);
	option.SetName(name).SetType(factory.ParseType(type)).SetDefaultValue(value).SetDescription(description);
	if (global || global_only) {
		option.SetDefaultScope(SettingScope::GLOBAL);
	}
	if (global_only) {
		option.SetSupportsScope(SettingScope::SESSION, false);
	}
	if (update) {
		option.SetUpdateCallback(update);
	}
	extension.Register(option);
}

uint64_t DefaultPoolSize() {
	auto threads = static_cast<uint64_t>(std::thread::hardware_concurrency() * 3 / 2);
	return std::min<uint64_t>(std::max<uint64_t>(threads, 4), 32);
}

//! The deprecated pg_connection_limit: applies to the attached pools and is mirrored into pg_pool_max_connections, as
//! in the original
void SetConnectionLimit(Context &context, SettingScope scope, uint64_t limit) {
	for (auto database : PgDatabase::ListAttached(context)) {
		database->GetPool().SetMaxConnections(limit);
	}
	context.GetConfig().SetOption("pg_pool_max_connections", Value::Create(context.GetFactory(), limit), scope);
}

void UpdateConnectionLimit(CustomOption::UpdateInput &input) {
	auto value = input.GetValue();
	SetConnectionLimit(input.GetContext(), input.GetScope(),
	                   value.IsNull() ? DefaultPoolSize() : value.Get<uint64_t>());
}

//! The deprecated pg_connection_cache: disabling it sets the connection limit to 0
void UpdateConnectionCache(CustomOption::UpdateInput &input) {
	auto value = input.GetValue();
	bool enabled = value.IsNull() || value.Get<bool>();
	uint64_t limit = enabled ? DefaultPoolSize() : 0;
	auto &context = input.GetContext();
	context.GetConfig().SetOption("pg_connection_limit", Value::Create(context.GetFactory(), limit), input.GetScope());
}

void SetDebugShowQueries(CustomOption::UpdateInput &input) {
	auto value = input.GetValue();
	SetDebugPrintQueries(!input.IsReset() && !value.IsNull() && value.Get<bool>());
}

//! The settings that change what is read of the catalog of Postgres
void ClearCacheOnSetting(CustomOption::UpdateInput &) {
	PgDatabase::ClearAllCaches();
}

void ValidateQueryMode(CustomOption::UpdateInput &input) {
	if (input.IsReset()) {
		return;
	}
	auto value = input.GetValue();
	if (value.IsNull()) {
		throw InvalidInputException("Invalid NULL query mode specified");
	}
	auto mode = pgutil::Lower(value.ToText());
	if (mode != "auto" && mode != "copy_binary" && mode != "plain_query_binary" && mode != "plain_query_text") {
		throw InvalidInputException("Invalid query mode specified, must be on of: 'AUTO', 'COPY_BINARY', "
		                            "'PLAIN_QUERY_BINARY', 'PLAIN_QUERY_TEXT'");
	}
}

void ValidateNullByteReplacement(CustomOption::UpdateInput &input) {
	if (input.IsReset()) {
		return;
	}
	auto value = input.GetValue();
	if (value.IsNull()) {
		return;
	}
	auto text = value.ToText();
	if (text.find('\0') != std::string::npos) {
		ThrowError(ErrorCode::BINDER, "NULL byte replacement string cannot contain NULL values");
	}
}

void ValidatePoolAcquireMode(CustomOption::UpdateInput &input) {
	if (input.IsReset()) {
		return;
	}
	auto value = input.GetValue();
	auto mode = value.IsNull() ? std::string() : pgutil::Lower(value.ToText());
	if (mode != "force" && mode != "wait" && mode != "try") {
		throw InvalidInputException("Invalid pool acquire mode, must be one of: 'force', 'wait', 'try'");
	}
	if (mode != "force") {
		auto pool_size = UnsignedSetting(input.GetContext(), "pg_pool_max_connections");
		if (pool_size && *pool_size == 0) {
			throw InvalidInputException("pg_pool_pool_acquire_mode='" + mode +
			                            "' requires pg_pool_max_connections > 0 (pooling enabled)");
		}
	}
}

} // namespace

DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();

	RegisterPostgresFunctions(extension, factory);
	RegisterPostgresBinaryFunctions(extension, factory);
	RegisterPostgresHstoreFunctions(extension, factory);
	RegisterPostgresDucklakeFunctions(extension, factory);

	auto log_type = LogType::Create(factory);
	log_type.SetName(POSTGRES_QUERY_LOG_TYPE)
	    .SetLevel(LogLevel::LOG_DEBUG)
	    .SetMessageType(factory.ParseType("STRUCT(query VARCHAR, duration_ms BIGINT)"));
	extension.Register(log_type);

	auto varchar = factory.ParseType("VARCHAR");
	auto secret = SecretFunction::Create(factory);
	secret.SetType("postgres").SetProvider("config").SetDefault();
	for (auto name : SECRET_OPTION_NAMES) {
		secret.AddNamedParameter(name, varchar);
	}
	for (auto alias : {"database", "hostname", "username"}) {
		secret.AddNamedParameter(alias, varchar);
	}
	secret.SetCreateCallback(CreatePostgresSecret);
	extension.Register(secret);

	auto boolean = [&](bool value) {
		return Value::Create(factory, value);
	};
	auto u64 = [&](uint64_t value) {
		return Value::Create(factory, value);
	};
	auto text = [&](const std::string &value) {
		return Value::Create(factory, varchar_t(value));
	};
	auto null = [&](const char *type) {
		return Value::CreateNull(factory, factory.ParseType(type));
	};
	AddOption(extension, factory, "pg_query_mode", "VARCHAR", text("AUTO"),
	          "Query mode, one of: 'AUTO', 'COPY_BINARY', 'PLAIN_QUERY_BINARY', 'PLAIN_QUERY_TEXT'", ValidateQueryMode);
	AddOption(extension, factory, "pg_use_binary_copy", "BOOLEAN", boolean(true),
	          "Whether or not to use BINARY copy to read data");
	AddOption(extension, factory, "pg_use_ctid_scan", "BOOLEAN", boolean(true),
	          "Whether or not to parallelize scanning using table ctids");
	AddOption(extension, factory, "pg_pages_per_task", "UBIGINT", u64(DEFAULT_PAGES_PER_TASK),
	          "The amount of pages per task");
	AddOption(extension, factory, "pg_connection_limit", "UBIGINT", u64(DefaultPoolSize()),
	          "The maximum amount of concurrent Postgres connections. This option is deprecated, instead use \"SET "
	          "pg_pool_max_connections = 42\"",
	          UpdateConnectionLimit, true, true);
	AddOption(extension, factory, "pg_array_as_varchar", "BOOLEAN", boolean(false),
	          "Read Postgres arrays as varchar - enables reading mixed dimensional arrays");
	AddOption(extension, factory, "pg_numeric_as_varchar", "BOOLEAN", boolean(false),
	          "Read Postgres numerics without precision and scale or precision > 38 as varchar instead of double");
	AddOption(extension, factory, "pg_numeric_nan_as_null", "BOOLEAN", boolean(false),
	          "Read Postgres numeric NaN value as NULL instead of throwing an error");
	AddOption(extension, factory, "pg_connection_cache", "BOOLEAN", boolean(true),
	          "Whether or not to use the connection pooling. This option is deprecated, instead to disable the "
	          "connection pooling use \"SET pg_pool_max_connections=0\"",
	          UpdateConnectionCache, true, true);
	AddOption(extension, factory, "pg_enable_remote_pushdown", "BOOLEAN", boolean(true),
	          "Whether or not to push down whole queries into Postgres for newly attached databases");
	AddOption(extension, factory, "pg_enable_filter_pushdown", "BOOLEAN", boolean(true),
	          "Whether or not to use filter pushdown");
	AddOption(extension, factory, "pg_check_column_types", "BOOLEAN", boolean(true),
	          "Whether or not to check that the types of the columns that a query reads from or writes to Postgres "
	          "tables were not changed since the tables were loaded into the catalog. The query fails when they were, "
	          "instead of returning or storing wrong values. Scans that use the binary COPY protocol take one "
	          "additional round trip for each connection, INSERT and UPDATE statements that are not pushed down take "
	          "one");
	AddOption(extension, factory, "pg_null_byte_replacement", "VARCHAR", null("VARCHAR"),
	          "When writing NULL bytes to Postgres, replace them with the given character",
	          ValidateNullByteReplacement);
	AddOption(extension, factory, "pg_debug_show_queries", "BOOLEAN", boolean(false),
	          "DEBUG SETTING: print all queries sent to Postgres to stdout", SetDebugShowQueries);
	AddOption(extension, factory, "pg_oauth_token", "VARCHAR", null("VARCHAR"),
	          "OAuth bearer token for PostgreSQL OAUTHBEARER authentication. Takes priority over the PGOAUTHTOKEN "
	          "environment variable");
	AddOption(extension, factory, "pg_use_text_protocol", "BOOLEAN", boolean(false),
	          "Whether or not to use TEXT protocol to read data. This is slower, but provides better compatibility "
	          "with non-Postgres systems");
	AddOption(extension, factory, "pg_use_information_schema_introspection", "BOOLEAN", boolean(false),
	          "Use SQL-standard information_schema views for ATTACH-time schema discovery instead of pg_catalog.For "
	          "compatibility with pg protocol compatible databases like spanner, cockroach, redshift, ...",
	          ClearCacheOnSetting);
	AddOption(extension, factory, "pg_staleness_query_enabled", "BOOLEAN", boolean(false),
	          "Whether or not the table catalog cache checks Postgres for external DDL changes before serving a cache "
	          "hit, once per statement",
	          ClearCacheOnSetting, true);
	AddOption(extension, factory, "pg_staleness_query", "VARCHAR", null("VARCHAR"),
	          "Custom query used in place of the default table staleness query when pg_staleness_query_enabled "
	          "resolves to true",
	          ClearCacheOnSetting, true);
	AddOption(extension, factory, "pg_statement_timeout_millis", "UINTEGER", null("UINTEGER"),
	          "Postgres statement timeout in milliseconds to set on scan connections");
	AddOption(extension, factory, "pg_idle_in_transaction_timeout_millis", "UINTEGER", null("UINTEGER"),
	          "Postgres idle in transaction timeout in milliseconds to set on scan connections");
	AddOption(extension, factory, "pg_pool_acquire_mode", "VARCHAR", text("force"),
	          "How to acquire connections from the pool: 'force' (always connect, ignore pool limit), 'wait' (block "
	          "until available), 'try' (fail immediately if unavailable) (default: force)",
	          ValidatePoolAcquireMode, true);
	AddOption(extension, factory, "pg_pool_max_connections", "UBIGINT", u64(DefaultPoolSize()),
	          "Maximum number of connections that are allowed to be cached in a connection pool for each attached "
	          "Postgres database",
	          nullptr, true);
	AddOption(extension, factory, "pg_pool_wait_timeout_millis", "UBIGINT", u64(30000),
	          "Maximum number of milliseconds to wait when acquiring a connection from a pool where all available "
	          "connections are already taken",
	          nullptr, true);
	AddOption(extension, factory, "pg_pool_enable_thread_local_cache", "BOOLEAN", boolean(false),
	          "Whether to enable the connection caching in thread-local cache", nullptr, true);
	AddOption(extension, factory, "pg_pool_max_lifetime_millis", "UBIGINT", u64(0),
	          "Maximum number of milliseconds the connection can be kept open", nullptr, true);
	AddOption(extension, factory, "pg_pool_idle_timeout_millis", "UBIGINT", u64(60000),
	          "Maximum number of milliseconds the connection can be kept idle in the pool", nullptr, true);
	AddOption(extension, factory, "pg_pool_enable_reaper_thread", "BOOLEAN", boolean(true),
	          "Whether to enable the connection pool reaper thread", nullptr, true);
	AddOption(extension, factory, "pg_pool_health_check_query", "VARCHAR", text("SELECT 1"),
	          "The query that is used to check that the connection is healthy", nullptr, true);
	AddOption(extension, factory, "pg_pool_alive_bypass_window_millis", "UBIGINT", u64(500),
	          "Number of milliseconds after returning the connection to the pool, during which the connection is "
	          "considered to be alive",
	          nullptr, true);

	auto catalog = VirtualCatalog::Create<PgDatabase>(factory, POSTGRES_CATALOG_TYPE);
	// as the original: PG_INSERT, PG_CREATE_TABLE_AS, PG_UPDATE and PG_DELETE
	catalog.SetOperatorPrefix("PG");
	// Postgres checks the columns of an alteration, with its own messages, as in the original
	catalog.SetValidatesAlterations(true);
	// Postgres refuses a DROP of the other kind of entry, with its own message, as in the original
	catalog.SetValidatesDropKinds(true);
	extension.Register(catalog);
}
