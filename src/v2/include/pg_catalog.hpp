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

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>

namespace postgres_scanner {

class PgDatabase;
class PgSchema;
class PgTransaction;
class PgTableSet;
class PgColumnCheck;
struct PgCatalogItem;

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
	//! The OID and the modifier of the type, a scan checks that they have not changed
	PgColumnType pg_column_type;
	//! The schema-qualified name of the Postgres type, empty for arrays or when it is not known
	std::string pg_type_name;
	bool not_null = false;
	//! 'd' for a default of Postgres, 'g' for a generated column, 0 otherwise
	char default_kind = 0;
	//! For a table created in this database: the DuckDB type it was created with when it only differs by its alias
	//! (e.g. JSON), and its default as DuckDB SQL, as the original keeps the created entry
	std::string create_type_sql;
	std::string create_default;
	std::string comment;
};

struct PgTableInfo {
	std::string schema;
	std::string name;
	bool is_view = false;
	std::vector<PgColumnInfo> columns;
	//! PRIMARY KEY and UNIQUE constraints, in DuckDB's SQL
	std::vector<std::string> constraints;
	//! The (DuckDB) names of the columns of the primary key
	std::vector<std::string> primary_key;
	//! The (DuckDB) names of the columns of the primary key and of each unique constraint
	std::vector<std::vector<std::string>> unique_keys;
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
	//! The errors of the connections that say a table or a column does not exist
	const std::shared_ptr<std::atomic<uint64_t>> &GetStaleCatalogErrors() const {
		return stale_catalog_errors;
	}

protected:
	std::unique_ptr<PGConnection> CreateNewConnection() override;
	bool CheckConnectionHealthy(PGConnection &conn) override;
	bool CheckConnectionAliveNoRoundTrip(PGConnection &conn) override;
	void ResetConnection(PGConnection &conn) override;

private:
	const std::string connection_string;
	const std::string attach_path;
	const std::shared_ptr<std::atomic<uint64_t>> stale_catalog_errors = std::make_shared<std::atomic<uint64_t>>(0);
};

//! The rows of a query read in parts, from the connection or from what was buffered of them when the connection of
//! the transaction was needed for something else
class PgResultStream {
public:
	PgResultStream(PGConnection &connection, PgTransaction *transaction, bool copy, int result_format);
	~PgResultStream();

