//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_catalog.hpp
//
// Postgres databases attached with ATTACH ... (TYPE postgres), as a virtual
// catalog of the stable C++ API.
//===----------------------------------------------------------------------===//

#pragma once

#include "pg_connection.hpp"
#include "pg_types.hpp"

#include "dbconnector/pool.hpp"

#include <deque>
#include <map>
#include <memory>
#include <mutex>

namespace postgres_scanner {

class PgDatabase;
class PgSchema;
class PgTransaction;

enum class PgIsolationLevel { READ_COMMITTED, REPEATABLE_READ, SERIALIZABLE };
enum class PgTextProtocolMode { AUTO, TEXT, BINARY };
enum class PgQueryMode { AUTO, COPY_BINARY, PLAIN_QUERY_BINARY, PLAIN_QUERY_TEXT };

PgQueryMode GetQueryMode(Context &context);

//! A column of a Postgres table, as read from its catalog
struct PgColumnInfo {
	//! The name of the column in DuckDB, and in Postgres (they differ when two names only differ in case)
	std::string name;
	std::string pg_name;
	PgType type;
	//! The type of the column as Postgres writes it, e.g. "character varying(10)"
	std::string pg_type_sql;
	bool not_null = false;
	//! 'd' for a default of Postgres, 'g' for a generated column, 0 otherwise
	char default_kind = 0;
	std::string comment;
};

struct PgTableInfo {
	std::string schema;
	std::string name;
	bool is_view = false;
	std::vector<PgColumnInfo> columns;
	//! PRIMARY KEY and UNIQUE constraints, in DuckDB's SQL
	std::vector<std::string> constraints;
	int64_t pages = 0;
	bool has_children = false;
	std::string comment;
};

//===--------------------------------------------------------------------===//
// Connection pool
//===--------------------------------------------------------------------===//
using PgPooledConnection = dbconnector::pool::PooledConnection<PGConnection>;

//! The connections of an attached database: the connections of its transactions, of the threads of its scans and
//! the pinned connections (postgres_pin_connection, CONNECT)
class PgConnectionPool final : public dbconnector::pool::ConnectionPool<PGConnection> {
public:
	PgConnectionPool(dbconnector::pool::ConnectionPoolConfig config, std::string connection_string,
	                 std::string attach_path);
	~PgConnectionPool() override;

	static dbconnector::pool::ConnectionPoolConfig CreateConfig(Context &context);

	bool PoolEnabled() {
		return GetMaxConnections() > 0;
	}
	//! A connection for another thread of a scan: nothing when the pool has no connection to spare
	bool TryGetConnection(PgPooledConnection &connection);

protected:
	std::unique_ptr<PGConnection> CreateNewConnection() override;
	bool CheckConnectionHealthy(PGConnection &conn) override;
	bool CheckConnectionAliveNoRoundTrip(PGConnection &conn) override;
	void ResetConnection(PGConnection &conn) override;

private:
	const std::string connection_string;
	const std::string attach_path;
};

//! The rows of a query read in parts, from the connection or from what was buffered of them when the connection of
//! the transaction was needed for something else
class PgResultStream {
public:
	PgResultStream(PGConnection &connection, PgTransaction *transaction, bool copy, int result_format);
	~PgResultStream();

	//! Sends the query
	void Begin(Context *context, const std::string &query);
	//! COPY: the next row of the data, false at its end. The buffer stays valid until the next call
	bool NextCopyRow(Context *context, const char *&data, idx_t &size);
	//! A plain query: the next chunk of rows, nothing at the end
	std::unique_ptr<PGResult> NextChunk(Context *context);
	//! Reads the rest of the rows from the connection, so that it can be used for something else
	void Detach(Context *context);

private:
	void ReleaseBuffer();
	friend class PgTransaction;
	//! Sends the query, the lock of the transaction connection is held
	void BeginLocked(Context *context, const std::string &query);

private:
	PGConnection &connection;
	PgTransaction *transaction;
	bool copy;
	int result_format;
	std::mutex lock;
	bool active = false;
	bool detached = false;
	char *pq_buffer = nullptr;
	std::string current_row;
	std::deque<std::string> buffered_rows;
	std::deque<std::unique_ptr<PGResult>> buffered_chunks;
};

class PgTransaction final : public VirtualCatalogTransaction {
public:
	PgTransaction(PgDatabase &database, bool read_only);
	~PgTransaction() override;

	void Commit(Context &context) override;
	void Rollback(Context &context) override;