	//! The parameters the query is sent with, and the statement prepared for it in bind. Set before Begin; both must
	//! outlive the stream
	void SetParams(const PgQueryParams *query_params) {
		params = query_params;
	}
	void SetPreparedStatement(std::shared_ptr<PgPreparedStatement> statement) {
		prepared = std::move(statement);
	}
	//! The connection keeps its session after the scan (a pinned connection): the statement is closed when the stream
	//! is destroyed, the rest of its result is read for that
	void SetCloseOnDestroy(bool value) {
		close_on_destroy = value;
	}
	//! Sends the query. A plain query runs the prepared statement when it is the same query on the same session; the
	//! statement is closed otherwise, and once its result has been read
	void Begin(Context *context, const std::string &query);
	//! COPY: the next row of the data, false at its end. The buffer stays valid until the next call
	bool NextCopyRow(Context *context, const char *&data, idx_t &size);
	//! A plain query: the next chunk of rows, nothing at the end
	std::unique_ptr<PGResult> NextChunk(Context *context);
	//! Reads the rest of the rows from the connection, so that it can be used for something else. They are kept in a
	//! collection of DuckDB's buffer manager, subject to the memory limit
	void Detach(Context *context);

private:
	void ReleaseBuffer();
	friend class PgTransaction;
	//! Sends the query, the lock of the transaction connection is held
	void BeginLocked(Context *context, const std::string &query);
	//! Closes the prepared statement if it is still prepared on the connection; the lock of the stream is held
	void ClosePreparedLocked();
	//! Appends a row of COPY data, or the rows of a chunk of a plain query, to the buffered rows
	void BufferCopyRow(Context &context, std::string_view row);
	void BufferChunk(Context &context, std::unique_ptr<PGResult> chunk);
	void FlushBuffer();
	//! The next buffered chunk of the collection, false at its end
	bool ScanBuffer();
	//! The scanned chunk as the result of a plain query
	std::unique_ptr<PGResult> RebuildChunk();

private:
	PGConnection &connection;
	PgTransaction *transaction;
	bool copy;
	int result_format;
	const PgQueryParams *params = nullptr;
	std::shared_ptr<PgPreparedStatement> prepared;
	//! The prepared statement was executed: it is closed once its result is read
	bool executed_prepared = false;
	bool close_on_destroy = false;
	std::mutex lock;
	bool active = false;
	bool detached = false;
	char *pq_buffer = nullptr;
	std::string current_row;
	//! The buffered rows: COPY data as one BLOB per row, or the fields of a plain query as one BLOB column each
	std::unique_ptr<ColumnDataCollection> buffer;
	std::unique_ptr<ColumnDataCollection::AppendState> append_state;
	std::unique_ptr<DataChunk> append_chunk;
	idx_t append_rows = 0;
	std::unique_ptr<ColumnDataCollection::SharedScanState> scan_state;
	std::unique_ptr<ColumnDataCollection::WorkerScanState> worker_state;
	std::unique_ptr<DataChunk> scan_chunk;
	std::unique_ptr<Vector> scan_vector;
	std::unique_ptr<VectorReader<std::string_view>> scan_reader;
	idx_t scan_row = 0;
	//! The columns of the chunks of a plain query, to rebuild them from the buffer
	std::vector<std::string> field_names;
	std::vector<PGresAttDesc> field_descriptions;
	//! Rows kept as they are: the chunks of a plain query without columns, and the rows read without a context
	std::deque<std::unique_ptr<PGResult>> buffered_chunks;
	std::deque<std::string> fallback_rows;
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
	//! A number that is unique in the process for every transaction
	uint64_t GetSerial() const {
		return serial;
	}
	//! Passes the check of the columns of a query that is pushed down to the bind of its postgres_query: they are
	//! described in the same round trip as the query
	void SetColumnCheck(const std::string &sql, std::shared_ptr<PgColumnCheck> check);
	//! Returns nothing when there is nothing to check
	std::shared_ptr<PgColumnCheck> TakeColumnCheck(const std::string &sql);
	//! The query whose modification was left to DuckDB: its queries run locally too, as in the original
	std::optional<idx_t> declined_modification_query;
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

	//! Runs queries that read the catalog for a cache that is checked for changes made in Postgres. A transaction that
	//! has taken its snapshot in an earlier statement (REPEATABLE READ) reads the catalog as it was then, while
	//! Postgres runs the statements of the transaction with the catalog as it is now: such a transaction reads the
	//! catalog on another connection, unless it has changed something itself (only its own connection sees that)
	std::vector<std::unique_ptr<PGResult>> ExecuteCatalogQueries(Context &context, const std::string &queries);
	//! The transaction has written something in Postgres
	void SetWritten() {
		has_written = true;
	}

	std::vector<std::string> GetSchemaNames(Context &context);
	PgSchema *GetSchema(Context &context, const std::string &name);
	//! The table or view, from the cache of the database
	VirtualCatalogEntry *GetTable(Context &context, PgSchema &schema, const std::string &name);
	std::vector<VirtualCatalogEntry *> ListTables(Context &context, PgSchema &schema);
	//! A view as the table it is read through
	VirtualCatalogEntry *GetViewTable(Context &context, PgSchema &schema, const std::string &name);
	std::vector<std::pair<std::string, std::string>> ListIndexes(Context &context, PgSchema &schema);
	VirtualIndexEntry *GetIndex(Context &context, PgSchema &schema, const std::string &name);
	std::string GetTemporarySchema(Context &context);

	//! Forgets the indexes that the transaction has read
	void ClearIndexCache();
	VirtualCatalogEntry &Keep(std::unique_ptr<VirtualCatalogEntry> entry);
	//! Keeps a cached entry alive until the transaction ends
	PgCatalogItem &ReferenceEntry(const std::shared_ptr<PgCatalogItem> &entry);