	PgDatabase &GetDatabase() {
		return database;
	}
	//! The connection of the transaction, in the transaction (begun first) and not used by a scan
	PGConnection &GetConnection(Context *context);
	//! Runs a query in the transaction
	std::unique_ptr<PGResult> Query(Context *context, const std::string &query);
	void Execute(Context *context, const std::string &query) {
		Query(context, query);
	}
	std::vector<std::unique_ptr<PGResult>> ExecuteQueries(Context *context, const std::string &queries);
	//! Begins a stream on the transaction connection: the stream that was reading from it before is buffered
	void BeginStream(Context *context, PgResultStream &stream, const std::string &query);
	//! The connection, in the transaction and not used by a stream, for as long as the lock is held
	std::unique_lock<std::recursive_mutex> LockConnection(Context *context, PGConnection *&connection);
	void ReleaseStream(PgResultStream &stream);

	//! The schemas of the database, read once per transaction
	const std::vector<std::string> &GetSchemaNames(Context &context);
	PgSchema *GetSchema(Context &context, const std::string &name);
	//! The table or view, read on first use and kept for the transaction
	VirtualCatalogEntry *GetTable(Context &context, PgSchema &schema, const std::string &name);
	std::vector<VirtualCatalogEntry *> ListTables(Context &context, PgSchema &schema);
	//! A view as the table it is read through
	VirtualCatalogEntry *GetViewTable(Context &context, PgSchema &schema, const std::string &name);
	std::vector<std::pair<std::string, std::string>> ListIndexes(Context &context, PgSchema &schema);
	VirtualIndexEntry *GetIndex(Context &context, PgSchema &schema, const std::string &name);
	const PgType *LookupType(Context &context, const std::string &schema, const std::string &name);
	std::string GetTemporarySchema(Context &context);

	//! Forgets what was read of the catalog
	void ClearCache();
	void ClearSchemaCache(const std::string &schema);
	VirtualCatalogEntry &Keep(std::unique_ptr<VirtualCatalogEntry> entry);

	bool IsReadOnly() const {
		return read_only;
	}
	//! Refuses a query outside the transaction while the transaction is open or read-only, as the original does
	void CheckExecutionWithoutTransaction();

private:
	void LoadTypes(Context &context);
	std::vector<PgTableInfo> LoadTables(Context &context, const std::string &schema, const std::string &table);
	VirtualCatalogEntry &BuildEntry(Context &context, PgSchema &schema, PgTableInfo info, bool as_view_table);

private:
	PgDatabase &database;
	bool read_only;
	std::recursive_mutex connection_lock;
	PgPooledConnection connection;
	bool started = false;
	PgResultStream *active_stream = nullptr;

	std::recursive_mutex cache_lock;
	bool schemas_loaded = false;
	std::vector<std::string> schema_names;
	std::map<std::string, PgSchema *> schemas;
	//! By schema, then by table name
	std::map<std::string, std::map<std::string, VirtualCatalogEntry *>> tables;
	std::map<std::string, std::map<std::string, VirtualCatalogEntry *>> view_tables;
	std::map<std::string, bool> tables_listed;
	std::map<std::string, std::vector<std::pair<std::string, std::string>>> indexes;
	std::map<std::string, std::map<std::string, VirtualIndexEntry *>> index_entries;
	bool types_loaded = false;
	std::map<std::pair<std::string, std::string>, PgType> custom_types;
	std::string temporary_schema;
	std::vector<std::unique_ptr<VirtualCatalogEntry>> owned_entries;
};

class PgSchema final : public VirtualSchemaEntry {
public:
	PgSchema(PgDatabase &database, const std::string &name);

	const std::string &GetPgName() const {
		return pg_name;
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override;
	void ListTables(TableListInput &input) override;
	VirtualTableEntry &CreateTable(TableCreateInput &input) override;
	VirtualViewEntry &CreateView(ViewCreateInput &input) override;
	void DropTable(VirtualTableEntry &table, TableDropInput &input) override;
	void DropView(VirtualViewEntry &view, ViewDropInput &input) override;
	void AlterTable(VirtualTableEntry &table, TableAlterInput &input) override;
	void SetComment(VirtualCatalogEntry &entry, CommentInput &input) override;
	VirtualIndexEntry *FindIndex(IndexFindInput &input) override;
	void ListIndexes(IndexListInput &input) override;
	VirtualIndexEntry *CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) override;
	void DropIndex(VirtualIndexEntry &index, IndexDropInput &input) override;