	//! Staleness checks compare the cached entries with what a new connection sees in Postgres. A transaction can see
	//! something else: an older snapshot, or its own changes. It loads an entry (name) or all the entries (empty
	//! name) of a set only once for a revision marker (signature) that a check has found in Postgres
	void SetReconciled(PgTableSet &set, const std::string &name, const std::string &signature, idx_t checked_at);
	//! Whether the transaction has already loaded the entry for this revision marker
	bool IsReconciled(PgTableSet &set, const std::string &name, const std::string &signature, idx_t checked_at);
	//! PgStalenessCheck::checked_at of the last check for which IsReconciled has returned true
	idx_t ReconciledAt(PgTableSet &set, const std::string &name);
	//! The entry was created, changed or dropped by this transaction: it is not checked until the transaction ends
	void SetOwnChange(PgTableSet &set, const std::string &name);
	//! The transaction has created or dropped the entry: a rollback removes it from the shared cache
	void AddModifiedEntry(const std::shared_ptr<PgTableSet> &set, const std::string &name);

	bool IsReadOnly() const {
		return read_only;
	}
	//! Refuses a query outside the transaction while the transaction is open or read-only, as the original does
	void CheckExecutionWithoutTransaction();

private:
	//! Whether the catalog queries of the transaction see everything that was committed before the active statement
	bool SeesCurrentCatalog(Context &context);
	//! Whether the transaction has written something in Postgres, or that is not known
	bool HasWritten(Context &context);
	//! The Postgres transaction begins with the query the context runs
	void SetStarted(Context *context);
	//! After a rollback, the cache must not keep what the transaction has created or dropped
	void InvalidateModifiedEntries();

private:
	PgDatabase &database;
	bool read_only;
	const uint64_t serial;
	std::mutex column_checks_lock;
	std::map<std::string, std::shared_ptr<PgColumnCheck>> column_checks;
	std::recursive_mutex connection_lock;
	PgPooledConnection connection;
	bool started = false;
	//! The DuckDB query that has begun the Postgres transaction
	idx_t started_query = 0;
	bool has_written = false;
	PgResultStream *active_stream = nullptr;

	std::recursive_mutex cache_lock;
	std::map<std::string, std::vector<std::pair<std::string, std::string>>> indexes;
	std::map<std::string, std::map<std::string, VirtualIndexEntry *>> index_entries;
	std::string temporary_schema;
	//! Destroyed after owned_entries: the index entries refer to the tables
	std::map<const PgCatalogItem *, std::shared_ptr<PgCatalogItem>> referenced_entries;
	std::vector<std::unique_ptr<VirtualCatalogEntry>> owned_entries;
	struct ReconciledEntry {
		std::string signature;
		idx_t checked_at = 0;
	};
	std::mutex staleness_lock;
	std::map<std::pair<const PgTableSet *, std::string>, ReconciledEntry> reconciled;
	std::mutex modified_lock;
	std::vector<std::pair<std::weak_ptr<PgTableSet>, std::string>> modified_entries;
};

//! How the cached tables of a schema are checked for changes that were made in Postgres by someone else
enum class PgStalenessMode {
	//! The entries are never checked once they are loaded
	NONE,
	//! Every entry has its own revision marker: a lookup checks (and reloads) only the entry it returns
	PER_ENTRY,
	//! The entries have one revision marker (custom staleness query): all of them are reloaded when it changes
	WHOLE_SET
};

//! The revision markers that a staleness query has read from Postgres
struct PgStalenessCheck {
	//! A DuckDB query number higher than the ones of the statements that have started before the check: the check has
	//! seen everything that was committed before they started
	idx_t checked_at = 0;
	//! Snapshot of the server (pg_current_snapshot) taken right before the markers were read, empty if not available
	std::string snapshot;
	//! PER_ENTRY: entry name -> identity and revision marker
	std::map<std::string, std::string> signatures;
	//! WHOLE_SET: the result of the staleness query
	std::string set_signature;
};

//! A table or a view of Postgres, shared by the transactions that use it
struct PgCatalogItem {
	std::shared_ptr<VirtualCatalogEntry> entry;
	//! A view: the table it is read through
	std::shared_ptr<VirtualCatalogEntry> view_table;
};

struct PgCaseInsensitiveLess {
	bool operator()(const std::string &a, const std::string &b) const;
};

//! The tables and views of a schema, cached for all the transactions of the database
class PgTableSet {
public:
	PgTableSet(PgSchema &schema, PgDatabase &database);

	PgCatalogItem *GetEntry(Context &context, PgTransaction &transaction, const std::string &name);
	void Scan(Context &context, PgTransaction &transaction, const std::function<void(PgCatalogItem &)> &callback);
	//! Loads an entry that the transaction has created or changed, replacing the cached one
	//! `adjust`, when set, changes the info read from Postgres before the entry is built
	PgCatalogItem *LoadModifiedEntry(Context &context, PgTransaction &transaction, const std::string &name,
	                                 const std::function<void(PgTableInfo &)> &adjust = nullptr);
	//! The transaction has changed or dropped an entry of Postgres without loading it again
	void EntryModified(Context &context, PgTransaction &transaction, const std::string &name, bool dropped);
	//! An entry was dropped by the transaction
	void DropEntry(Context &context, PgTransaction &transaction, const std::string &name);
	//! Removes an entry from the cache (without dropping it): it is loaded again when it is looked up. Returns whether
	//! the entry was cached
	bool InvalidateEntry(const std::string &name);
	void ClearEntries();

private:
	struct EntryStaleness {
		//! Identity and revision marker of the entry when it was loaded, empty if not known
		std::string signature;
		//! Server snapshot taken before the marker was read (or confirmed) the last time
		std::string snapshot;
		//! PgStalenessCheck::checked_at of the last check that has confirmed the entry
		idx_t checked_at = 0;
	};

	PgStalenessMode StalenessMode(Context &context) const;
	std::string GetStalenessQuery(Context &context, const std::string &entry_name) const;
	std::string GetSnapshotQuery(Context &context) const;
	PgStalenessCheck RunStalenessCheck(Context &context, PgTransaction &transaction, const std::string &entry_name,
	                                   bool use_transaction_connection, const std::string &extra_query = std::string(),
	                                   std::unique_ptr<PGResult> *extra_result = nullptr);
	//! Must be called with load_lock held
	void LoadEntriesLocked(Context &context, PgTransaction &transaction);
	//! Must be called with load_lock held
	void ClearEntriesLocked();
	//! Returns with entry_lock held
	std::unique_lock<std::mutex> LoadEntriesForRead(Context &context, PgTransaction &transaction);
	void TryLoadEntries(Context &context, PgTransaction &transaction);
	//! Must be called with entry_lock held, entry_name receives the name of the entry in Postgres
	std::shared_ptr<PgCatalogItem> *FindEntryLocked(const std::string &name, std::string &entry_name);
	bool InvalidateEntryLocked(const std::string &name);
	//! Loads one entry from Postgres, replacing the cached one. Must be called with load_lock held
	PgCatalogItem *ReloadEntry(Context &context, PgTransaction &transaction, const std::string &name,
	                           const std::function<void(PgTableInfo &)> &adjust = nullptr);
	void VerifyEntry(Context &context, PgTransaction &transaction, const std::string &name);
	void VerifyEntries(Context &context, PgTransaction &transaction);
	bool SnapshotUnchanged(Context &context, idx_t query_number);
	void ReloadInvalidatedEntries(Context &context, PgTransaction &transaction);
	void SetEntryLoaded(Context &context, const std::string &name, const PgStalenessCheck &check);
	void SetEntryModified(Context &context, PgTransaction &transaction, const std::string &name, bool dropped);
	//! Remembers the entry for the active statement: it is removed from the cache if the statement fails because a
	//! table or a column does not exist in Postgres
	void RecordLookup(Context &context, const std::string &name);
	//! The query that loads the tables of the schema, or one of them
	std::string TableInfoQuery(Context &context, const std::string &table) const;
	std::unique_ptr<PGResult> RunLoadQuery(Context &context, PgTransaction &transaction, const std::string &query);
	std::vector<PgTableInfo> ParseTables(Context &context, PgTransaction &transaction, PGResult &result);
	std::shared_ptr<VirtualCatalogEntry> BuildEntry(Context &context, const PgTableInfo &info, bool as_view_table);
	std::shared_ptr<PgCatalogItem> BuildItem(Context &context, const PgTableInfo &info);
	//! Must be called with entry_lock held
	void AddEntryLocked(const std::string &name, std::shared_ptr<PgCatalogItem> item);

private:
	PgSchema &schema;
	PgDatabase &database;
	std::mutex entry_lock;
	std::mutex load_lock;
	std::map<std::string, std::shared_ptr<PgCatalogItem>> entries;
	std::map<std::string, std::string, PgCaseInsensitiveLess> entry_map;
	std::atomic<bool> is_loaded {false};
	std::atomic<std::thread::id> loading_thread;
	//! Entries that were removed from the cache and may still exist in Postgres (protected by entry_lock)
	std::set<std::string> invalidated_entries;
	//! Protected by entry_lock
	std::map<std::string, EntryStaleness> entry_staleness;
	std::string set_signature;
	std::string set_snapshot;
	idx_t set_checked_at = 0;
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
	std::optional<LogicalType> FindType(TypeFindInput &input) override;
	void ListTypes(TypeListInput &input) override;
	void CreateType(TypeCreateInput &input) override;
	void DropType(TypeDropInput &input) override;