	PgDatabase &GetPgDatabase();

private:
	std::string pg_name;
};

class PgTable final : public VirtualTableEntry {
public:
	PgTable(PgSchema &schema, const VirtualTableInfo &info, PgTableInfo table_info);

	void BindScan(ScanBindInput &input) override;
	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override;

	const PgTableInfo &GetInfo() const {
		return table_info;
	}
	//! Whether the row id of a row has the OID of the table that stores it
	bool HasTableOidRowId() const;

private:
	PgTableInfo table_info;
};

//! The name of the table a view of Postgres is read through
std::string ViewTableName(const std::string &view_name);

class PgDatabase final : public VirtualDatabase {
public:
	explicit PgDatabase(VirtualCatalog::AttachInput &input);
	~PgDatabase() override;

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &input) override;
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override;
	void ListSchemas(SchemaListInput &input) override;
	VirtualSchemaEntry &CreateSchema(SchemaCreateInput &input) override;
	void DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &input) override;
	void OnDetach(Context &context) override;
	uint64_t GetDatabaseSize(DatabaseSizeInput &input) override;

	const std::string &GetName() const {
		return name;
	}
	const std::string &GetConnectionString() const {
		return connection_string;
	}
	const std::string &GetAttachPath() const {
		return attach_path;
	}
	const std::string &GetDefaultSchema() const {
		return default_schema;
	}
	const std::vector<std::string> &GetSchemaFilter() const {
		return schema_filter;
	}
	PgIsolationLevel GetIsolationLevel() const {
		return isolation_level;
	}
	bool IsReadOnly() const {
		return read_only;
	}
	const PostgresVersion &GetVersion() const {
		return version;
	}
	//! Whether a scan reads the text protocol (rather than the binary COPY or a binary query)
	bool UseTextProtocol(Context &context) const;
	const VirtualScanFunction &GetScanFunction() const {
		return scan_function;
	}
	PgConnectionPool &GetPool() {
		return *pool;
	}
	const std::shared_ptr<PgConnectionPool> &GetPoolPtr() const {
		return pool;
	}
	//! The connection a CONNECT session of the context runs on, pinned in the pool
	uint64_t GetConnectSessionConnection(Context &context);
	void PushdownQuery(QueryPushdownInput &input) override;
	//! Claims a SELECT the core offers, as a postgres_query of the query translated to Postgres SQL
	void PushdownRemoteQuery(QueryPushdownInput &input);
	//! Whether the database orders strings by their bytes, as DuckDB does
	bool HasBinaryCollation(Context &context);
	//! Whether the server maps the case of all characters, as DuckDB does
	bool HasUnicodeCaseMapping(Context &context);
	//! Whether plain scans of a table run as parallel ctid scans, as the settings at attach time say
	bool ParallelScansSupported() const {
		return parallel_scans_supported;
	}
	//! The attached Postgres databases the context can see
	static std::vector<PgDatabase *> ListAttached(Context &context);
	//! BEGIN TRANSACTION ISOLATION LEVEL ... [READ ONLY]
	std::string BeginTransactionQuery() const;
	std::unique_ptr<PGConnection> Connect();
	bool RemotePushdownEnabled() const {
		return remote_pushdown;
	}

	//! The transaction the connection of the context runs on the attached Postgres database of that name
	static PgTransaction &GetTransaction(Context &context, const std::string &database_name, bool modifies);
	static PgDatabase *Find(Context &context, const std::string &database_name);
	//! The database, or the original's binder error for a database that is not attached or not a Postgres database
	static PgDatabase &FindOrThrow(Context &context, const std::string &database_name);
	//! The database, or the original's error for a database that was detached since the statement was bound
	static PgDatabase &FindAttached(Context &context, const std::string &database_name);

private:
	void CheckCollation(Context &context);

private:
	std::string name;
	std::string attach_path;
	std::string connection_string;
	std::string default_schema;
	std::vector<std::string> schema_filter;
	PgIsolationLevel isolation_level = PgIsolationLevel::REPEATABLE_READ;
	PgTextProtocolMode text_protocol_mode = PgTextProtocolMode::AUTO;
	bool read_only;
	PostgresVersion version;
	VirtualScanFunction scan_function;
	std::shared_ptr<PgConnectionPool> pool;
	bool remote_pushdown = true;
	std::mutex collation_lock;
	bool collation_checked = false;
	bool parallel_scans_supported = false;
	bool binary_collation = false;
	bool unicode_case_mapping = false;
};

//! The scan function of the tables, built per database
TableFunction CreatePostgresScanFunction(Factory &factory);

} // namespace postgres_scanner