	PgDatabase &GetPgDatabase();
	const std::shared_ptr<PgTableSet> &GetTables() {
		return tables;
	}
	//! The indexes created through the database as (table, index), the only ones known without pg_indexes
	std::vector<std::pair<std::string, std::string>> GetCreatedIndexes();

private:
	void ForgetCreatedIndexes(const std::string &table, const std::string &index);

private:
	std::string pg_name;
	std::shared_ptr<PgTableSet> tables;
	std::mutex created_index_lock;
	std::vector<std::pair<std::string, std::string>> created_indexes;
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

	//! The schemas of the database, cached for all the transactions
	std::vector<std::string> GetSchemaNames(Context &context, PgTransaction &transaction);
	PgSchema *GetSchema(Context &context, PgTransaction &transaction, const std::string &name);
	//! The schemas are read again when they are used the next time
	void InvalidateSchemaNames();
	const PgType *LookupType(Context &context, PgTransaction &transaction, const std::string &schema,
	                         const std::string &name);
	//! A type of the schema by its name, matched case-insensitively when no name matches exactly
	bool FindType(Context &context, PgTransaction &transaction, const std::string &schema, const std::string &name,
	              std::string &pg_name, PgType &type);
	std::vector<std::pair<std::string, PgType>> ListTypes(Context &context, PgTransaction &transaction,
	                                                      const std::string &schema);
	//! The types are read again when they are used the next time
	void InvalidateTypes();
	//! Whether the scans of the tables check that the types of the columns are still the ones in the catalog
	bool CheckColumnTypes(Context &context) const;
	//! The type of a column of a table was changed in Postgres: the table is removed from the cache when the query of
	//! the context ends with an error, and so are the other tables the query has looked up
	void MarkTableChanged(Context &context, const std::string &schema, const std::string &table);
	//! Forgets what was read of the catalog of Postgres
	void ClearCache();
	//! The same for all the attached Postgres databases
	static void ClearAllCaches();

	//! The number of the query the context runs. Staleness checks compare it with PgStalenessCheck::checked_at
	idx_t ActiveQuery(Context &context);
	//! PgStalenessCheck::checked_at for a check that starts now
	idx_t NextCheckNumber() const;
	//! Staleness checks: the snapshot of the server that a check has read outside of a transaction, with
	//! PgStalenessCheck::checked_at of that check. Only the latest one is kept
	void SetStalenessSnapshot(idx_t checked_at, const std::string &snapshot);
	//! The snapshot, if it was read after the query with this number has started
	bool GetStalenessSnapshot(idx_t query_number, std::string &snapshot, idx_t &checked_at);

private:
	void CheckCollation(Context &context);
	void LoadTypes(Context &context, PgTransaction &transaction);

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

	std::mutex schema_lock;
	bool schemas_loaded = false;
	std::vector<std::string> schema_names;
	//! The schema objects are kept: DuckDB identifies the entries of a schema by its object
	std::map<std::string, std::unique_ptr<PgSchema>> schemas;
	std::recursive_mutex type_lock;
	bool types_loaded = false;
	std::map<std::pair<std::string, std::string>, PgType> custom_types;
	//! The types that were cleared from the cache: the entries that are still in use point to them
	std::vector<std::map<std::pair<std::string, std::string>, PgType>> retired_types;
	//! The highest query number seen by a lookup in the database
	std::atomic<idx_t> highest_query {0};
	std::mutex staleness_snapshot_lock;
	std::string staleness_snapshot;
	idx_t staleness_snapshot_checked_at = 0;
};

//! The scan function of the tables, built per database
TableFunction CreatePostgresScanFunction(Factory &factory);

} // namespace postgres_scanner
