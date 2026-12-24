#include "pg_catalog.hpp"

#include <algorithm>
#include <set>

#include "pg_column_check.hpp"
#include "pg_scan.hpp"
#include "pg_writer.hpp"

#include <cstring>
#include <random>

namespace postgres_scanner {

PgQueryMode GetQueryMode(Context &context) {
	auto mode = StringSetting(context, "pg_query_mode");
	if (!mode) {
		return PgQueryMode::AUTO;
	}
	auto lower = pgutil::Lower(*mode);
	if (lower == "copy_binary") {
		return PgQueryMode::COPY_BINARY;
	}
	if (lower == "plain_query_binary") {
		return PgQueryMode::PLAIN_QUERY_BINARY;
	}
	if (lower == "plain_query_text") {
		return PgQueryMode::PLAIN_QUERY_TEXT;
	}
	return PgQueryMode::AUTO;
}

std::string ViewTableName(const std::string &view_name) {
	return "__postgres_view__" + view_name;
}

static const char VIEW_TABLE_PREFIX[] = "__postgres_view__";

//===--------------------------------------------------------------------===//
// The attached databases
//===--------------------------------------------------------------------===//
static std::mutex &RegistryLock() {
	static NoDestructor<std::mutex> lock;
	return *lock;
}

static std::set<PgDatabase *> &Registry() {
	static NoDestructor<std::set<PgDatabase *>> registry;
	return *registry;
}

static void RegisterDatabase(PgDatabase *database) {
	std::lock_guard<std::mutex> guard(RegistryLock());
	Registry().insert(database);
}

static void UnregisterDatabase(PgDatabase *database) {
	std::lock_guard<std::mutex> guard(RegistryLock());
	Registry().erase(database);
}

std::vector<PgDatabase *> PgDatabase::ListAttached(Context &context) {
	std::vector<PgDatabase *> candidates;
	{
		std::lock_guard<std::mutex> guard(RegistryLock());
		candidates.assign(Registry().begin(), Registry().end());
	}
	std::vector<PgDatabase *> result;
	for (auto database : candidates) {
		if (Find(context, database->GetName()) == database) {
			result.push_back(database);
		}
	}
	std::sort(result.begin(), result.end(), [](PgDatabase *a, PgDatabase *b) { return a->GetName() < b->GetName(); });
	return result;
}

//===--------------------------------------------------------------------===//
// Connection pool
//===--------------------------------------------------------------------===//
PgConnectionPool::PgConnectionPool(dbconnector::pool::ConnectionPoolConfig config, std::string connection_string_p,
                                   std::string attach_path_p)
    : dbconnector::pool::ConnectionPool<PGConnection>(std::move(config)),
      connection_string(std::move(connection_string_p)), attach_path(std::move(attach_path_p)) {
}

PgConnectionPool::~PgConnectionPool() = default;

bool PgConnectionPool::TryGetConnection(PgPooledConnection &connection) {
	PgPooledConnection acquired = PoolEnabled() ? TryAcquire() : ForceAcquire();
	if (!acquired) {
		return false;
	}
	connection = std::move(acquired);
	return true;
}

std::unique_ptr<PGConnection> PgConnectionPool::CreateNewConnection() {
	auto connection = PGConnection::Open(connection_string, attach_path);
	connection->SetStaleCatalogErrors(stale_catalog_errors);
	return connection;
}

bool PgConnectionPool::CheckConnectionHealthy(PGConnection &conn) {
	return conn.IsOpen() && conn.PingServer(GetHealthCheckQuery());
}

bool PgConnectionPool::CheckConnectionAliveNoRoundTrip(PGConnection &conn) {
	return conn.IsAliveNoRoundTrip();
}

void PgConnectionPool::ResetConnection(PGConnection &conn) {
	conn.Reset(GetHealthCheckQuery());
}

dbconnector::pool::ConnectionPoolConfig PgConnectionPool::CreateConfig(Context &context) {
	dbconnector::pool::ConnectionPoolConfig config;
	auto acquire_mode = StringSetting(context, "pg_pool_acquire_mode");
	if (acquire_mode && !acquire_mode->empty()) {
		config.acquire_mode = dbconnector::pool::AcquireModeHelpers::FromString(*acquire_mode);
	}
	auto unsigned_setting = [&](const char *name, uint64_t default_value) {
		auto value = UnsignedSetting(context, name);
		return value ? *value : default_value;
	};
	// the deprecated pg_connection_limit and pg_connection_cache are mirrored into it when they are set
	config.max_connections = unsigned_setting("pg_pool_max_connections", config.max_connections);
	config.wait_timeout_millis = unsigned_setting("pg_pool_wait_timeout_millis", config.wait_timeout_millis);
	config.tl_cache_enabled = BooleanSetting(context, "pg_pool_enable_thread_local_cache", config.tl_cache_enabled);
	config.max_lifetime_millis = unsigned_setting("pg_pool_max_lifetime_millis", config.max_lifetime_millis);
	config.idle_timeout_millis = unsigned_setting("pg_pool_idle_timeout_millis", config.idle_timeout_millis);
	config.start_reaper_thread = BooleanSetting(context, "pg_pool_enable_reaper_thread", config.start_reaper_thread);
	auto health_check = StringSetting(context, "pg_pool_health_check_query");
	if (health_check) {
		config.health_check_query = *health_check;
	}
	config.alive_bypass_window_millis =
	    unsigned_setting("pg_pool_alive_bypass_window_millis", config.alive_bypass_window_millis);
	return config;
}

//===--------------------------------------------------------------------===//
// Result streams
//===--------------------------------------------------------------------===//
PgResultStream::PgResultStream(PGConnection &connection, PgTransaction *transaction, bool copy, int result_format)
    : connection(connection), transaction(transaction), copy(copy), result_format(result_format) {
}

PgResultStream::~PgResultStream() {
	{
		std::lock_guard<std::mutex> guard(lock);
		ReleaseBuffer();
		// a stream on the transaction connection leaves the statement to the end of the transaction, whose connection
		// may be gone by now; a pooled connection drops it when it is reset
		if (close_on_destroy && !transaction) {
			try {
				ClosePreparedLocked();
			} catch (...) {
				// the statement is dropped with the session at the latest
			}
		}
		detached = true;
	}
	if (transaction) {
		transaction->ReleaseStream(*this);
	}
}

void PgResultStream::ReleaseBuffer() {
	if (pq_buffer) {
		PQfreemem(pq_buffer);
		pq_buffer = nullptr;
	}
}

void PgResultStream::ClosePreparedLocked() {
	if (!prepared || !prepared->IsUsableOn(connection)) {
		return;
	}
	prepared->closed = true;
	connection.ClosePrepared(prepared->name);
}

void PgResultStream::Begin(Context *context, const std::string &query) {
	if (transaction) {
		transaction->BeginStream(context, *this, query);
		return;
	}
	BeginLocked(context, query);
}

void PgResultStream::BeginLocked(Context *context, const std::string &query) {
	std::lock_guard<std::mutex> guard(lock);
	bool use_prepared = !copy && prepared && prepared->IsUsableOn(connection) && prepared->query == query;
	if (copy) {
		ClosePreparedLocked();
		connection.BeginCopyFrom(context, query);
	} else if (use_prepared) {
		executed_prepared = true;
		connection.BeginStream(context, query, result_format, params, prepared.get());
	} else {
		// the query was rewritten, or runs on another session: the statement is not needed
		ClosePreparedLocked();
		connection.BeginStream(context, query, result_format, params);
	}
	active = true;
}

bool PgResultStream::NextCopyRow(Context *context, const char *&data, idx_t &size) {
	std::lock_guard<std::mutex> guard(lock);
	ReleaseBuffer();
	if (detached) {
		if (!fallback_rows.empty()) {
			current_row = std::move(fallback_rows.front());
			fallback_rows.pop_front();
			data = current_row.data();
			size = current_row.size();
			return true;
		}
		if (!buffer) {
			return false;
		}
		while (!scan_reader || scan_row >= scan_chunk->GetRowCount()) {
			scan_reader.reset();
			scan_vector.reset();
			if (!ScanBuffer()) {
				return false;
			}
			scan_vector = std::make_unique<Vector>(scan_chunk->GetVector(0));
			scan_reader = std::make_unique<VectorReader<std::string_view>>(*scan_vector);
		}
		// the row stays valid until the next scan of the collection
		auto row = scan_reader->Get(scan_row++);
		data = row.data();
		size = static_cast<idx_t>(row.size());
		return true;
	}
	if (!active) {
		return false;
	}
	char *row_buffer = nullptr;
	int length = 0;
	if (!connection.ReadCopyData(context, row_buffer, length)) {
		active = false;
		return false;
	}
	pq_buffer = row_buffer;
	data = row_buffer;
	size = static_cast<idx_t>(length);
	return true;
}

std::unique_ptr<PGResult> PgResultStream::NextChunk(Context *context) {
	std::lock_guard<std::mutex> guard(lock);
	if (detached) {
		if (!buffered_chunks.empty()) {
			auto result = std::move(buffered_chunks.front());
			buffered_chunks.pop_front();
			return result;
		}
		if (!buffer || !ScanBuffer()) {
			return nullptr;
		}
		return RebuildChunk();
	}
	if (!active) {
		return nullptr;
	}
	auto result = connection.NextChunk(context);
	if (!result) {
		active = false;
		// the result of the statement has been read: it is closed now, as the original does
		if (executed_prepared) {
			ClosePreparedLocked();
		}
	}
	return result;
}

void PgResultStream::BufferCopyRow(Context &context, std::string_view row) {
	if (!buffer) {
		auto &factory = context.GetFactory();
		std::vector<LogicalType> types;
		types.push_back(factory.CreateType(LogicalTypeId::BLOB));
		buffer = std::make_unique<ColumnDataCollection>(factory, types);
		append_state = std::make_unique<ColumnDataCollection::AppendState>(buffer->CreateAppendState());
		append_chunk = std::make_unique<DataChunk>(factory, types);
		append_chunk->GetVector(0).SetSize(append_chunk->GetCapacity());
		append_rows = 0;
	}
	append_chunk->GetVector(0).AssignStringUnsafe(append_rows++, row);
	if (append_rows == append_chunk->GetCapacity()) {
		FlushBuffer();
	}
}

void PgResultStream::BufferChunk(Context &context, std::unique_ptr<PGResult> chunk) {
	auto columns = chunk->ColumnCount();
	if (columns == 0) {
		// a collection needs a column: rows without columns are kept as they are
		buffered_chunks.push_back(std::move(chunk));
		return;
	}
	if (!buffer) {
		auto &factory = context.GetFactory();
		std::vector<LogicalType> types;
		for (idx_t c = 0; c < columns; c++) {
			auto col = static_cast<int>(c);
			types.push_back(factory.CreateType(LogicalTypeId::BLOB));
			field_names.emplace_back(PQfname(chunk->res, col) ? PQfname(chunk->res, col) : "");
			PGresAttDesc description;
			description.name = nullptr;
			description.tableid = PQftable(chunk->res, col);
			description.columnid = PQftablecol(chunk->res, col);
			description.format = PQfformat(chunk->res, col);
			description.typid = PQftype(chunk->res, col);
			description.typlen = PQfsize(chunk->res, col);
			description.atttypmod = PQfmod(chunk->res, col);
			field_descriptions.push_back(description);
		}
		buffer = std::make_unique<ColumnDataCollection>(factory, types);
		append_state = std::make_unique<ColumnDataCollection::AppendState>(buffer->CreateAppendState());
		append_chunk = std::make_unique<DataChunk>(factory, types);
		for (idx_t c = 0; c < columns; c++) {
			append_chunk->GetVector(c).SetSize(append_chunk->GetCapacity());
		}
		append_rows = 0;
	}
	if (columns != field_descriptions.size()) {
		ThrowError(ErrorCode::INTERNAL, "Postgres result chunks have different column counts");
	}
	std::vector<Vector> vectors;
	for (idx_t c = 0; c < columns; c++) {
		vectors.push_back(append_chunk->GetVector(c));
	}
	auto rows = chunk->Count();
	for (idx_t row = 0; row < rows; row++) {
		for (idx_t c = 0; c < columns; c++) {
			if (chunk->IsNull(row, c)) {
				vectors[c].SetNull(append_rows);
			} else {
				vectors[c].AssignStringUnsafe(append_rows, chunk->GetView(row, c));
			}
		}
		append_rows++;
		if (append_rows == append_chunk->GetCapacity()) {
			vectors.clear();
			FlushBuffer();
			for (idx_t c = 0; c < columns; c++) {
				vectors.push_back(append_chunk->GetVector(c));
			}
		}
	}
}

void PgResultStream::FlushBuffer() {
	if (!append_chunk || append_rows == 0) {
		return;
	}
	auto columns = append_chunk->GetVectorCount();
	for (idx_t c = 0; c < columns; c++) {
		append_chunk->GetVector(c).SetSize(append_rows);
	}
	buffer->Append(*append_state, *append_chunk);
	append_chunk->Clear();
	for (idx_t c = 0; c < columns; c++) {
		append_chunk->GetVector(c).SetSize(append_chunk->GetCapacity());
	}
	append_rows = 0;
}

bool PgResultStream::ScanBuffer() {
	if (!scan_state) {
		scan_state = std::make_unique<ColumnDataCollection::SharedScanState>(buffer->CreateSharedScanState());
		worker_state = std::make_unique<ColumnDataCollection::WorkerScanState>(buffer->CreateWorkerScanState());
	}
	scan_row = 0;
	return buffer->Scan(*scan_state, *worker_state, *scan_chunk);
}

std::unique_ptr<PGResult> PgResultStream::RebuildChunk() {
	auto res = PQmakeEmptyPGresult(nullptr, PGRES_TUPLES_OK);
	if (!res) {
		ThrowError(ErrorCode::IO, "Failed to read the buffered Postgres result: out of memory");
	}
	auto result = std::make_unique<PGResult>(res);
	auto columns = field_descriptions.size();
	auto attributes = field_descriptions;
	for (idx_t c = 0; c < columns; c++) {
		attributes[c].name = field_names[c].data();
	}
	if (!PQsetResultAttrs(res, static_cast<int>(columns), attributes.data())) {
		ThrowError(ErrorCode::IO, "Failed to read the buffered Postgres result: out of memory");
	}
	std::vector<Vector> vectors;
	std::vector<VectorReader<std::string_view>> readers;
	vectors.reserve(columns);
	readers.reserve(columns);
	for (idx_t c = 0; c < columns; c++) {
		vectors.push_back(scan_chunk->GetVector(c));
		readers.emplace_back(vectors.back());
	}
	std::string value;
	auto rows = scan_chunk->GetRowCount();
	for (idx_t row = 0; row < rows; row++) {
		for (idx_t c = 0; c < columns; c++) {
			int ok;
			if (!readers[c].IsValid(row)) {
				ok = PQsetvalue(res, static_cast<int>(row), static_cast<int>(c), nullptr, -1);
			} else {
				// libpq copies the value, but takes it as a mutable buffer
				value.assign(readers[c].Get(row));
				ok = PQsetvalue(res, static_cast<int>(row), static_cast<int>(c), value.data(),
				                static_cast<int>(value.size()));
			}
			if (!ok) {
				ThrowError(ErrorCode::IO, "Failed to read the buffered Postgres result: out of memory");
			}
		}
	}
	scan_row = rows;
	return result;
}

void PgResultStream::Detach(Context *context) {
	std::lock_guard<std::mutex> guard(lock);
	if (detached) {
		return;
	}
	detached = true;
	if (!active) {
		return;
	}
	// the rest of the rows are buffered: the connection is needed for something else
	active = false;
	if (!context) {
		// without a context there is no buffer manager: the rows are kept in memory
		if (copy) {
			char *row_buffer = nullptr;
			int length = 0;
			while (connection.ReadCopyData(context, row_buffer, length)) {
				fallback_rows.emplace_back(row_buffer, static_cast<size_t>(length));
				PQfreemem(row_buffer);
				row_buffer = nullptr;
			}
		} else {
			while (auto result = connection.NextChunk(context)) {
				buffered_chunks.push_back(std::move(result));
			}
		}
	} else if (copy) {
		char *row_buffer = nullptr;
		int length = 0;
		while (connection.ReadCopyData(context, row_buffer, length)) {
			try {
				BufferCopyRow(*context, std::string_view(row_buffer, static_cast<size_t>(length)));
			} catch (...) {
				PQfreemem(row_buffer);
				throw;
			}
			PQfreemem(row_buffer);
			row_buffer = nullptr;
		}
	} else {
		while (auto result = connection.NextChunk(context)) {
			BufferChunk(*context, std::move(result));
		}
	}
	if (buffer) {
		FlushBuffer();
		append_state.reset();
		append_chunk.reset();
		std::vector<LogicalType> types;
		auto &factory = context->GetFactory();
		auto columns = copy ? idx_t(1) : field_descriptions.size();
		for (idx_t c = 0; c < columns; c++) {
			types.push_back(factory.CreateType(LogicalTypeId::BLOB));
		}
		scan_chunk = std::make_unique<DataChunk>(factory, types);
	}
	if (executed_prepared) {
		ClosePreparedLocked();
	}
}

//===--------------------------------------------------------------------===//
// Transaction
//===--------------------------------------------------------------------===//
static uint64_t NextTransactionSerial() {
	static std::atomic<uint64_t> next_serial {0};
	return ++next_serial;
}

PgTransaction::PgTransaction(PgDatabase &database, bool read_only)
    : database(database), read_only(read_only), serial(NextTransactionSerial()) {
}

void PgTransaction::SetColumnCheck(const std::string &sql, std::shared_ptr<PgColumnCheck> check) {
	std::lock_guard<std::mutex> guard(column_checks_lock);
	if (!check || check->Empty()) {
		column_checks.erase(sql);
		return;
	}
	column_checks[sql] = std::move(check);
}

std::shared_ptr<PgColumnCheck> PgTransaction::TakeColumnCheck(const std::string &sql) {
	std::lock_guard<std::mutex> guard(column_checks_lock);
	auto entry = column_checks.find(sql);
	if (entry == column_checks.end()) {
		return nullptr;
	}
	auto check = std::move(entry->second);
	column_checks.erase(entry);
	return check;
}

PgTransaction::~PgTransaction() {
}

void PgTransaction::Commit(Context &context) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		active_stream->Detach(&context);
		active_stream = nullptr;
	}
	if (!connection || !started) {
		return;
	}
	started = false;
	// the commit is not cancelled when the query is interrupted: its outcome would be unknown
	std::unique_ptr<PGResult> result;
	try {
		result = connection->QueryNoInterrupt(&context, "COMMIT");
	} catch (...) {
		// as the original: the connection goes back to the pool, whose reset reconnects it
		connection = PgPooledConnection();
		// the outcome is not known
		InvalidateModifiedEntries();
		throw;
	}
	// Postgres ends a failed transaction with a rollback and reports that in the command tag only
	bool stream_cancelled = connection->ResetStreamCancelled();
	bool rolled_back = pgutil::CIEquals(PQcmdStatus(result->res), "ROLLBACK");
	if (rolled_back) {
		InvalidateModifiedEntries();
	}
	if (stream_cancelled && rolled_back) {
		ThrowError(ErrorCode::TRANSACTION, "the transaction was rolled back by the Postgres server: one of its "
		                                   "queries was cancelled when the query was interrupted");
	}
	connection = PgPooledConnection();
}

void PgTransaction::Rollback(Context &context) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	active_stream = nullptr;
	InvalidateModifiedEntries();
	if (!connection) {
		return;
	}
	// nothing that still runs on the connection is needed, do not wait for it to complete
	connection->CancelActiveCommand();
	connection->ResetStreamCancelled();
	if (started) {
		started = false;
		if (connection->IsOpen()) {
			try {
				connection->QueryNoInterrupt(&context, "ROLLBACK");
			} catch (...) {
				// the connection goes back to the pool, whose reset reconnects it; the error is reported, as the
				// original does
				connection = PgPooledConnection();
				throw;
			}
		}
	}
	connection = PgPooledConnection();
}

void PgTransaction::BeginStream(Context *context, PgResultStream &stream, const std::string &query) {
	PGConnection *con;
	auto guard = LockConnection(context, con);
	stream.BeginLocked(context, query);
	active_stream = &stream;
}

std::unique_lock<std::recursive_mutex> PgTransaction::LockConnection(Context *context, PGConnection *&result) {
	std::unique_lock<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		active_stream->Detach(context);
		active_stream = nullptr;
	}
	if (!connection) {
		connection = database.GetPool().Acquire();
	}
	if (!started) {
		SetStarted(context);
		connection->Execute(context, database.BeginTransactionQuery());
	}
	result = &connection.GetConnection();
	return guard;
}

void PgTransaction::ReleaseStream(PgResultStream &stream) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream == &stream) {
		active_stream = nullptr;
	}
}

PGConnection &PgTransaction::GetConnection(Context *context) {
	PGConnection *result;
	auto guard = LockConnection(context, result);
	return *result;
}

std::unique_ptr<PGResult> PgTransaction::Query(Context *context, const std::string &query) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		active_stream->Detach(context);
		active_stream = nullptr;
	}
	if (!connection) {
		connection = database.GetPool().Acquire();
	}
	if (!started) {
		// the transaction begins with the first query, in the same round trip
		SetStarted(context);
		return connection->Query(context, database.BeginTransactionQuery() + ";\n" + query);
	}
	return connection->Query(context, query);
}

std::vector<std::unique_ptr<PGResult>> PgTransaction::ExecuteQueries(Context *context, const std::string &queries) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		active_stream->Detach(context);
		active_stream = nullptr;
	}
	if (!connection) {
		connection = database.GetPool().Acquire();
	}
	if (!started) {
		SetStarted(context);
		return connection->ExecuteQueries(context, database.BeginTransactionQuery() + ";\n" + queries);
	}
	return connection->ExecuteQueries(context, queries);
}

VirtualCatalogEntry &PgTransaction::Keep(std::unique_ptr<VirtualCatalogEntry> entry) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	owned_entries.push_back(std::move(entry));
	return *owned_entries.back();
}

PgCatalogItem &PgTransaction::ReferenceEntry(const std::shared_ptr<PgCatalogItem> &entry) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	referenced_entries.emplace(entry.get(), entry);
	return *entry;
}

void PgTransaction::ClearIndexCache() {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	indexes.clear();
	index_entries.clear();
}

void PgTransaction::SetStarted(Context *context) {
	started = true;
	started_query = context ? database.ActiveQuery(*context) : 0;
}

bool PgTransaction::SeesCurrentCatalog(Context &context) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (!started) {
		// the first query takes the snapshot
		return true;
	}
	if (database.GetIsolationLevel() == PgIsolationLevel::READ_COMMITTED) {
		// every query has its own snapshot
		return true;
	}
	// the snapshot was taken by the active statement
	return started_query == database.ActiveQuery(context);
}

bool PgTransaction::HasWritten(Context &context) {
	if (has_written) {
		return true;
	}
	if (read_only) {
		return false;
	}
	// a transaction gets its id when it writes something for the first time (also to the catalog)
	auto &version = database.GetVersion();
	if (version.type_v != PostgresInstanceType::POSTGRES && version.type_v != PostgresInstanceType::AURORA) {
		return true;
	}
	std::string query;
	if (version.AtLeast(13)) {
		query = "SELECT pg_current_xact_id_if_assigned() IS NOT NULL";
	} else if (version.AtLeast(10)) {
		query = "SELECT txid_current_if_assigned() IS NOT NULL";
	} else {
		return true;
	}
	auto result = Query(&context, query);
	has_written = result->GetBool(0, 0);
	return has_written;
}

std::vector<std::unique_ptr<PGResult>> PgTransaction::ExecuteCatalogQueries(Context &context,
                                                                            const std::string &queries) {
	if (SeesCurrentCatalog(context) || HasWritten(context)) {
		return ExecuteQueries(&context, queries);
	}
	auto pooled = database.GetPool().Acquire();
	return pooled->ExecuteQueries(&context, queries);
}

static constexpr idx_t OWN_CHANGE = std::numeric_limits<idx_t>::max();

void PgTransaction::SetReconciled(PgTableSet &set, const std::string &name, const std::string &signature,
                                  idx_t checked_at) {
	std::lock_guard<std::mutex> guard(staleness_lock);
	auto &entry = reconciled[std::make_pair(&set, name)];
	if (entry.checked_at == OWN_CHANGE) {
		return;
	}
	entry.signature = signature;
	entry.checked_at = checked_at;
}

bool PgTransaction::IsReconciled(PgTableSet &set, const std::string &name, const std::string &signature,
                                 idx_t checked_at) {
	std::lock_guard<std::mutex> guard(staleness_lock);
	auto entry = reconciled.find(std::make_pair(&set, name));
	if (entry == reconciled.end()) {
		return false;
	}
	if (entry->second.checked_at == OWN_CHANGE) {
		return true;
	}
	if (entry->second.signature != signature) {
		return false;
	}
	entry->second.checked_at = std::max(entry->second.checked_at, checked_at);
	return true;
}

idx_t PgTransaction::ReconciledAt(PgTableSet &set, const std::string &name) {
	std::lock_guard<std::mutex> guard(staleness_lock);
	auto entry = reconciled.find(std::make_pair(&set, name));
	return entry == reconciled.end() ? 0 : entry->second.checked_at;
}

void PgTransaction::AddModifiedEntry(const std::shared_ptr<PgTableSet> &set, const std::string &name) {
	std::lock_guard<std::mutex> guard(modified_lock);
	modified_entries.emplace_back(set, name);
}

void PgTransaction::InvalidateModifiedEntries() {
	std::vector<std::pair<std::weak_ptr<PgTableSet>, std::string>> modified;
	{
		std::lock_guard<std::mutex> guard(modified_lock);
		modified.swap(modified_entries);
	}
	for (auto &entry : modified) {
		auto set = entry.first.lock();
		if (set) {
			set->InvalidateEntry(entry.second);
		}
	}
}

void PgTransaction::SetOwnChange(PgTableSet &set, const std::string &name) {
	std::lock_guard<std::mutex> guard(staleness_lock);
	auto &entry = reconciled[std::make_pair(&set, name)];
	entry.signature.clear();
	entry.checked_at = OWN_CHANGE;
}

std::vector<std::string> PgTransaction::GetSchemaNames(Context &context) {
	return database.GetSchemaNames(context, *this);
}

PgSchema *PgTransaction::GetSchema(Context &context, const std::string &name) {
	return database.GetSchema(context, *this, name);
}

std::string PgTransaction::GetTemporarySchema(Context &context) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	if (!temporary_schema.empty()) {
		return temporary_schema;
	}
	const char *query = "SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()";
	auto result = Query(&context, query);
	if (result->Count() == 0) {
		// the temporary schema is created with the first temporary table
		Execute(&context, "CREATE TEMPORARY TABLE IF NOT EXISTS __internal_temporary_table(i INTEGER)");
		result = Query(&context, query);
		database.InvalidateSchemaNames();
	}
	if (result->Count() > 0) {
		temporary_schema = result->GetString(0, 0);
	}
	return temporary_schema;
}

//===--------------------------------------------------------------------===//
// The cache of the catalog
//===--------------------------------------------------------------------===//
idx_t PgDatabase::ActiveQuery(Context &context) {
	auto id = context.GetQueryId();
	if (!id) {
		// not in a query: as a query that starts now
		return NextCheckNumber();
	}
	auto query = *id;
	auto highest = highest_query.load();
	while (highest < query && !highest_query.compare_exchange_weak(highest, query)) {
	}
	return query;
}

idx_t PgDatabase::NextCheckNumber() const {
	// Conservative: the query numbers up to the highest one a lookup has seen were handed out before the check starts.
	// A statement that started earlier with a higher number is not covered by the check, and is checked again
	return highest_query.load() + 1;
}

void PgDatabase::SetStalenessSnapshot(idx_t checked_at, const std::string &snapshot) {
	std::lock_guard<std::mutex> guard(staleness_snapshot_lock);
	if (checked_at < staleness_snapshot_checked_at) {
		return;
	}
	staleness_snapshot = snapshot;
	staleness_snapshot_checked_at = checked_at;
}

bool PgDatabase::GetStalenessSnapshot(idx_t query_number, std::string &snapshot, idx_t &checked_at) {
	std::lock_guard<std::mutex> guard(staleness_snapshot_lock);
	if (staleness_snapshot.empty() || staleness_snapshot_checked_at <= query_number) {
		// not read yet, or read before the statement has started
		return false;
	}
	snapshot = staleness_snapshot;
	checked_at = staleness_snapshot_checked_at;
	return true;
}

std::vector<std::string> PgDatabase::GetSchemaNames(Context &context, PgTransaction &transaction) {
	std::lock_guard<std::mutex> guard(schema_lock);
	if (schemas_loaded) {
		return schema_names;
	}
	std::string query;
	if (BooleanSetting(context, "pg_use_information_schema_introspection", false)) {
		// as the original: information_schema.schemata without the system schemas
		query = "SELECT schema_name FROM information_schema.schemata WHERE schema_name NOT IN ('information_schema', "
		        "'pg_catalog', 'pg_toast')";
		if (!schema_filter.empty()) {
			query += " AND schema_name IN (" + pgutil::WriteLiteralsCommaSeparated(schema_filter) + ")";
		}
		query += " ORDER BY schema_name";
	} else {
		query = "SELECT nspname FROM pg_namespace";
		if (!schema_filter.empty()) {
			query += " WHERE nspname IN (" + pgutil::WriteLiteralsCommaSeparated(schema_filter) + ")";
		}
		query += " ORDER BY oid";
	}
	auto result = transaction.Query(&context, query);
	schema_names.clear();
	for (idx_t row = 0; row < result->Count(); row++) {
		schema_names.push_back(result->GetString(row, 0));
	}
	schemas_loaded = true;
	return schema_names;
}

PgSchema *PgDatabase::GetSchema(Context &context, PgTransaction &transaction, const std::string &name) {
	auto names = GetSchemaNames(context, transaction);
	std::string found;
	for (auto &schema_name : names) {
		if (schema_name == name) {
			found = schema_name;
			break;
		}
	}
	if (found.empty()) {
		for (auto &schema_name : names) {
			if (pgutil::CIEquals(schema_name, name)) {
				found = schema_name;
				break;
			}
		}
	}
	if (found.empty()) {
		return nullptr;
	}
	std::lock_guard<std::mutex> guard(schema_lock);
	auto &schema = schemas[found];
	if (!schema) {
		schema = std::make_unique<PgSchema>(*this, found);
	}
	return schema.get();
}

void PgDatabase::InvalidateSchemaNames() {
	std::lock_guard<std::mutex> guard(schema_lock);
	schemas_loaded = false;
}

bool PgDatabase::CheckColumnTypes(Context &context) const {
	if (version.type_v == PostgresInstanceType::UNKNOWN) {
		// other compatible databases can describe a column with another type than their catalog has
		return false;
	}
	if (BooleanSetting(context, "pg_use_information_schema_introspection", false)) {
		// the types are only known by their SQL names, without the modifiers
		return false;
	}
	return PgColumnCheck::IsEnabled(context);
}

void PgDatabase::ClearCache() {
	std::vector<std::shared_ptr<PgTableSet>> sets;
	{
		std::lock_guard<std::mutex> guard(schema_lock);
		schemas_loaded = false;
		for (auto &schema : schemas) {
			sets.push_back(schema.second->GetTables());
		}
	}
	for (auto &set : sets) {
		set->ClearEntries();
	}
	std::lock_guard<std::recursive_mutex> guard(type_lock);
	// the types of the entries that are still in use stay alive
	retired_types.push_back(std::move(custom_types));
	custom_types.clear();
	types_loaded = false;
}

void PgDatabase::ClearAllCaches() {
	std::lock_guard<std::mutex> guard(RegistryLock());
	for (auto database : Registry()) {
		database->ClearCache();
	}
}

namespace {

struct CompositeField {
	std::string name;
	PgTypeData type;
};

} // namespace

void PgDatabase::LoadTypes(Context &context, PgTransaction &transaction) {
	if (types_loaded) {
		return;
	}
	auto config = PgTypeConfig::FromContext(context);
	auto results = transaction.ExecuteQueries(&context, R"(
SELECT n.nspname, t.typname, e.enumlabel
FROM pg_enum e JOIN pg_type t ON e.enumtypid = t.oid JOIN pg_namespace n ON t.typnamespace = n.oid
ORDER BY n.oid, t.oid, e.enumsortorder;
SELECT n.nspname, t.typname, a.attname, at.typname, an.nspname, a.atttypmod, a.attndims
FROM pg_type t
JOIN pg_namespace n ON t.typnamespace = n.oid
JOIN pg_class c ON c.oid = t.typrelid
JOIN pg_attribute a ON a.attrelid = c.oid
JOIN pg_type at ON a.atttypid = at.oid
JOIN pg_namespace an ON at.typnamespace = an.oid
WHERE t.typtype = 'c' AND c.relkind IN ('c', 'r', 'v', 'm', 'f', 'p') AND a.attnum > 0 AND NOT a.attisdropped
ORDER BY n.oid, t.oid, a.attnum;
)");
	if (results.size() != 2) {
		ThrowError(ErrorCode::INTERNAL, "Postgres: expected two results for the queries that load the types");
	}
	types_loaded = true;
	auto &enums = *results[0];
	std::vector<std::string> values;
	for (idx_t row = 0; row < enums.Count(); row++) {
		values.push_back(enums.GetString(row, 2));
		bool last = row + 1 == enums.Count() || enums.GetString(row + 1, 0) != enums.GetString(row, 0) ||
		            enums.GetString(row + 1, 1) != enums.GetString(row, 1);
		if (last) {
			custom_types[{enums.GetString(row, 0), enums.GetString(row, 1)}] = PgType::Enum(std::move(values));
			values.clear();
		}
	}
	// composite types, whose fields can have custom types too
	std::map<std::pair<std::string, std::string>, std::vector<CompositeField>> composites;
	auto &fields = *results[1];
	for (idx_t row = 0; row < fields.Count(); row++) {
		CompositeField field;
		field.name = fields.GetString(row, 2);
		field.type.type_name = fields.GetString(row, 3);
		field.type.type_schema = fields.GetString(row, 4);
		field.type.type_modifier = fields.GetInt64(row, 5);
		field.type.array_dimensions = fields.GetInt64(row, 6);
		composites[{fields.GetString(row, 0), fields.GetString(row, 1)}].push_back(std::move(field));
	}
	std::map<std::pair<std::string, std::string>, bool> resolving;
	std::function<const PgType *(const std::string &, const std::string &)> lookup;
	lookup = [&](const std::string &schema, const std::string &name) -> const PgType * {
		auto key = std::make_pair(schema, name);
		auto existing = custom_types.find(key);
		if (existing != custom_types.end()) {
			return &existing->second;
		}
		auto composite = composites.find(key);
		if (composite == composites.end() || resolving[key]) {
			return nullptr;
		}
		resolving[key] = true;
		std::vector<std::string> names;
		std::vector<PgType> children;
		for (auto &field : composite->second) {
			names.push_back(field.name);
			children.push_back(PostgresTypeToDuckDB(config, field.type, lookup));
		}
		custom_types[key] = PgType::Struct(std::move(names), std::move(children));
		return &custom_types[key];
	};
	for (auto &composite : composites) {
		lookup(composite.first.first, composite.first.second);
	}
}

const PgType *PgDatabase::LookupType(Context &context, PgTransaction &transaction, const std::string &schema,
                                     const std::string &name) {
	std::lock_guard<std::recursive_mutex> guard(type_lock);
	LoadTypes(context, transaction);
	auto entry = custom_types.find({schema, name});
	return entry == custom_types.end() ? nullptr : &entry->second;
}

bool PgDatabase::FindType(Context &context, PgTransaction &transaction, const std::string &schema,
                          const std::string &name, std::string &pg_name, PgType &type) {
	std::lock_guard<std::recursive_mutex> guard(type_lock);
	LoadTypes(context, transaction);
	auto entry = custom_types.find({schema, name});
	if (entry == custom_types.end()) {
		for (entry = custom_types.begin(); entry != custom_types.end(); entry++) {
			if (entry->first.first == schema && pgutil::CIEquals(entry->first.second, name)) {
				break;
			}
		}
	}
	if (entry == custom_types.end()) {
		return false;
	}
	pg_name = entry->first.second;
	type = entry->second;
	return true;
}

std::vector<std::pair<std::string, PgType>> PgDatabase::ListTypes(Context &context, PgTransaction &transaction,
                                                                  const std::string &schema) {
	std::lock_guard<std::recursive_mutex> guard(type_lock);
	LoadTypes(context, transaction);
	std::vector<std::pair<std::string, PgType>> result;
	for (auto &entry : custom_types) {
		if (entry.first.first == schema) {
			result.emplace_back(entry.first.second, entry.second);
		}
	}
	return result;
}

void PgDatabase::InvalidateTypes() {
	std::lock_guard<std::recursive_mutex> guard(type_lock);
	retired_types.push_back(std::move(custom_types));
	custom_types.clear();
	types_loaded = false;
}

namespace {

//! The tables that the statement running on a connection has looked up: they are removed from the cache when the
//! statement fails because a table or a column does not exist in Postgres
struct PgLookupState final : public ContextState {
	struct Lookup {
		std::weak_ptr<PgTableSet> set;
		std::string name;
		std::shared_ptr<std::atomic<uint64_t>> errors;
		//! The value of errors at the lookup
		uint64_t errors_at = 0;
		//! The entry is removed whenever the query fails: the type of one of its columns was changed
		bool forced = false;
	};

	std::mutex lock;
	std::vector<Lookup> lookups;

	void Add(const std::shared_ptr<PgTableSet> &set, const std::string &name,
	         const std::shared_ptr<std::atomic<uint64_t>> &errors) {
		std::lock_guard<std::mutex> guard(lock);
		for (auto &lookup : lookups) {
			if (lookup.name == name && lookup.set.lock() == set) {
				return;
			}
		}
		lookups.push_back(Lookup {set, name, errors, errors->load()});
	}

	void AddForced(const std::shared_ptr<PgTableSet> &set, const std::string &name,
	               const std::shared_ptr<std::atomic<uint64_t>> &errors) {
		std::lock_guard<std::mutex> guard(lock);
		for (auto &lookup : lookups) {
			if (lookup.name == name && lookup.set.lock() == set) {
				lookup.forced = true;
				return;
			}
		}
		lookups.push_back(Lookup {set, name, errors, errors->load(), true});
	}

	void OnQueryEnd(Context &, std::optional<std::string_view> error) override {
		std::vector<Lookup> ended;
		{
			std::lock_guard<std::mutex> guard(lock);
			ended.swap(lookups);
		}
		if (!error) {
			return;
		}
		// this must not fail: the statement reports its own error
		try {
			for (auto &lookup : ended) {
				auto set = lookup.set.lock();
				// the count is the one of the pool: an error of another connection also removes the entry, which is
				// loaded again once more than needed
				if (set && (lookup.forced || lookup.errors->load() != lookup.errors_at)) {
					set->InvalidateEntry(lookup.name);
				}
			}
		} catch (...) {
		}
	}
};

constexpr const char *LOOKUP_STATE_KEY = "postgres_catalog_lookups";

std::string TerminateQuery(std::string query) {
	while (!query.empty() && (std::isspace(static_cast<unsigned char>(query.back())) || query.back() == ';')) {
		query.pop_back();
	}
	return query + ";\n";
}

} // namespace

void PgDatabase::MarkTableChanged(Context &context, const std::string &schema, const std::string &table) {
	auto &errors = pool->GetStaleCatalogErrors();
	// the other tables the query has looked up are removed too, as for a table that Postgres does not know
	++*errors;
	std::shared_ptr<PgTableSet> set;
	{
		std::lock_guard<std::mutex> guard(schema_lock);
		auto entry = schemas.find(schema);
		if (entry == schemas.end() || !entry->second) {
			return;
		}
		set = entry->second->GetTables();
	}
	auto &state = context.GetOrCreateState<PgLookupState>(
	    LOOKUP_STATE_KEY, [](Context &) { return std::unique_ptr<PgLookupState>(new PgLookupState()); });
	state.AddForced(set, table, errors);
}

bool PgCaseInsensitiveLess::operator()(const std::string &a, const std::string &b) const {
	return pgutil::Lower(a) < pgutil::Lower(b);
}

//! When more entries than this have changed in Postgres, all the entries of the set are loaded again with one query
//! instead of one query per entry
static constexpr idx_t MAX_ENTRY_RELOADS = 8;

PgTableSet::PgTableSet(PgSchema &schema, PgDatabase &database) : schema(schema), database(database) {
}

PgStalenessMode PgTableSet::StalenessMode(Context &context) const {
	if (!BooleanSetting(context, "pg_staleness_query_enabled", false)) {
		return PgStalenessMode::NONE;
	}
	// the rows of a custom query do not have to be tables
	auto custom_query = StringSetting(context, "pg_staleness_query");
	return custom_query && !custom_query->empty() ? PgStalenessMode::WHOLE_SET : PgStalenessMode::PER_ENTRY;
}

std::string PgTableSet::GetStalenessQuery(Context &context, const std::string &entry_name) const {
	auto custom_query = StringSetting(context, "pg_staleness_query");
	if (custom_query && !custom_query->empty()) {
		if (custom_query->find("${SCHEMA}") == std::string::npos) {
			ThrowError(ErrorCode::INVALID_INPUT, "pg_staleness_query must contain a ${SCHEMA} placeholder");
		}
		return pgutil::Replace(*custom_query, "${SCHEMA}", pgutil::WriteLiteral(schema.GetPgName()));
	}
	// The revision marker of a table is made of the xmin of the catalog rows that the table entry is loaded from.
	// pg_class alone is not enough: e.g. DROP COLUMN and RENAME COLUMN only update pg_attribute
	std::string query = R"(
SELECT pg_class.oid, relname, pg_class.xmin::text
    || ':' || COALESCE((SELECT string_agg(attnum::text || '.' || pg_attribute.xmin::text, ',' ORDER BY attnum)
        FROM pg_attribute WHERE attrelid = pg_class.oid AND attnum > 0), '')
    || ':' || COALESCE((SELECT string_agg(pg_constraint.oid::text || '.' || pg_constraint.xmin::text, ','
        ORDER BY pg_constraint.oid) FROM pg_constraint WHERE conrelid = pg_class.oid AND contype IN ('p', 'u')), '')
    || ':' || COALESCE((SELECT string_agg(objsubid::text || '.' || pg_description.xmin::text, ',' ORDER BY objsubid)
        FROM pg_description WHERE objoid = pg_class.oid AND classoid = 'pg_class'::regclass), '')
FROM pg_class
JOIN pg_namespace ON relnamespace = pg_namespace.oid
WHERE relkind IN ('r', 'v', 'm', 'f', 'p') AND pg_namespace.nspname = ${SCHEMA}${CONDITION}
ORDER BY pg_class.oid;
)";
	query = pgutil::Replace(query, "${CONDITION}",
	                        entry_name.empty() ? std::string() : " AND relname = " + pgutil::WriteLiteral(entry_name));
	return pgutil::Replace(query, "${SCHEMA}", pgutil::WriteLiteral(schema.GetPgName()));
}

std::string PgTableSet::GetSnapshotQuery(Context &context) const {
	if (StalenessMode(context) != PgStalenessMode::PER_ENTRY) {
		// a custom query can return something that changes without a transaction
		return std::string();
	}
	auto &version = database.GetVersion();
	if (version.type_v != PostgresInstanceType::POSTGRES && version.type_v != PostgresInstanceType::AURORA) {
		return std::string();
	}
	return version.AtLeast(13) ? "SELECT pg_current_snapshot();\n" : "SELECT txid_current_snapshot();\n";
}

PgStalenessCheck PgTableSet::RunStalenessCheck(Context &context, PgTransaction &transaction,
                                               const std::string &entry_name, bool use_transaction_connection,
                                               const std::string &extra_query,
                                               std::unique_ptr<PGResult> *extra_result) {
	auto mode = StalenessMode(context);
	PgStalenessCheck check;
	// read before the queries are sent: the check does not cover a statement that starts while it runs
	check.checked_at = database.NextCheckNumber();
	// the snapshot is read first: when it is the same in a later check, nothing has changed since this one
	auto snapshot_query = GetSnapshotQuery(context);
	auto query = snapshot_query + TerminateQuery(GetStalenessQuery(context, entry_name)) + extra_query;
	std::vector<std::unique_ptr<PGResult>> results;
	if (use_transaction_connection) {
		// what the transaction sees, including its own changes - or the catalog as it is now, when the transaction
		// has an older snapshot
		results = transaction.ExecuteCatalogQueries(context, query);
	} else {
		// a short-lived pooled connection: it sees what a statement that starts now sees, and the transaction is not
		// started for the check
		auto pooled = database.GetPool().Acquire();
		results = pooled->ExecuteQueries(&context, query);
	}
	idx_t result_idx = 0;
	idx_t expected_results = (snapshot_query.empty() ? 0 : 1) + 1 + (extra_query.empty() ? 0 : 1);
	if (results.size() != expected_results) {
		ThrowError(ErrorCode::INVALID_INPUT, "pg_staleness_query must be a single query that returns rows");
	}
	if (!snapshot_query.empty()) {
		auto &snapshot_result = *results[result_idx++];
		if (snapshot_result.Count() != 1 || snapshot_result.ColumnCount() != 1) {
			ThrowError(ErrorCode::INTERNAL, "Failed to read the snapshot of the Postgres server");
		}
		check.snapshot = snapshot_result.GetString(0, 0);
	}
	auto &result = *results[result_idx++];
	if (result.ColumnCount() < 3) {
		ThrowError(ErrorCode::INVALID_INPUT,
		           "pg_staleness_query must return at least 3 columns (identity, name, revision marker), got " +
		               std::to_string(result.ColumnCount()));
	}
	// never empty, an empty signature is one that is not known
	check.set_signature = "\x02";
	for (idx_t row = 0; row < result.Count(); row++) {
		auto value = [&](idx_t column) {
			return result.IsNull(row, column) ? std::string() : result.GetString(row, column);
		};
		if (mode == PgStalenessMode::PER_ENTRY) {
			std::string signature = value(0);
			signature += '\0';
			signature += value(2);
			check.signatures[value(1)] = std::move(signature);
			continue;
		}
		check.set_signature += value(0);
		check.set_signature += '\0';
		check.set_signature += value(1);
		check.set_signature += '\0';
		check.set_signature += value(2);
		check.set_signature += '\x01';
	}
	if (extra_result) {
		*extra_result = std::move(results[result_idx]);
	}
	if (!use_transaction_connection && !check.snapshot.empty()) {
		// the snapshot of a transaction can be older than the statements that run in it
		database.SetStalenessSnapshot(check.checked_at, check.snapshot);
	}
	return check;
}

static std::string ColumnDefaultExpression(const PostgresVersion &version) {
	std::string result = "CASE";
	if (version.AtLeast(12)) {
		result += " WHEN pg_attribute.attgenerated <> '' THEN 'g'";
	}
	if (version.AtLeast(10)) {
		result += " WHEN pg_attribute.attidentity <> '' THEN 'd'";
	}
	result += " WHEN pg_attribute.atthasdef THEN 'd' END";
	return result;
}

std::string PgTableSet::TableInfoQuery(Context &context, const std::string &table) const {
	bool information_schema = BooleanSetting(context, "pg_use_information_schema_introspection", false);
	std::string query;
	if (information_schema) {
		query = R"(
SELECT c.table_name, CASE WHEN t.table_type = 'VIEW' THEN 'v' ELSE 'r' END, 0, column_name, data_type, data_type,
    -1, 0, ordinal_position, is_nullable = 'NO', c.table_schema, NULL, NULL,
    CASE WHEN column_default IS NOT NULL THEN 'd' END, NULL, NULL, NULL, NULL, NULL
FROM information_schema.columns c
JOIN information_schema.tables t ON t.table_schema = c.table_schema AND t.table_name = c.table_name
WHERE c.table_schema = ${SCHEMA}${CONDITION}
ORDER BY c.table_name, ordinal_position;
)";
		query = pgutil::Replace(query, "${CONDITION}",
		                        table.empty() ? std::string() : " AND c.table_name = " + pgutil::WriteLiteral(table));
	} else {
		query = R"(
SELECT relname, relkind, relpages, attname, format_type(atttypid, atttypmod), pg_type.typname, atttypmod,
    pg_attribute.attndims, attnum, attnotnull, type_ns.nspname, col_desc.description, tbl_desc.description,
    ${COLUMN_DEFAULT}, (relkind = 'p' OR relhassubclass), NULL::oid, NULL::text, NULL::text, atttypid
FROM pg_class
JOIN pg_namespace ON relnamespace = pg_namespace.oid
JOIN pg_attribute ON pg_class.oid = pg_attribute.attrelid
JOIN pg_type ON atttypid = pg_type.oid
JOIN pg_namespace type_ns ON pg_type.typnamespace = type_ns.oid
LEFT JOIN pg_description col_desc ON col_desc.objoid = pg_class.oid AND col_desc.objsubid = pg_attribute.attnum
    AND col_desc.classoid = 'pg_class'::regclass
LEFT JOIN pg_description tbl_desc ON tbl_desc.objoid = pg_class.oid AND tbl_desc.objsubid = 0
    AND tbl_desc.classoid = 'pg_class'::regclass
WHERE attnum > 0 AND NOT attisdropped AND relkind IN ('r', 'v', 'm', 'f', 'p')
    AND pg_namespace.nspname IN (${SCHEMA})${CONDITION}
UNION ALL
SELECT relname, relkind, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    pg_constraint.oid, contype::text, conkey::text, NULL::oid
FROM pg_class
JOIN pg_namespace ON relnamespace = pg_namespace.oid
JOIN pg_constraint ON pg_class.oid = pg_constraint.conrelid
WHERE relkind IN ('r', 'v', 'm', 'f', 'p') AND contype IN ('p', 'u')
    AND pg_namespace.nspname IN (${SCHEMA})${CONDITION}
ORDER BY 1, 9, 16;
)";
		query = pgutil::Replace(query, "${COLUMN_DEFAULT}", ColumnDefaultExpression(database.GetVersion()));
		query = pgutil::Replace(query, "${CONDITION}",
		                        table.empty() ? std::string() : " AND relname=" + pgutil::WriteLiteral(table));
	}
	return pgutil::Replace(query, "${SCHEMA}", pgutil::WriteLiteral(schema.GetPgName()));
}

std::unique_ptr<PGResult> PgTableSet::RunLoadQuery(Context &context, PgTransaction &transaction,
                                                   const std::string &query) {
	if (StalenessMode(context) == PgStalenessMode::NONE) {
		return transaction.Query(&context, query);
	}
	// on the connection that reads the markers of the tables
	auto results = transaction.ExecuteCatalogQueries(context, query);
	if (results.size() != 1) {
		ThrowError(ErrorCode::INTERNAL, "Postgres: expected one result for the query that loads tables");
	}
	return std::move(results[0]);
}

std::vector<PgTableInfo> PgTableSet::ParseTables(Context &context, PgTransaction &transaction, PGResult &result) {
	bool information_schema = BooleanSetting(context, "pg_use_information_schema_introspection", false);
	auto config = PgTypeConfig::FromContext(context);
	PgCustomTypeLookup lookup = [&](const std::string &type_schema, const std::string &type_name) {
		return database.LookupType(context, transaction, type_schema, type_name);
	};
	std::vector<PgTableInfo> tables;
	std::map<int64_t, idx_t> attnum_to_column;
	for (idx_t row = 0; row < result.Count(); row++) {
		auto table_name = result.GetString(row, 0);
		if (tables.empty() || tables.back().name != table_name) {
			PgTableInfo info;
			info.schema = schema.GetPgName();
			info.name = table_name;
			info.is_view = result.GetString(row, 1) == "v";
			info.pages = result.IsNull(row, 2) ? 0 : result.GetInt64(row, 2);
			info.has_children = result.IsNull(row, 14) ? information_schema : result.GetBool(row, 14);
			if (!result.IsNull(row, 12)) {
				info.comment = result.GetString(row, 12);
			}
			tables.push_back(std::move(info));
			attnum_to_column.clear();
		}
		auto &info = tables.back();
		if (result.IsNull(row, 3)) {
			// a constraint
			auto contype = result.GetString(row, 16);
			auto conkey = result.GetString(row, 17);
			if (conkey.size() < 2 || conkey.front() != '{' || conkey.back() != '}') {
				continue;
			}
			std::string columns;
			bool valid = true;
			for (auto &key : pgutil::Split(conkey.substr(1, conkey.size() - 2), ',')) {
				auto column = attnum_to_column.find(std::stoll(key));
				if (column == attnum_to_column.end()) {
					valid = false;
					break;
				}
				columns += (columns.empty() ? "" : ", ") + RenderQuotedIdentifier(info.columns[column->second].name);
			}
			if (valid) {
				info.constraints.push_back((contype == "p" ? "PRIMARY KEY (" : "UNIQUE (") + columns + ")");
				std::vector<std::string> key_columns;
				for (auto &key : pgutil::Split(conkey.substr(1, conkey.size() - 2), ',')) {
					key_columns.push_back(info.columns[attnum_to_column[std::stoll(key)]].name);
				}
				if (contype == "p") {
					info.primary_key = key_columns;
				}
				info.unique_keys.push_back(std::move(key_columns));
			}
			continue;
		}
		PgColumnInfo column;
		column.pg_name = result.GetString(row, 3);
		column.pg_type_sql = result.GetString(row, 4);
		PgTypeData type_data;
		type_data.type_name =
		    information_schema ? DataTypeToTypeName(result.GetString(row, 5)) : result.GetString(row, 5);
		type_data.type_modifier = result.GetInt64(row, 6);
		type_data.array_dimensions = result.GetInt64(row, 7);
		if (!result.IsNull(row, 10)) {
			type_data.type_schema = result.GetString(row, 10);
		}
		if (!information_schema && type_data.array_dimensions == 0 && !type_data.type_schema.empty() &&
		    !result.IsNull(row, 5) && result.GetString(row, 5).rfind('_', 0) != 0) {
			column.pg_type_name =
			    pgutil::WriteIdentifier(type_data.type_schema) + "." + pgutil::WriteIdentifier(type_data.type_name);
		}
		type_data.redshift = database.GetVersion().type_v == PostgresInstanceType::REDSHIFT;
		column.type = PostgresTypeToDuckDB(config, type_data, lookup);
		if (result.ColumnCount() > 18 && !result.IsNull(row, 18)) {
			column.pg_column_type.oid = static_cast<uint32_t>(result.GetInt64(row, 18));
		}
		column.pg_column_type.type_modifier = type_data.type_modifier;
		column.not_null = result.GetBool(row, 9);
		if (!result.IsNull(row, 11)) {
			column.comment = result.GetString(row, 11);
		}
		if (!result.IsNull(row, 13)) {
			column.default_kind = result.GetString(row, 13) == "g" ? 'g' : 'd';
		}
		// DuckDB matches column names case-insensitively
		column.name = column.pg_name;
		for (idx_t suffix = 1;; suffix++) {
			bool duplicate = false;
			for (auto &existing : info.columns) {
				if (pgutil::CIEquals(existing.name, column.name)) {
					duplicate = true;
					break;
				}
			}
			if (!duplicate) {
				break;
			}
			column.name = column.pg_name + "_" + std::to_string(suffix);
		}
		attnum_to_column[result.GetInt64(row, 8)] = info.columns.size();
		info.columns.push_back(std::move(column));
	}
	return tables;
}

static std::string QuotedDuckName(const std::string &catalog, const std::string &schema, const std::string &name) {
	return RenderQuotedIdentifier(catalog) + "." + RenderQuotedIdentifier(schema) + "." + RenderQuotedIdentifier(name);
}

//! The type of a column, or the aliased DuckDB type a table created in this database gave it when it has the same
//! representation, e.g. JSON for a Postgres json column
static LogicalType CreatedColumnType(Factory &factory, const PgColumnInfo &column) {
	auto type = column.type.ToLogicalType(factory);
	if (column.create_type_sql.empty()) {
		return type;
	}
	try {
		auto created = factory.ParseType(column.create_type_sql);
		if (created != type && created.GetTypeId() == type.GetTypeId() && column.type.children.empty() &&
		    column.type.enum_values.empty() && column.type.id != LogicalTypeId::DECIMAL) {
			return created;
		}
	} catch (std::exception &) {
		// e.g. the extension defining the alias is not loaded any more
	}
	return type;
}

std::shared_ptr<VirtualCatalogEntry> PgTableSet::BuildEntry(Context &context, const PgTableInfo &table_info,
                                                            bool as_view_table) {
	auto &factory = context.GetFactory();
	if (table_info.is_view && !as_view_table) {
		VirtualViewInfo info(table_info.name, "SELECT * FROM " + QuotedDuckName(database.GetName(), schema.GetPgName(),
		                                                                        ViewTableName(table_info.name)));
		for (auto &column : table_info.columns) {
			info.AddColumnAlias(column.name);
			if (!column.comment.empty()) {
				info.SetColumnComment(column.name, column.comment);
			}
		}
		if (!table_info.comment.empty()) {
			info.SetComment(table_info.comment);
		}
		return std::make_shared<VirtualViewEntry>(schema, info);
	}
	VirtualTableInfo info(as_view_table ? ViewTableName(table_info.name) : table_info.name);
	for (idx_t i = 0; i < table_info.columns.size(); i++) {
		auto &column = table_info.columns[i];
		info.AddColumn(column.name, CreatedColumnType(factory, column));
		if (column.not_null) {
			info.SetColumnNotNull(i);
		}
		if (!column.create_default.empty()) {
			info.SetColumnDefault(i, column.create_default);
			info.SetColumnValue(i, VirtualTableInfo::ColumnValue::REMOTE_DEFAULT);
		}
		if (!column.comment.empty()) {
			info.SetColumnComment(i, column.comment);
		}
	}
	if (!as_view_table) {
		for (auto &constraint : table_info.constraints) {
			info.AddConstraint(constraint);
		}
		if (!table_info.comment.empty()) {
			info.SetComment(table_info.comment);
		}
		info.SetRowId();
		bool table_oid = table_info.has_children && database.GetVersion().type_v != PostgresInstanceType::REDSHIFT;
		if (table_oid) {
			auto tableoid = info.AddVirtualColumn("tableoid", factory.ParseType("BIGINT"));
			info.SetRowIdentity({VirtualTableInfo::ROW_ID_COLUMN, tableoid});
		}
	}
	info.SetScanFunction(database.GetScanFunction());
	return std::make_shared<PgTable>(schema, info, table_info);
}

std::shared_ptr<PgCatalogItem> PgTableSet::BuildItem(Context &context, const PgTableInfo &info) {
	auto item = std::make_shared<PgCatalogItem>();
	item->entry = BuildEntry(context, info, false);
	if (info.is_view) {
		item->view_table = BuildEntry(context, info, true);
	}
	return item;
}

std::shared_ptr<PgCatalogItem> *PgTableSet::FindEntryLocked(const std::string &name, std::string &entry_name) {
	entry_name = name;
	auto entry = entries.find(name);
	if (entry != entries.end()) {
		return &entry->second;
	}
	auto name_entry = entry_map.find(name);
	if (name_entry == entry_map.end()) {
		return nullptr;
	}
	entry_name = name_entry->second;
	entry = entries.find(entry_name);
	if (entry == entries.end()) {
		return nullptr;
	}
	return &entry->second;
}

void PgTableSet::AddEntryLocked(const std::string &name, std::shared_ptr<PgCatalogItem> item) {
	entry_map[name] = name;
	entries[name] = std::move(item);
}

void PgTableSet::RecordLookup(Context &context, const std::string &name) {
	auto &state = context.GetOrCreateState<PgLookupState>(
	    LOOKUP_STATE_KEY, [](Context &) { return std::unique_ptr<PgLookupState>(new PgLookupState()); });
	state.Add(schema.GetTables(), name, database.GetPool().GetStaleCatalogErrors());
}

PgCatalogItem *PgTableSet::GetEntry(Context &context, PgTransaction &transaction, const std::string &name) {
	// remove the entry from the cache if it was changed in Postgres
	VerifyEntry(context, transaction, name);
	std::string entry_name;
	{
		auto guard = LoadEntriesForRead(context, transaction);
		auto entry = FindEntryLocked(name, entry_name);
		if (entry) {
			auto &result = transaction.ReferenceEntry(*entry);
			RecordLookup(context, entry_name);
			return &result;
		}
	}
	{
		std::lock_guard<std::mutex> guard(load_lock);
		// try loading the entry again - maybe there has been a change remotely
		auto entry = ReloadEntry(context, transaction, entry_name);
		{
			std::lock_guard<std::mutex> entry_guard(entry_lock);
			invalidated_entries.erase(entry_name);
		}
		if (entry) {
			RecordLookup(context, entry_name);
			return entry;
		}
	}
	if (StalenessMode(context) != PgStalenessMode::PER_ENTRY) {
		return nullptr;
	}
	// Postgres does not have an entry with this name. An entry that was created there since the entries were loaded
	// can have a name that only differs in case: load the new entries, they are compared case insensitively
	VerifyEntries(context, transaction);
	ReloadInvalidatedEntries(context, transaction);
	auto guard = LoadEntriesForRead(context, transaction);
	auto entry = FindEntryLocked(name, entry_name);
	if (!entry) {
		return nullptr;
	}
	auto &result = transaction.ReferenceEntry(*entry);
	RecordLookup(context, entry_name);
	return &result;
}

void PgTableSet::Scan(Context &context, PgTransaction &transaction,
                      const std::function<void(PgCatalogItem &)> &callback) {
	// remove the entries that were changed in Postgres from the cache, and load them again
	VerifyEntries(context, transaction);
	ReloadInvalidatedEntries(context, transaction);
	std::vector<std::shared_ptr<PgCatalogItem>> items;
	{
		auto guard = LoadEntriesForRead(context, transaction);
		for (auto &entry : entries) {
			items.push_back(entry.second);
		}
	}
	for (auto &item : items) {
		callback(transaction.ReferenceEntry(item));
	}
}

void PgTableSet::LoadEntriesLocked(Context &context, PgTransaction &transaction) {
	loading_thread = std::this_thread::get_id();
	try {
		auto mode = StalenessMode(context);
		PgStalenessCheck check;
		if (mode != PgStalenessMode::NONE) {
			// the markers are read before the entries and on the same connection: a change that is made in between
			// is found by the next check (the marker is then older than the entry, never the other way around)
			check = RunStalenessCheck(context, transaction, std::string(), /*use_transaction_connection=*/true);
		}
		auto result = RunLoadQuery(context, transaction, TableInfoQuery(context, std::string()));
		auto infos = ParseTables(context, transaction, *result);
		std::vector<std::shared_ptr<PgCatalogItem>> items;
		for (auto &info : infos) {
			items.push_back(BuildItem(context, info));
		}
		std::lock_guard<std::mutex> guard(entry_lock);
		for (idx_t i = 0; i < infos.size(); i++) {
			AddEntryLocked(infos[i].name, std::move(items[i]));
		}
		if (mode != PgStalenessMode::NONE) {
			entry_staleness.clear();
			for (auto &signature : check.signatures) {
				auto &staleness = entry_staleness[signature.first];
				staleness.signature = signature.second;
				staleness.snapshot = check.snapshot;
				staleness.checked_at = check.checked_at;
			}
			set_signature = mode == PgStalenessMode::WHOLE_SET ? check.set_signature : std::string();
			set_snapshot = check.snapshot;
			set_checked_at = check.checked_at;
		}
	} catch (...) {
		loading_thread = std::thread::id();
		throw;
	}
	is_loaded = true;
	loading_thread = std::thread::id();
}

std::unique_lock<std::mutex> PgTableSet::LoadEntriesForRead(Context &context, PgTransaction &transaction) {
	while (true) {
		TryLoadEntries(context, transaction);
		std::unique_lock<std::mutex> guard(entry_lock);
		// the loading thread may read partially loaded entries
		if (is_loaded || loading_thread.load() == std::this_thread::get_id()) {
			return guard;
		}
	}
}

void PgTableSet::TryLoadEntries(Context &context, PgTransaction &transaction) {
	if (is_loaded) {
		return;
	}
	std::lock_guard<std::mutex> guard(load_lock);
	if (is_loaded) {
		// loaded by another thread while this one was waiting for the lock
		return;
	}
	LoadEntriesLocked(context, transaction);
}

bool PgTableSet::SnapshotUnchanged(Context &context, idx_t query_number) {
	std::string snapshot;
	idx_t checked_at;
	if (!database.GetStalenessSnapshot(query_number, snapshot, checked_at)) {
		// no check has read the snapshot since the statement has started
		auto snapshot_query = GetSnapshotQuery(context);
		if (snapshot_query.empty()) {
			return false;
		}
		{
			std::lock_guard<std::mutex> guard(entry_lock);
			if (set_snapshot.empty()) {
				return false;
			}
		}
		checked_at = database.NextCheckNumber();
		auto pooled = database.GetPool().Acquire();
		auto result = pooled->Query(&context, snapshot_query);
		if (result->Count() != 1 || result->ColumnCount() != 1) {
			ThrowError(ErrorCode::INTERNAL, "Failed to read the snapshot of the Postgres server");
		}
		snapshot = result->GetString(0, 0);
		database.SetStalenessSnapshot(checked_at, snapshot);
	}
	std::lock_guard<std::mutex> guard(entry_lock);
	if (!is_loaded || set_snapshot != snapshot) {
		return false;
	}
	// no transaction that has written something has completed since the last check of the set
	set_checked_at = std::max(set_checked_at, checked_at);
	return true;
}

void PgTableSet::VerifyEntry(Context &context, PgTransaction &transaction, const std::string &name) {
	auto mode = StalenessMode(context);
	if (mode == PgStalenessMode::NONE) {
		return;
	}
	if (mode == PgStalenessMode::WHOLE_SET) {
		VerifyEntries(context, transaction);
		return;
	}
	// the entry is checked once per statement: a check that has started after the statement covers everything that
	// was committed before the statement
	idx_t query_number = database.ActiveQuery(context);
	std::string entry_name;
	std::string entry_snapshot;
	{
		auto guard = LoadEntriesForRead(context, transaction);
		if (set_checked_at > query_number) {
			return;
		}
		if (!FindEntryLocked(name, entry_name)) {
			// not cached: the entry is looked up in Postgres
			return;
		}
		auto staleness = entry_staleness.find(entry_name);
		if (staleness != entry_staleness.end()) {
			if (staleness->second.checked_at > query_number) {
				return;
			}
			entry_snapshot = staleness->second.snapshot;
		}
	}
	if (transaction.ReconciledAt(*this, entry_name) > query_number) {
		return;
	}
	std::string snapshot;
	idx_t snapshot_checked_at;
	if (!entry_snapshot.empty() && database.GetStalenessSnapshot(query_number, snapshot, snapshot_checked_at) &&
	    snapshot == entry_snapshot) {
		// another check of this statement has read the snapshot of the server, and it is the one of the last check
		// of this entry: no transaction that has written something has completed in between
		std::lock_guard<std::mutex> guard(entry_lock);
		auto staleness = entry_staleness.find(entry_name);
		if (staleness != entry_staleness.end() && staleness->second.snapshot == snapshot) {
			staleness->second.checked_at = std::max(staleness->second.checked_at, snapshot_checked_at);
			return;
		}
	}
	auto check = RunStalenessCheck(context, transaction, entry_name, /*use_transaction_connection=*/false);

	std::lock_guard<std::mutex> guard(entry_lock);
	if (!is_loaded) {
		return;
	}
	auto staleness = entry_staleness.find(entry_name);
	if (staleness != entry_staleness.end() && staleness->second.checked_at >= check.checked_at) {
		// checked (or loaded again) in the meantime
		return;
	}
	auto current = check.signatures.find(entry_name);
	std::string current_signature = current == check.signatures.end() ? std::string() : current->second;
	if (staleness != entry_staleness.end() && !current_signature.empty() &&
	    staleness->second.signature == current_signature) {
		staleness->second.checked_at = check.checked_at;
		staleness->second.snapshot = check.snapshot;
		return;
	}
	if (transaction.IsReconciled(*this, entry_name, current_signature, check.checked_at)) {
		// the transaction has already loaded the entry for this state of Postgres
		return;
	}
	// changed or dropped in Postgres (or loaded without a marker): the entry is loaded again when it is used
	InvalidateEntryLocked(entry_name);
	transaction.SetReconciled(*this, entry_name, current_signature, check.checked_at);
}

void PgTableSet::VerifyEntries(Context &context, PgTransaction &transaction) {
	auto mode = StalenessMode(context);
	if (mode == PgStalenessMode::NONE) {
		return;
	}
	idx_t query_number = database.ActiveQuery(context);
	{
		std::lock_guard<std::mutex> guard(entry_lock);
		if (!is_loaded || set_checked_at > query_number) {
			// when not loaded: the entries are read from Postgres by the caller
			return;
		}
	}
	if (transaction.ReconciledAt(*this, std::string()) > query_number) {
		return;
	}
	if (SnapshotUnchanged(context, query_number)) {
		return;
	}
	auto check = RunStalenessCheck(context, transaction, std::string(), /*use_transaction_connection=*/false);

	std::lock_guard<std::mutex> load_guard(load_lock);
	bool reload = false;
	// the entries that are not the same in Postgres, with their markers there (empty if they do not exist)
	std::vector<std::pair<std::string, std::string>> changed;
	{
		std::lock_guard<std::mutex> guard(entry_lock);
		if (!is_loaded || set_checked_at >= check.checked_at) {
			return;
		}
		if (mode == PgStalenessMode::WHOLE_SET) {
			if (set_signature == check.set_signature) {
				set_checked_at = check.checked_at;
				return;
			}
			if (transaction.IsReconciled(*this, std::string(), check.set_signature, check.checked_at)) {
				return;
			}
			reload = true;
		} else {
			for (auto &entry : entries) {
				auto &entry_name = entry.first;
				auto staleness = entry_staleness.find(entry_name);
				if (staleness != entry_staleness.end() && staleness->second.checked_at >= check.checked_at) {
					continue;
				}
				auto current = check.signatures.find(entry_name);
				if (current == check.signatures.end()) {
					// dropped
					changed.emplace_back(entry_name, std::string());
				} else if (staleness == entry_staleness.end() || staleness->second.signature != current->second) {
					changed.emplace_back(entry_name, current->second);
				} else {
					staleness->second.checked_at = check.checked_at;
					staleness->second.snapshot = check.snapshot;
				}
			}
			for (auto &current : check.signatures) {
				if (entries.find(current.first) != entries.end()) {
					continue;
				}
				auto staleness = entry_staleness.find(current.first);
				if (staleness != entry_staleness.end() && staleness->second.signature == current.second) {
					// could not be loaded before and has not changed since (e.g. a table without columns)
					staleness->second.checked_at = std::max(staleness->second.checked_at, check.checked_at);
					continue;
				}
				// created, or removed from the cache before
				changed.emplace_back(current.first, current.second);
			}
			// without the entries that the transaction has already loaded for this state of Postgres
			changed.erase(std::remove_if(changed.begin(), changed.end(),
			                             [&](const std::pair<std::string, std::string> &entry) {
				                             return transaction.IsReconciled(*this, entry.first, entry.second,
				                                                             check.checked_at);
			                             }),
			              changed.end());
			if (changed.size() > MAX_ENTRY_RELOADS) {
				reload = true;
			} else {
				// loaded again by ReloadInvalidatedEntries, or when they are looked up
				for (auto &entry : changed) {
					InvalidateEntryLocked(entry.first);
				}
				set_checked_at = check.checked_at;
				set_snapshot = check.snapshot;
			}
		}
	}
	if (reload) {
		ClearEntriesLocked();
		LoadEntriesLocked(context, transaction);
	}
	if (mode == PgStalenessMode::WHOLE_SET) {
		transaction.SetReconciled(*this, std::string(), check.set_signature, check.checked_at);
	}
	for (auto &entry : changed) {
		transaction.SetReconciled(*this, entry.first, entry.second, check.checked_at);
	}
}

void PgTableSet::ReloadInvalidatedEntries(Context &context, PgTransaction &transaction) {
	{
		std::lock_guard<std::mutex> guard(entry_lock);
		if (!is_loaded || invalidated_entries.empty()) {
			return;
		}
	}
	std::lock_guard<std::mutex> load_guard(load_lock);
	std::vector<std::string> names;
	{
		std::lock_guard<std::mutex> guard(entry_lock);
		if (!is_loaded) {
			return;
		}
		for (auto &name : invalidated_entries) {
			if (entries.find(name) == entries.end()) {
				names.push_back(name);
			}
		}
		invalidated_entries.clear();
	}
	for (idx_t i = 0; i < names.size(); i++) {
		try {
			ReloadEntry(context, transaction, names[i]);
		} catch (...) {
			// keep the entries that were not loaded
			std::lock_guard<std::mutex> guard(entry_lock);
			invalidated_entries.insert(names.begin() + static_cast<std::ptrdiff_t>(i), names.end());
			throw;
		}
	}
}

PgCatalogItem *PgTableSet::ReloadEntry(Context &context, PgTransaction &transaction, const std::string &name,
                                       const std::function<void(PgTableInfo &)> &adjust) {
	auto mode = StalenessMode(context);
	auto query = TableInfoQuery(context, name);
	std::vector<PgTableInfo> infos;
	PgStalenessCheck check;
	if (mode == PgStalenessMode::PER_ENTRY) {
		// the marker of the table is read right before the table, in the same round trip
		std::unique_ptr<PGResult> result;
		check = RunStalenessCheck(context, transaction, name, /*use_transaction_connection=*/true, query, &result);
		infos = ParseTables(context, transaction, *result);
	} else {
		auto result = RunLoadQuery(context, transaction, query);
		infos = ParseTables(context, transaction, *result);
	}
	{
		std::lock_guard<std::mutex> guard(entry_lock);
		entries.erase(name);
		entry_staleness.erase(name);
	}
	if (infos.empty()) {
		if (check.signatures.find(name) != check.signatures.end()) {
			// The table exists and cannot be loaded (it has no columns). Its marker is kept, so that the check of
			// all the tables does not try to load it again until it changes
			SetEntryLoaded(context, name, check);
		}
		return nullptr;
	}
	if (adjust) {
		adjust(infos[0]);
	}
	auto item = BuildItem(context, infos[0]);
	PgCatalogItem *result;
	{
		std::lock_guard<std::mutex> guard(entry_lock);
		result = &transaction.ReferenceEntry(item);
		AddEntryLocked(name, std::move(item));
	}
	SetEntryLoaded(context, name, check);
	if (mode == PgStalenessMode::WHOLE_SET) {
		// the table was created by this transaction, or by someone else: the marker of the set has changed
		SetEntryModified(context, transaction, name, /*dropped=*/false);
	}
	return result;
}

void PgTableSet::SetEntryLoaded(Context &context, const std::string &name, const PgStalenessCheck &check) {
	std::lock_guard<std::mutex> guard(entry_lock);
	invalidated_entries.erase(name);
	if (StalenessMode(context) != PgStalenessMode::PER_ENTRY) {
		return;
	}
	auto &staleness = entry_staleness[name];
	auto signature = check.signatures.find(name);
	// without a marker the entry is loaded again by the next check
	staleness.signature = signature == check.signatures.end() ? std::string() : signature->second;
	staleness.snapshot = check.snapshot;
	staleness.checked_at = check.checked_at;
}

void PgTableSet::SetEntryModified(Context &context, PgTransaction &transaction, const std::string &name, bool dropped) {
	auto mode = StalenessMode(context);
	if (mode == PgStalenessMode::WHOLE_SET) {
		// the marker is read on the connection of the transaction, which sees the change
		auto check = RunStalenessCheck(context, transaction, std::string(), /*use_transaction_connection=*/true);
		std::lock_guard<std::mutex> guard(entry_lock);
		set_signature = check.set_signature;
		set_checked_at = check.checked_at;
	}
	if (mode != PgStalenessMode::NONE) {
		// the change is not committed yet: a check, which runs on another connection, does not see it. The
		// transaction uses what it has cached, everyone else loads the entry again
		transaction.SetOwnChange(*this, mode == PgStalenessMode::WHOLE_SET ? std::string() : name);
	}
	std::lock_guard<std::mutex> guard(entry_lock);
	entry_staleness.erase(name);
	if (dropped) {
		invalidated_entries.erase(name);
	}
}

PgCatalogItem *PgTableSet::LoadModifiedEntry(Context &context, PgTransaction &transaction, const std::string &name,
                                             const std::function<void(PgTableInfo &)> &adjust) {
	transaction.SetWritten();
	PgCatalogItem *result;
	{
		std::lock_guard<std::mutex> guard(load_lock);
		result = ReloadEntry(context, transaction, name, adjust);
	}
	SetEntryModified(context, transaction, name, /*dropped=*/false);
	return result;
}

void PgTableSet::EntryModified(Context &context, PgTransaction &transaction, const std::string &name, bool dropped) {
	transaction.SetWritten();
	SetEntryModified(context, transaction, name, dropped);
}

void PgTableSet::DropEntry(Context &context, PgTransaction &transaction, const std::string &name) {
	transaction.SetWritten();
	transaction.AddModifiedEntry(schema.GetTables(), name);
	{
		std::lock_guard<std::mutex> guard(entry_lock);
		entries.erase(name);
	}
	SetEntryModified(context, transaction, name, /*dropped=*/true);
}

bool PgTableSet::InvalidateEntryLocked(const std::string &name) {
	entry_staleness.erase(name);
	// Scan loads the entry again
	invalidated_entries.insert(name);
	return entries.erase(name) > 0;
}

bool PgTableSet::InvalidateEntry(const std::string &name) {
	std::lock_guard<std::mutex> guard(entry_lock);
	std::string entry_name;
	FindEntryLocked(name, entry_name);
	return InvalidateEntryLocked(entry_name);
}

void PgTableSet::ClearEntries() {
	std::lock_guard<std::mutex> guard(load_lock);
	ClearEntriesLocked();
}

void PgTableSet::ClearEntriesLocked() {
	std::lock_guard<std::mutex> guard(entry_lock);
	entry_map.clear();
	entries.clear();
	invalidated_entries.clear();
	entry_staleness.clear();
	set_signature.clear();
	set_snapshot.clear();
	set_checked_at = 0;
	is_loaded = false;
}

//===--------------------------------------------------------------------===//
// The catalog of a transaction
//===--------------------------------------------------------------------===//
VirtualCatalogEntry *PgTransaction::GetTable(Context &context, PgSchema &schema, const std::string &name) {
	auto item = schema.GetTables()->GetEntry(context, *this, name);
	return item ? item->entry.get() : nullptr;
}

VirtualCatalogEntry *PgTransaction::GetViewTable(Context &context, PgSchema &schema, const std::string &name) {
	auto item = schema.GetTables()->GetEntry(context, *this, name);
	return item && item->view_table ? item->view_table.get() : nullptr;
}

std::vector<VirtualCatalogEntry *> PgTransaction::ListTables(Context &context, PgSchema &schema) {
	std::vector<VirtualCatalogEntry *> result;
	schema.GetTables()->Scan(context, *this, [&](PgCatalogItem &item) { result.push_back(item.entry.get()); });
	return result;
}

std::vector<std::pair<std::string, std::string>> PgTransaction::ListIndexes(Context &context, PgSchema &schema) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	auto entry = indexes.find(schema.GetPgName());
	if (entry != indexes.end()) {
		return entry->second;
	}
	std::vector<std::pair<std::string, std::string>> result;
	if (!BooleanSetting(context, "pg_use_information_schema_introspection", false)) {
		auto rows = Query(&context, "SELECT tablename, indexname FROM pg_indexes WHERE schemaname = " +
		                                pgutil::WriteLiteral(schema.GetPgName()) + " ORDER BY indexname");
		for (idx_t row = 0; row < rows->Count(); row++) {
			result.emplace_back(rows->GetString(row, 0), rows->GetString(row, 1));
		}
	} else {
		// as the original: information_schema has no indexes, the catalog knows those created through it
		result = schema.GetCreatedIndexes();
	}
	indexes[schema.GetPgName()] = result;
	return result;
}

VirtualIndexEntry *PgTransaction::GetIndex(Context &context, PgSchema &schema, const std::string &name) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	auto &schema_indexes = index_entries[schema.GetPgName()];
	auto existing = schema_indexes.find(name);
	if (existing != schema_indexes.end()) {
		return existing->second;
	}
	VirtualIndexEntry *result = nullptr;
	for (auto &index : ListIndexes(context, schema)) {
		if (index.second != name) {
			continue;
		}
		auto table = GetTable(context, schema, index.first);
		if (!table || !dynamic_cast<PgTable *>(table)) {
			break;
		}
		auto &pg_table = table->Cast<PgTable>();
		auto &columns = pg_table.GetInfo().columns;
		if (columns.empty()) {
			break;
		}
		// the expressions of the index are not read: the index names the first column of the table
		auto sql = "CREATE INDEX " + RenderQuotedIdentifier(name) + " ON " + RenderQuotedIdentifier(index.first) +
		           " (" + RenderQuotedIdentifier(columns[0].name) + ")";
		result = &Keep(std::make_unique<VirtualIndexEntry>(pg_table, sql)).Cast<VirtualIndexEntry>();
		break;
	}
	schema_indexes[name] = result;
	return result;
}

//===--------------------------------------------------------------------===//
// Schema
//===--------------------------------------------------------------------===//
PgSchema::PgSchema(PgDatabase &database, const std::string &name)
    : VirtualSchemaEntry(database, name), pg_name(name), tables(std::make_shared<PgTableSet>(*this, database)) {
}

PgDatabase &PgSchema::GetPgDatabase() {
	return GetDatabase().Cast<PgDatabase>();
}

static PgTransaction &GetPgTransaction(detail::VirtualCatalogInput &input) {
	return input.GetTransaction().Cast<PgTransaction>();
}

VirtualCatalogEntry *PgSchema::FindTable(TableFindInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto name = std::string(input.GetName());
	if (pgutil::StartsWith(name, VIEW_TABLE_PREFIX)) {
		return transaction.GetViewTable(input.GetContext(), *this, name.substr(strlen(VIEW_TABLE_PREFIX)));
	}
	return transaction.GetTable(input.GetContext(), *this, name);
}

void PgSchema::ListTables(TableListInput &input) {
	auto &transaction = GetPgTransaction(input);
	for (auto entry : transaction.ListTables(input.GetContext(), *this)) {
		input.Add(*entry);
	}
}

static std::string QualifiedPgName(const std::string &schema, const std::string &name) {
	return pgutil::WriteIdentifier(schema) + "." + pgutil::WriteIdentifier(name);
}

static VirtualCatalogEntry &FindCreatedEntry(Context &context, PgTransaction &transaction, PgSchema &schema,
                                             const std::string &name,
                                             const std::function<void(PgTableInfo &)> &adjust = nullptr) {
	auto item = schema.GetTables()->LoadModifiedEntry(context, transaction, name, adjust);
	// a rollback removes the created entry from the cache; a changed one is kept, as the original does
	transaction.AddModifiedEntry(schema.GetTables(), name);
	if (!item) {
		ThrowError(ErrorCode::CATALOG, "Postgres: the entry \"" + name + "\" was created but cannot be read");
	}
	return *item->entry;
}

VirtualTableEntry &PgSchema::CreateTable(TableCreateInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto &context = input.GetContext();
	auto name = std::string(input.GetName());
	std::string sql = "CREATE TABLE " + QualifiedPgName(pg_name, name) + "(";
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		sql += pgutil::WriteIdentifier(std::string(input.GetColumnName(i))) + " ";
		sql += DuckDBTypeToPostgres(input.GetColumnType(i));
		if (input.IsColumnNotNull(i)) {
			sql += " NOT NULL";
		}
		auto generated = input.GetColumnGenerated(i);
		auto default_value = input.GetColumnDefault(i);
		if (generated) {
			sql += " GENERATED ALWAYS AS(" + std::string(*generated) + ")";
		} else if (default_value) {
			sql += " DEFAULT(" + std::string(*default_value) + ")";
		}
	}
	for (idx_t i = 0; i < input.GetConstraintCount(); i++) {
		sql += ", " + std::string(input.GetConstraint(i));
	}
	sql += ")";
	transaction.Execute(&context, sql);
	// as the original, the entry keeps the DuckDB type aliases and defaults it was created with
	std::vector<std::pair<std::string, std::string>> created_types;
	std::vector<std::pair<std::string, std::string>> created_defaults;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto column_name = std::string(input.GetColumnName(i));
		created_types.emplace_back(column_name, input.GetColumnType(i).ToText());
		auto default_value = input.GetColumnDefault(i);
		if (default_value && !input.GetColumnGenerated(i)) {
			created_defaults.emplace_back(column_name, std::string(*default_value));
		}
	}
	auto adjust = [&](PgTableInfo &info) {
		for (auto &column : info.columns) {
			for (auto &created : created_types) {
				if (column.pg_name == created.first) {
					column.create_type_sql = created.second;
				}
			}
			for (auto &created : created_defaults) {
				if (column.pg_name == created.first && column.default_kind == 'd') {
					column.create_default = created.second;
				}
			}
		}
	};
	auto &entry = FindCreatedEntry(context, transaction, *this, name, adjust);
	if (!dynamic_cast<PgTable *>(&entry)) {
		ThrowError(ErrorCode::CATALOG, "Postgres: the table \"" + name + "\" was created as another kind of entry");
	}
	return entry.Cast<VirtualTableEntry>();
}

VirtualViewEntry &PgSchema::CreateView(ViewCreateInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto &context = input.GetContext();
	auto name = std::string(input.GetName());
	std::string sql = "CREATE VIEW " + QualifiedPgName(pg_name, name) + " ";
	if (input.GetColumnAliasCount() > 0) {
		sql += "(";
		for (idx_t i = 0; i < input.GetColumnAliasCount(); i++) {
			sql += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(std::string(input.GetColumnAlias(i)));
		}
		sql += ") ";
	}
	sql += "AS " + std::string(input.GetQuery());
	transaction.Execute(&context, sql);
	auto &entry = FindCreatedEntry(context, transaction, *this, name);
	if (!dynamic_cast<VirtualViewEntry *>(&entry)) {
		ThrowError(ErrorCode::CATALOG, "Postgres: the view \"" + name + "\" was created as another kind of entry");
	}
	return entry.Cast<VirtualViewEntry>();
}

void PgSchema::DropTable(VirtualTableEntry &table, TableDropInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto &pg_table = table.Cast<PgTable>();
	// the kind the statement names, as the original sends it: Postgres refuses DROP VIEW of a table
	auto drop_view = input.GetRequestedKind() == TableDropInput::Kind::VIEW;
	std::string sql = (drop_view ? "DROP VIEW " : "DROP TABLE ") + QualifiedPgName(pg_name, pg_table.GetInfo().name);
	if (input.IsCascade()) {
		sql += " CASCADE";
	}
	transaction.Execute(&input.GetContext(), sql);
	tables->DropEntry(input.GetContext(), transaction, pg_table.GetInfo().name);
	ForgetCreatedIndexes(pg_table.GetInfo().name, std::string());
	if (input.IsCascade() || pg_table.GetInfo().has_children) {
		// the views that depend on the table, the partitions and inheritance children are dropped with it
		tables->ClearEntries();
	}
}

void PgSchema::DropView(VirtualViewEntry &view, ViewDropInput &input) {
	auto &transaction = GetPgTransaction(input);
	// Postgres refuses DROP TABLE of a view
	auto drop_table = input.GetRequestedKind() == ViewDropInput::Kind::TABLE;
	std::string sql =
	    (drop_table ? "DROP TABLE " : "DROP VIEW ") + QualifiedPgName(pg_name, std::string(view.GetName()));
	if (input.IsCascade()) {
		sql += " CASCADE";
	}
	transaction.Execute(&input.GetContext(), sql);
	tables->DropEntry(input.GetContext(), transaction, std::string(view.GetName()));
	if (input.IsCascade()) {
		tables->ClearEntries();
	}
}

std::optional<LogicalType> PgSchema::FindType(TypeFindInput &input) {
	auto &context = input.GetContext();
	std::string type_name;
	PgType type;
	if (!GetPgDatabase().FindType(context, GetPgTransaction(input), pg_name, std::string(input.GetName()), type_name,
	                              type)) {
		return std::nullopt;
	}
	auto &factory = context.GetFactory();
	return type.ToLogicalType(factory).WithAlias(factory, type_name);
}

void PgSchema::ListTypes(TypeListInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	for (auto &entry : GetPgDatabase().ListTypes(context, GetPgTransaction(input), pg_name)) {
		input.Add(entry.first, entry.second.ToLogicalType(factory).WithAlias(factory, entry.first));
	}
}

static std::string CreateTypeSQL(const std::string &qualified_name, const LogicalType &type) {
	std::string sql = "CREATE TYPE " + qualified_name + " AS ";
	switch (type.GetTypeId()) {
	case LogicalTypeId::ENUM:
		sql += "ENUM(";
		for (idx_t i = 0; i < type.GetEnumSize(); i++) {
			sql += (i > 0 ? ", " : "") + pgutil::WriteLiteral(type.GetEnumValue(i));
		}
		return sql + ")";
	case LogicalTypeId::STRUCT:
		sql += "(";
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			sql += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(type.GetStructChildName(i)) + " " +
			       DuckDBTypeToPostgres(type.GetStructChildType(i));
		}
		return sql + ")";
	default:
		ThrowError(ErrorCode::BINDER, "Unsupported type for CREATE TYPE in Postgres");
	}
}

void PgSchema::CreateType(TypeCreateInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto sql = CreateTypeSQL(QualifiedPgName(pg_name, std::string(input.GetName())), input.GetType());
	transaction.Execute(&input.GetContext(), sql);
	GetPgDatabase().InvalidateTypes();
}

void PgSchema::DropType(TypeDropInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto &context = input.GetContext();
	std::string type_name(input.GetName());
	PgType type;
	GetPgDatabase().FindType(context, transaction, pg_name, std::string(input.GetName()), type_name, type);
	std::string sql = "DROP TYPE " + QualifiedPgName(pg_name, type_name);
	if (input.IsCascade()) {
		sql += " CASCADE";
	}
	transaction.Execute(&context, sql);
	GetPgDatabase().InvalidateTypes();
	if (input.IsCascade()) {
		// the columns of the type are dropped with it
		tables->ClearEntries();
	}
}

static std::string PgColumnName(const PgTable &table, const std::string &name) {
	for (auto &column : table.GetInfo().columns) {
		if (pgutil::CIEquals(column.name, name)) {
			return column.pg_name;
		}
	}
	return name;
}

void PgSchema::AlterTable(VirtualTableEntry &table, TableAlterInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto &pg_table = table.Cast<PgTable>();
	std::string sql = "ALTER TABLE " + QualifiedPgName(pg_name, pg_table.GetInfo().name);
	switch (input.GetKind()) {
	case Alteration::RENAME_TABLE:
		sql += " RENAME TO " + pgutil::WriteIdentifier(std::string(input.GetNewName()));
		break;
	case Alteration::RENAME_COLUMN:
		sql += " RENAME COLUMN  " + pgutil::WriteIdentifier(PgColumnName(pg_table, std::string(input.GetColumnName())));
		sql += " TO " + pgutil::WriteIdentifier(std::string(input.GetNewName()));
		break;
	case Alteration::ADD_COLUMN: {
		sql += " ADD COLUMN  ";
		if (input.GetIfExists()) {
			sql += "IF NOT EXISTS ";
		}
		sql += pgutil::WriteIdentifier(std::string(input.GetNewName())) + " ";
		// the type as DuckDB writes it, like the original extension (DOUBLE is FLOAT, float8 in Postgres)
		sql += input.GetColumnType().ToText();
		auto default_value = input.GetColumnDefault();
		if (default_value) {
			sql += " DEFAULT " + std::string(*default_value);
		}
		break;
	}
	case Alteration::DROP_COLUMN:
		sql += " DROP COLUMN  ";
		if (input.GetIfExists()) {
			sql += "IF EXISTS ";
		}
		sql += pgutil::WriteIdentifier(PgColumnName(pg_table, std::string(input.GetColumnName())));
		break;
	case Alteration::SET_COLUMN_NOT_NULL:
	case Alteration::DROP_COLUMN_NOT_NULL:
		if (GetPgDatabase().RemotePushdownEnabled()) {
			// the original runs these only as a statement pushed into Postgres
			sql +=
			    " ALTER COLUMN " + pgutil::WriteIdentifier(PgColumnName(pg_table, std::string(input.GetColumnName())));
			sql += input.GetKind() == Alteration::SET_COLUMN_NOT_NULL ? " SET NOT NULL" : " DROP NOT NULL";
			break;
		}
		ThrowError(ErrorCode::BINDER, "Unsupported ALTER TABLE type - Postgres tables only support RENAME TABLE, "
		                              "RENAME COLUMN, ADD COLUMN and DROP COLUMN");
	default:
		ThrowError(ErrorCode::BINDER, "Unsupported ALTER TABLE type - Postgres tables only support RENAME TABLE, "
		                              "RENAME COLUMN, ADD COLUMN and DROP COLUMN");
	}
	auto &context = input.GetContext();
	transaction.Execute(&context, sql);
	auto table_name = pg_table.GetInfo().name;
	// as the original: all the tables are loaded again, the partitions and inheritance children change with the table
	tables->ClearEntries();
	tables->EntryModified(context, transaction, table_name, input.GetKind() == Alteration::RENAME_TABLE);
	if (input.GetKind() == Alteration::RENAME_TABLE) {
		tables->EntryModified(context, transaction, std::string(input.GetNewName()), false);
	}
}

void PgSchema::SetComment(VirtualCatalogEntry &entry, CommentInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto column = input.GetColumnName();
	auto comment = input.GetComment();
	std::string entry_name =
	    dynamic_cast<PgTable *>(&entry) ? entry.Cast<PgTable>().GetInfo().name : std::string(entry.GetName());
	std::string sql = "COMMENT ON ";
	if (column) {
		std::string column_name(*column);
		if (dynamic_cast<PgTable *>(&entry)) {
			column_name = PgColumnName(entry.Cast<PgTable>(), column_name);
		}
		sql += "COLUMN " + QualifiedPgName(pg_name, entry_name) + "." + pgutil::WriteIdentifier(column_name);
	} else {
		sql += dynamic_cast<VirtualViewEntry *>(&entry) ? "VIEW " : "TABLE ";
		sql += QualifiedPgName(pg_name, entry_name);
	}
	sql += " IS " + (comment ? pgutil::WriteLiteral(std::string(*comment)) : std::string("NULL"));
	transaction.Execute(&input.GetContext(), sql);
	tables->LoadModifiedEntry(input.GetContext(), transaction, entry_name);
}

VirtualIndexEntry *PgSchema::FindIndex(IndexFindInput &input) {
	auto &transaction = GetPgTransaction(input);
	return transaction.GetIndex(input.GetContext(), *this, std::string(input.GetName()));
}

void PgSchema::ListIndexes(IndexListInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto &context = input.GetContext();
	for (auto &index : transaction.ListIndexes(context, *this)) {
		auto entry = transaction.GetIndex(context, *this, index.second);
		if (entry) {
			input.Add(*entry);
		}
	}
}

VirtualIndexEntry *PgSchema::CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) {
	auto &transaction = GetPgTransaction(input);
	auto &pg_table = table.Cast<PgTable>();
	std::string sql = "CREATE";
	if (input.IsUnique()) {
		sql += " UNIQUE";
	}
	sql += " INDEX " + pgutil::QuoteIdentifier(std::string(input.GetName())) + " ON ";
	sql += pgutil::QuoteIdentifier(pg_name) + "." + pgutil::QuoteIdentifier(pg_table.GetInfo().name) + "(";
	for (idx_t i = 0; i < input.GetExpressionCount(); i++) {
		sql += (i > 0 ? ", " : "") + std::string(input.GetExpression(i));
	}
	sql += ")";
	transaction.Execute(&input.GetContext(), sql);
	transaction.SetWritten();
	transaction.ClearIndexCache();
	{
		std::lock_guard<std::mutex> guard(created_index_lock);
		created_indexes.emplace_back(pg_table.GetInfo().name, std::string(input.GetName()));
	}
	return nullptr;
}

std::vector<std::pair<std::string, std::string>> PgSchema::GetCreatedIndexes() {
	std::lock_guard<std::mutex> guard(created_index_lock);
	return created_indexes;
}

void PgSchema::ForgetCreatedIndexes(const std::string &table, const std::string &index) {
	std::lock_guard<std::mutex> guard(created_index_lock);
	auto forgotten = [&](const std::pair<std::string, std::string> &entry) {
		return (!table.empty() && entry.first == table) || (!index.empty() && entry.second == index);
	};
	auto end = std::remove_if(created_indexes.begin(), created_indexes.end(), forgotten);
	created_indexes.erase(end, created_indexes.end());
}

void PgSchema::DropIndex(VirtualIndexEntry &index, IndexDropInput &input) {
	auto &transaction = GetPgTransaction(input);
	std::string sql = "DROP INDEX " + QualifiedPgName(pg_name, std::string(index.GetName()));
	if (input.IsCascade()) {
		sql += " CASCADE";
	}
	transaction.Execute(&input.GetContext(), sql);
	transaction.SetWritten();
	transaction.ClearIndexCache();
	ForgetCreatedIndexes(std::string(), std::string(index.GetName()));
}

//===--------------------------------------------------------------------===//
// Table
//===--------------------------------------------------------------------===//
PgTable::PgTable(PgSchema &schema, const VirtualTableInfo &info, PgTableInfo table_info_p)
    : VirtualTableEntry(schema, info), table_info(std::move(table_info_p)) {
}

bool PgTable::HasTableOidRowId() const {
	return table_info.has_children && !table_info.is_view &&
	       GetSchema().GetDatabase().Cast<PgDatabase>().GetVersion().type_v != PostgresInstanceType::REDSHIFT;
}

void FillTableBindData(Context &context, PgDatabase &database, const PgTableInfo &info, PgScanBindData &bind) {
	bind.database_name = database.GetName();
	bind.schema_name = info.schema;
	bind.table_name = info.name;
	for (auto &column : info.columns) {
		bind.names.push_back(column.pg_name);
		bind.display_names.push_back(column.name);
		bind.types.push_back(column.type);
		bind.pg_type_names.push_back(column.pg_type_sql);
		bind.column_types.push_back(column.pg_column_type);
	}
	bind.type_config = PgTypeConfig::FromContext(context);
	bind.query_mode = GetQueryMode(context);
	bind.use_text_protocol = database.UseTextProtocol(context);
	bind.redshift = database.GetVersion().type_v == PostgresInstanceType::REDSHIFT;
	bind.check_column_types = database.CheckColumnTypes(context);
}

void PgTable::BindScan(ScanBindInput &input) {
	auto &context = input.GetContext();
	auto &database = GetSchema().GetDatabase().Cast<PgDatabase>();
	PgScanBindData bind;
	FillTableBindData(context, database, table_info, bind);
	bind.has_table_oid = HasTableOidRowId();
	// a scan in a transaction that modified the database runs on one thread, see PostgresScanInitGlobal
	bind.SetTablePages(context, database, table_info.is_view ? 0 : table_info.pages, true);
	// see https://www.postgresql.org/docs/current/storage-page-layout.html
	idx_t row_size = 23 + bind.types.size() * 8;
	idx_t rows_per_page = (8192 - 23) / row_size;
	if (rows_per_page < 1) {
		rows_per_page = 1;
	}
	input.SetCardinality(bind.pages_approx * rows_per_page, false);
	input.SetBindData<PgScanBindData>(std::move(bind));
}

namespace {

//! Whether the binary COPY cannot write the values of a column to its Postgres type
bool CopyRequiresText(const PgType &type) {
	if (type.info != PgTypeAnnotation::STANDARD) {
		return true;
	}
	switch (type.id) {
	case LogicalTypeId::LIST: {
		auto &child = type.children[0];
		if (child.id != LogicalTypeId::LIST && child.id != LogicalTypeId::STRUCT) {
			if (child.oid == 0 || child.id == LogicalTypeId::ENUM) {
				return true;
			}
			if (child.oid != PostgresOidOf(child.id)) {
				return true;
			}
		}
		return CopyRequiresText(child);
	}
	case LogicalTypeId::STRUCT:
		for (auto &child : type.children) {
			// a binary record names the type of each field, which is not known for arrays and records
			if (child.id == LogicalTypeId::ENUM || child.id == LogicalTypeId::LIST ||
			    child.id == LogicalTypeId::STRUCT || CopyRequiresText(child)) {
				return true;
			}
		}
		return false;
	default:
		return false;
	}
}

PgCopyFormat GetCopyFormat(Context &context, const PgTableInfo &info, const std::vector<idx_t> &columns) {
	auto mode = GetQueryMode(context);
	if (mode == PgQueryMode::PLAIN_QUERY_TEXT) {
		return PgCopyFormat::TEXT;
	}
	if (mode == PgQueryMode::AUTO && !BooleanSetting(context, "pg_use_binary_copy", true)) {
		return PgCopyFormat::TEXT;
	}
	for (auto column : columns) {
		if (CopyRequiresText(info.columns[column].type)) {
			return PgCopyFormat::TEXT;
		}
	}
	return PgCopyFormat::BINARY;
}

int32_t ColumnSRID(Factory &factory, const PgColumnInfo &column) {
	if (column.type.id != LogicalTypeId::GEOMETRY) {
		return 0;
	}
	auto srid = GeometrySRID(column.type.ToLogicalType(factory));
	return srid > 0 ? srid : -1;
}

std::string RandomName(const std::string &prefix) {
	std::random_device device;
	std::mt19937_64 generator(device());
	static constexpr const char *HEX = "0123456789abcdef";
	std::string result = prefix;
	for (idx_t i = 0; i < 32; i++) {
		result += HEX[generator() % 16];
	}
	return result;
}

std::vector<WriteColumn> GetWriteColumns(DataChunk &chunk, idx_t count, const std::vector<int32_t> &srids) {
	std::vector<WriteColumn> columns;
	for (idx_t c = 0; c < count; c++) {
		auto vec = chunk.GetVector(c);
		vec.Flatten();
		columns.emplace_back(std::move(vec), c < srids.size() ? srids[c] : 0);
	}
	return columns;
}

void VerifyAffectedRows(const PgTableInfo &info, const char *operation, int64_t affected_rows, idx_t row_count) {
	if (affected_rows < 0 || static_cast<idx_t>(affected_rows) <= row_count) {
		return;
	}
	ThrowError(ErrorCode::TRANSACTION,
	           std::string(operation) + " of the Postgres table \"" + info.schema + "\".\"" + info.name +
	               "\": Postgres has changed " + std::to_string(affected_rows) + " rows, while " +
	               std::to_string(row_count) +
	               " rows were selected for the statement (a row id has matched more than one row, or a rule of the "
	               "table has changed other rows). The transaction is aborted, its changes are not committed.");
}

std::string CtidText(int64_t row_id) {
	return "(" + std::to_string(row_id >> 16) + "," + std::to_string(row_id & 0xFFFF) + ")";
}

class PgInsert final : public VirtualTableModification {
public:
	PgInsert(PgTable &table, std::vector<idx_t> columns, std::vector<int32_t> srids, PgCopyFormat format)
	    : table(table), columns(std::move(columns)), srids(std::move(srids)), format(format) {
	}

	void Sink(SinkInput &input) override {
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<PgTransaction>();
		auto chunk = input.GetChunk();
		auto count = chunk.GetRowCount();
		if (count == 0) {
			return;
		}
		auto &info = table.GetInfo();
		// as the original: a generated column takes only NULL, and a NULL in a column with a default is filled in by
		// Postgres. The rows are written in runs that leave out the same columns
		std::vector<VectorView> views;
		std::vector<Vector> vectors;
		vectors.reserve(columns.size());
		for (idx_t c = 0; c < columns.size(); c++) {
			vectors.push_back(chunk.GetVector(c));
			vectors.back().Flatten();
			views.push_back(vectors.back().GetView());
			auto &column = info.columns[columns[c]];
			if (column.default_kind != 'g') {
				continue;
			}
			for (idx_t r = 0; r < count; r++) {
				if (views[c].IsValid(r)) {
					ThrowError(ErrorCode::INVALID_INPUT,
					           "Cannot insert into a generated column \"" + column.pg_name + "\"");
				}
			}
		}
		CheckColumnTypes(context, transaction, views, count);
		auto uses_default = [&](idx_t c, idx_t r) {
			auto kind = info.columns[columns[c]].default_kind;
			return kind == 'g' || (kind == 'd' && !views[c].IsValid(r));
		};
		idx_t start = 0;
		while (start < count) {
			std::vector<bool> run_defaults(columns.size());
			for (idx_t c = 0; c < columns.size(); c++) {
				run_defaults[c] = uses_default(c, start);
			}
			idx_t end = start + 1;
			for (; end < count; end++) {
				bool same = true;
				for (idx_t c = 0; c < columns.size() && same; c++) {
					same = uses_default(c, end) == run_defaults[c];
				}
				if (!same) {
					break;
				}
			}
			WriteRun(context, transaction, chunk, run_defaults, start, end - start);
			start = end;
		}
	}

private:
	//! Checks the types of the columns before their first values are sent
	void CheckColumnTypes(Context &context, PgTransaction &transaction, const std::vector<VectorView> &views,
	                      idx_t count) {
		std::lock_guard<std::mutex> guard(check_lock);
		if (!write_check) {
			auto &database = table.GetSchema().GetDatabase().Cast<PgDatabase>();
			write_check = std::make_unique<PgWriteCheck>(context, database, table.GetInfo(), columns,
			                                             format == PgCopyFormat::TEXT);
		}
		if (!write_check->HasNewColumns(views, count)) {
			return;
		}
		PGConnection *connection;
		auto connection_guard = transaction.LockConnection(&context, connection);
		write_check->Run(context, *connection);
	}

	void WriteRun(Context &context, PgTransaction &transaction, DataChunk &chunk, const std::vector<bool> &defaults,
	              idx_t offset, idx_t count) {
		auto &info = table.GetInfo();
		std::vector<std::string> names;
		std::vector<WriteColumn> write_columns;
		for (idx_t c = 0; c < columns.size(); c++) {
			if (defaults[c]) {
				continue;
			}
			names.push_back(info.columns[columns[c]].pg_name);
			auto vec = chunk.GetVector(c);
			vec.Flatten();
			write_columns.emplace_back(std::move(vec), srids[c]);
		}
		if (names.empty()) {
			// every column is filled in by Postgres
			transaction.Execute(&context, "INSERT INTO " + QualifiedPgName(info.schema, info.name) +
			                                  " SELECT FROM generate_series(1, " + std::to_string(count) + ")");
			return;
		}
		PGConnection *connection_ptr;
		auto guard = transaction.LockConnection(&context, connection_ptr);
		auto &connection = *connection_ptr;
		auto state = PgCopyState::FromContext(context, format);
		connection.BeginCopyTo(&context, PgCopyWriter::CopyQuery(info.schema, info.name, names, format));
		PgCopyWriter writer(state);
		writer.WriteHeader();
		writer.WriteRows(context.GetFactory(), write_columns, offset, count);
		writer.WriteFooter();
		writer.Flush(&context, connection);
		connection.FinishCopy(&context);
	}

private:
	PgTable &table;
	std::vector<idx_t> columns;
	std::vector<int32_t> srids;
	PgCopyFormat format;
	std::mutex check_lock;
	std::unique_ptr<PgWriteCheck> write_check;
};

class PgUpdate final : public VirtualTableModification {
public:
	PgUpdate(PgTable &table, std::vector<idx_t> columns) : table(table), columns(std::move(columns)) {
	}

	void Sink(SinkInput &input) override {
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<PgTransaction>();
		auto chunk = input.GetChunk();
		auto count = chunk.GetRowCount();
		if (count == 0) {
			return;
		}
		auto &info = table.GetInfo();
		bool table_oid = table.HasTableOidRowId();
		if (temp_name.empty()) {
			temp_name = RandomName("update_data_");
			std::string sql = "CREATE LOCAL TEMPORARY TABLE " + pgutil::WriteIdentifier(temp_name) + "(";
			for (auto column : columns) {
				auto &col = info.columns[column];
				// a text column gets VARCHAR, the type the original writes for it
				bool is_text = col.pg_type_sql == "text" || col.pg_type_sql.rfind("character varying", 0) == 0;
				sql += pgutil::WriteIdentifier(col.pg_name) + " " + (is_text ? "VARCHAR" : col.pg_type_sql) + ", ";
			}
			sql += "__page_id_string VARCHAR";
			if (table_oid) {
				sql += ", __table_oid OID";
			}
			sql += ") ON COMMIT DROP";
			transaction.Execute(&context, sql);
		}
		{
			// the temporary table has the types of the catalog, the values are converted to them
			std::vector<Vector> vectors;
			std::vector<VectorView> views;
			vectors.reserve(columns.size());
			for (idx_t c = 0; c < columns.size(); c++) {
				vectors.push_back(chunk.GetVector(c));
				vectors.back().Flatten();
				views.push_back(vectors.back().GetView());
			}
			if (!write_check) {
				auto &database = table.GetSchema().GetDatabase().Cast<PgDatabase>();
				write_check = std::make_unique<PgWriteCheck>(context, database, info, columns, true);
			}
			if (write_check->HasNewColumns(views, count)) {
				PGConnection *check_connection;
				auto check_guard = transaction.LockConnection(&context, check_connection);
				write_check->Run(context, *check_connection);
			}
		}
		auto write_columns = GetWriteColumns(chunk, columns.size(), {});
		auto row_ids = chunk.GetVector(columns.size());
		row_ids.Flatten();
		auto row_view = row_ids.GetView();
		std::unique_ptr<Vector> oids;
		VectorView oid_view {};
		if (table_oid) {
			oids = std::make_unique<Vector>(chunk.GetVector(columns.size() + 1));
			oids->Flatten();
			oid_view = oids->GetView();
		}
		auto state = PgCopyState::FromContext(context, PgCopyFormat::TEXT);
		PgCopyWriter writer(state);
		auto &factory = context.GetFactory();
		for (idx_t r = 0; r < count; r++) {
			for (idx_t c = 0; c < write_columns.size(); c++) {
				writer.WriteTextValue(factory, write_columns[c], r);
				writer.buffer += '\t';
			}
			writer.buffer += CtidText(row_view.Data<int64_t>()[row_view.SelAt(r)]);
			if (table_oid) {
				writer.buffer += "\t" + std::to_string(oid_view.Data<int64_t>()[oid_view.SelAt(r)]);
			}
			writer.buffer += "\n";
		}
		writer.WriteFooter();
		PGConnection *connection_ptr;
		auto guard = transaction.LockConnection(&context, connection_ptr);
		auto &connection = *connection_ptr;
		connection.BeginCopyTo(&context, PgCopyWriter::CopyQuery(std::string(), temp_name, {}, PgCopyFormat::TEXT));
		writer.Flush(&context, connection);
		connection.FinishCopy(&context);
		update_count += count;
	}

	void Finalize(FinalizeInput &input) override {
		if (temp_name.empty()) {
			return;
		}
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<PgTransaction>();
		auto &info = table.GetInfo();
		std::string sql = "UPDATE " + QualifiedPgName(info.schema, info.name) + " SET ";
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &name = info.columns[columns[i]].pg_name;
			sql += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(name) + " = " + pgutil::WriteIdentifier(temp_name) +
			       "." + pgutil::WriteIdentifier(name);
		}
		sql += " FROM " + pgutil::WriteIdentifier(temp_name) + " WHERE " + pgutil::WriteIdentifier(info.name) +
		       ".ctid=__page_id_string::TID";
		if (table.HasTableOidRowId()) {
			sql += " AND " + pgutil::WriteIdentifier(info.name) + ".tableoid=" + pgutil::WriteIdentifier(temp_name) +
			       ".__table_oid";
		}
		std::unique_ptr<PGResult> result;
		{
			// Postgres reports an error when it cannot convert the values of the temporary table: the type of a
			// column has probably changed, the table is removed from the cache
			PGConnection *connection;
			auto guard = transaction.LockConnection(&context, connection);
			TypeErrorScope type_errors(*connection);
			result = transaction.Query(&context, sql);
		}
		VerifyAffectedRows(info, "UPDATE", result->AffectedRows(), update_count);
	}

private:
	PgTable &table;
	std::vector<idx_t> columns;
	std::string temp_name;
	idx_t update_count = 0;
	std::unique_ptr<PgWriteCheck> write_check;
};

class PgDelete final : public VirtualTableModification {
public:
	explicit PgDelete(PgTable &table) : table(table) {
	}

	void Sink(SinkInput &input) override {
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<PgTransaction>();
		auto chunk = input.GetChunk();
		auto count = chunk.GetRowCount();
		bool table_oid = table.HasTableOidRowId();
		auto row_ids = chunk.GetVector(0);
		row_ids.Flatten();
		auto row_view = row_ids.GetView();
		std::unique_ptr<Vector> oids;
		VectorView oid_view {};
		if (table_oid) {
			oids = std::make_unique<Vector>(chunk.GetVector(1));
			oids->Flatten();
			oid_view = oids->GetView();
		}
		for (idx_t r = 0; r < count; r++) {
			int64_t oid = table_oid ? oid_view.Data<int64_t>()[oid_view.SelAt(r)] : -1;
			auto &batch = batches[oid];
			if (!batch.ctids.empty()) {
				batch.ctids += ",";
			}
			batch.ctids += "'" + CtidText(row_view.Data<int64_t>()[row_view.SelAt(r)]) + "'";
			batch.count++;
			if (batch.ctids.size() > 3000) {
				Flush(context, transaction, oid, batch);
			}
		}
	}

	void Finalize(FinalizeInput &input) override {
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<PgTransaction>();
		for (auto &batch : batches) {
			Flush(context, transaction, batch.first, batch.second);
		}
	}

private:
	struct Batch {
		std::string ctids;
		idx_t count = 0;
	};

	void Flush(Context &context, PgTransaction &transaction, int64_t oid, Batch &batch) {
		if (batch.ctids.empty()) {
			return;
		}
		auto &info = table.GetInfo();
		std::string sql = "DELETE FROM " + QualifiedPgName(info.schema, info.name) + " WHERE ";
		if (oid >= 0) {
			sql += "tableoid = '" + std::to_string(oid) + "'::oid AND ";
		}
		sql += "ctid IN (" + batch.ctids + ")";
		auto result = transaction.Query(&context, sql);
		VerifyAffectedRows(info, "DELETE", result->AffectedRows(), batch.count);
		batch.ctids.clear();
		batch.count = 0;
	}

	PgTable &table;
	std::map<int64_t, Batch> batches;
};

} // namespace

std::unique_ptr<VirtualTableModification> PgTable::BeginModification(ModifyBeginInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	if (table_info.is_view) {
		ThrowError(ErrorCode::BINDER, "Cannot modify the rows of the Postgres view \"" + table_info.name + "\"");
	}
	std::vector<idx_t> columns;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		columns.push_back(input.GetColumnIndex(i));
	}
	switch (input.GetKind()) {
	case Modification::INSERT_ROWS: {
		if (input.IsReturning()) {
			ThrowError(ErrorCode::BINDER, "RETURNING clause not yet supported for insertion into Postgres table");
		}
		std::vector<int32_t> srids;
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &column = table_info.columns[columns[i]];
			srids.push_back(ColumnSRID(factory, column));
			input.SetColumnType(i, PostgresWriteType(factory, column.type.ToLogicalType(factory)));
		}
		auto format = GetCopyFormat(context, table_info, columns);
		return std::make_unique<PgInsert>(*this, std::move(columns), std::move(srids), format);
	}
	case Modification::UPDATE_ROWS:
		if (input.IsReturning()) {
			ThrowError(ErrorCode::BINDER, "RETURNING clause not yet supported for updates of a Postgres table");
		}
		return std::make_unique<PgUpdate>(*this, std::move(columns));
	case Modification::DELETE_ROWS:
		if (input.IsReturning()) {
			ThrowError(ErrorCode::BINDER, "RETURNING clause not yet supported for deletion of a Postgres table");
		}
		return std::make_unique<PgDelete>(*this);
	default:
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "Unsupported modification of a Postgres table");
	}
}

//===--------------------------------------------------------------------===//
// Database
//===--------------------------------------------------------------------===//
namespace {

// clang-format off
const char *const CONNECTION_OPTION_NAMES[] = {
    "host", "hostaddr", "port", "dbname", "user", "password", "passfile", "require_auth", "channel_binding",
    "connect_timeout", "client_encoding", "options", "application_name", "fallback_application_name", "keepalives",
    "keepalives_idle", "keepalives_interval", "keepalives_count", "tcp_user_timeout", "replication", "gssencmode",
    "sslmode", "requiressl", "sslnegotiation", "sslcompression", "sslcert", "sslkey", "sslkeylogfile", "sslpassword",
    "sslcertmode", "sslrootcert", "sslcrl", "sslcrldir", "sslsni", "requirepeer", "ssl_min_protocol_version",
    "ssl_max_protocol_version", "min_protocol_version", "max_protocol_version", "krbsrvname", "gsslib",
    "gssdelegation", "scram_client_key", "scram_server_key", "service", "target_session_attrs", "load_balance_hosts",
    "oauth_issuer", "oauth_client_id", "oauth_client_secret", "oauth_scope"};
// clang-format on

std::vector<std::string> ExtractSchemas(const Value &value) {
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, "Value for \"SCHEMA\" option must not be null");
	}
	auto type = value.GetLogicalType();
	std::vector<std::string> result;
	switch (type.GetTypeId()) {
	case LogicalTypeId::VARCHAR: {
		auto name = value.ToText();
		if (name.empty()) {
			ThrowError(ErrorCode::BINDER, "Value \"SCHEMA\" option must be not empty");
		}
		result.push_back(name);
		return result;
	}
	case LogicalTypeId::LIST: {
		if (type.GetListChildType().GetTypeId() != LogicalTypeId::VARCHAR) {
			ThrowError(ErrorCode::BINDER,
			           "Value for \"SCHEMA\" option must be either \"VARCHAR\" or \"VARCHAR[]\", was: \"" +
			               type.ToText() + "\"");
		}
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			auto child = value.GetChild(i);
			if (child.IsNull()) {
				ThrowError(ErrorCode::BINDER, "Values for \"SCHEMA\" option must not be null");
			}
			auto name = child.ToText();
			if (name.empty()) {
				ThrowError(ErrorCode::BINDER, "Values \"SCHEMA\" option must be not empty");
			}
			result.push_back(name);
		}
		return result;
	}
	default:
		ThrowError(ErrorCode::BINDER, "Value for `SCHEMA` option must be either \"VARCHAR\" or \"VARCHAR[]\", was: \"" +
		                                  type.ToText() + "\"");
	}
}

//! The number of code points of a valid UTF-8 string, or -1
//! The terminal columns of a code point, approximating Utf8Proc::RenderWidth: 0 for combining marks and zero-width
//! characters, 2 for East Asian wide (W) and fullwidth (F) characters and emoji, otherwise 1
int64_t CodepointWidth(uint32_t cp) {
	if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
	    (cp >= 0x200B && cp <= 0x200F) || (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE00 && cp <= 0xFE0F) ||
	    (cp >= 0xFE20 && cp <= 0xFE2F)) {
		return 0;
	}
	bool wide = (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) || (cp >= 0x3041 && cp <= 0x33FF) ||
	            (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
	            (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) ||
	            (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
	            (cp >= 0x1F680 && cp <= 0x1F6FF) || (cp >= 0x1F900 && cp <= 0x1F9FF) ||
	            (cp >= 0x1FA70 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD);
	return wide ? 2 : 1;
}

//! The number of terminal columns the text takes, or -1 when it is not valid UTF-8
int64_t Utf8RenderWidth(const std::string &text) {
	int64_t width = 0;
	for (idx_t i = 0; i < text.size();) {
		auto c = static_cast<unsigned char>(text[i]);
		idx_t size = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
		if (size == 0 || i + size > text.size()) {
			return -1;
		}
		uint32_t cp = size == 1 ? c : size == 2 ? (c & 0x1F) : size == 3 ? (c & 0x0F) : (c & 0x07);
		for (idx_t k = 1; k < size; k++) {
			auto next = static_cast<unsigned char>(text[i + k]);
			if ((next >> 6) != 0x2) {
				return -1;
			}
			cp = (cp << 6) | (next & 0x3F);
		}
		i += size;
		width += CodepointWidth(cp);
	}
	return width;
}

void CheckConnectDisplay(const Value &value) {
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, "Value for \"CONNECT_DISPLAY\" option must not be null");
	}
	auto display = value.ToText();
	auto width = Utf8RenderWidth(display);
	if (width < 0) {
		ThrowError(ErrorCode::BINDER, "Value for \"CONNECT_DISPLAY\" option must be valid UTF-8");
	}
	for (idx_t i = 0; i < display.size(); i++) {
		auto c = static_cast<unsigned char>(display[i]);
		bool is_control = c < 0x20 || c == 0x7f;
		if (c == 0xc2 && i + 1 < display.size()) {
			auto next = static_cast<unsigned char>(display[i + 1]);
			is_control = is_control || (next >= 0x80 && next <= 0x9f);
		}
		if (is_control) {
			ThrowError(ErrorCode::BINDER, "Value for \"CONNECT_DISPLAY\" option must not contain control characters - "
			                              "the value is rendered directly into the shell prompt");
		}
	}
	if (width > 1024) {
		ThrowError(ErrorCode::BINDER, "Value for \"CONNECT_DISPLAY\" option must be at most 1024 columns wide, was " +
		                                  std::to_string(width));
	}
}

PgTextProtocolMode ExtractTextProtocolMode(const Value &value) {
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, "Value for \"USE_TEXT_PROTOCOL\" option must not be null");
	}
	if (value.GetLogicalType().GetTypeId() == LogicalTypeId::BOOLEAN) {
		return value.Get<bool>() ? PgTextProtocolMode::TEXT : PgTextProtocolMode::BINARY;
	}
	auto param = value.ToText();
	auto lower = pgutil::Lower(param);
	if (lower == "auto") {
		return PgTextProtocolMode::AUTO;
	}
	if (lower == "true") {
		return PgTextProtocolMode::TEXT;
	}
	if (lower == "false") {
		return PgTextProtocolMode::BINARY;
	}
	ThrowError(ErrorCode::BINDER,
	           "Invalid value \"" + param + "\" for use_text_protocol, expected TRUE, FALSE or AUTO");
}

bool ContainsApplicationName(const std::string &conninfo) {
	char *errmsg = nullptr;
	auto options = PQconninfoParse(conninfo.c_str(), &errmsg);
	if (!options) {
		std::string error;
		if (errmsg) {
			error = errmsg;
			PQfreemem(errmsg);
		}
		ThrowError(ErrorCode::INVALID_INPUT, "Failed to parse connection string: \"" + error + "\"");
	}
	bool found = false;
	for (auto option = options; option->keyword; option++) {
		if ((strcmp(option->keyword, "application_name") == 0 ||
		     strcmp(option->keyword, "fallback_application_name") == 0) &&
		    option->val && strlen(option->val) > 0) {
			found = true;
			break;
		}
	}
	PQconninfoFree(options);
	if (errmsg) {
		PQfreemem(errmsg);
	}
	return found;
}

bool IsURI(const std::string &text) {
	return pgutil::StartsWith(text, "postgresql://") || pgutil::StartsWith(text, "postgres://");
}

void AppendDefaultApplicationName(std::string &text, bool uri) {
	if (!uri) {
		if (text.empty() || text.back() != ' ') {
			text.push_back(' ');
		}
	} else {
		// libpq allows '?' in the user info, so the query starts at the first '?' after it
		auto scheme_end = text.find("://");
		auto start = scheme_end == std::string::npos ? 0 : scheme_end + 3;
		auto user_info_end = text.find_first_of("@/", start);
		if (user_info_end != std::string::npos && text[user_info_end] == '@') {
			start = user_info_end + 1;
		}
		auto query_start = text.find('?', start);
		if (query_start == std::string::npos) {
			text.push_back('?');
		} else if (query_start + 1 < text.size() && text.back() != '&') {
			text.push_back('&');
		}
	}
	text += "fallback_application_name=DuckDB";
}

std::string CreateConnectionString(const std::optional<Secret> &secret, const std::string &attach_path) {
	std::string connection_string = attach_path;
	bool user_specified_app_name = ContainsApplicationName(connection_string);
	bool secret_has_app_name = false;
	std::string secret_connection_info;
	if (secret) {
		auto uri = secret->GetValue("uri");
		if (uri && !uri->IsNull()) {
			for (auto name : CONNECTION_OPTION_NAMES) {
				auto option = secret->GetValue(name);
				if (option && !option->IsNull()) {
					ThrowError(ErrorCode::BINDER, std::string("Options with name \"") + name +
					                                  "\" cannot be specified when 'URI' option is specified");
				}
			}
			if (!attach_path.empty()) {
				ThrowError(ErrorCode::BINDER,
				           "ATTACH path must be empty when 'URI' option is specified, was: \"" + attach_path + "\"");
			}
			auto result = uri->ToText();
			if (!ContainsApplicationName(result)) {
				AppendDefaultApplicationName(result, true);
			}
			return result;
		}
		for (auto name : {"application_name", "fallback_application_name"}) {
			auto option = secret->GetValue(name);
			secret_has_app_name = secret_has_app_name || (option && !option->IsNull());
		}
		for (auto name : CONNECTION_OPTION_NAMES) {
			auto option = secret->GetValue(name);
			if (option && !option->IsNull()) {
				secret_connection_info +=
				    std::string(name) + "=" + pgutil::EscapeConnectionValue(option->ToText()) + " ";
			}
		}
	}
	if (!(user_specified_app_name || secret_has_app_name)) {
		if (IsURI(connection_string)) {
			// libpq cannot read key/value pairs in front of a URI, so the name goes into the URI
			AppendDefaultApplicationName(connection_string, true);
		} else {
			AppendDefaultApplicationName(secret_connection_info, false);
			secret_connection_info.push_back(' ');
		}
	}
	return secret_connection_info + connection_string;
}

} // namespace

PgDatabase::PgDatabase(VirtualCatalog::AttachInput &input)
    : VirtualDatabase(input), name(input.GetName()), attach_path(input.GetPath()), read_only(input.IsReadOnly()),
      scan_function(*this, CreatePostgresScanFunction(input.GetContext().GetFactory())) {
	auto &context = input.GetContext();
	if (!BooleanSetting(context, "enable_external_access", true)) {
		ThrowError(ErrorCode::PERMISSION, "Attaching Postgres databases is disabled through configuration");
	}
	static constexpr const char *KNOWN_OPTIONS[] = {
	    "secret", "schema", "isolation_level", "use_text_protocol", "secret_storage_table", "connect_display"};
	for (auto option : input.GetOptionNames()) {
		bool known = false;
		for (auto known_option : KNOWN_OPTIONS) {
			known = known || pgutil::CIEquals(std::string(option), known_option);
		}
		if (!known) {
			ThrowError(ErrorCode::BINDER, "Unrecognized option for Postgres attach: " + std::string(option));
		}
	}
	std::string secret_name;
	auto secret_option = input.GetOption("secret");
	if (secret_option) {
		secret_name = secret_option->ToText();
	}
	auto schema_option = input.GetOption("schema");
	if (schema_option) {
		schema_filter = ExtractSchemas(*schema_option);
	}
	auto isolation_option = input.GetOption("isolation_level");
	if (isolation_option) {
		auto param = isolation_option->ToText();
		auto lower = pgutil::Lower(param);
		if (lower == "read committed") {
			isolation_level = PgIsolationLevel::READ_COMMITTED;
		} else if (lower == "repeatable read") {
			isolation_level = PgIsolationLevel::REPEATABLE_READ;
		} else if (lower == "serializable") {
			isolation_level = PgIsolationLevel::SERIALIZABLE;
		} else {
			ThrowError(ErrorCode::BINDER, "Invalid value \"" + param +
			                                  "\" for isolation_level, expected READ COMMITTED, REPEATABLE READ or "
			                                  "SERIALIZABLE");
		}
	}
	auto text_option = input.GetOption("use_text_protocol");
	if (text_option) {
		text_protocol_mode = ExtractTextProtocolMode(*text_option);
	}
	auto secret_storage_option = input.GetOption("secret_storage_table");
	// SECRET_STORAGE_TABLE '' disables the storage, as in the original
	if (secret_storage_option && (secret_storage_option->IsNull() || !secret_storage_option->ToText().empty())) {
		ThrowError(ErrorCode::NOT_IMPLEMENTED,
		           "The \"SECRET_STORAGE_TABLE\" option is not supported by this build of the Postgres extension");
	}
	auto display_option = input.GetOption("connect_display");
	if (display_option) {
		CheckConnectDisplay(*display_option);
	}

	// without a secret, the unnamed postgres secret supplies the settings if it exists
	std::optional<Secret> secret;
	if (secret_name.empty()) {
		secret = context.GetSecretByName("__default_postgres");
	} else {
		secret = context.GetSecretByName(secret_name);
		if (!secret) {
			ThrowError(ErrorCode::BINDER, "Secret with name \"" + secret_name + "\" not found");
		}
	}
	if (secret && secret->GetType() != "postgres") {
		secret.reset();
	}
	connection_string = CreateConnectionString(secret, attach_path);
	default_schema = schema_filter.empty() ? "public" : schema_filter[0];
	input.SetDefaultSchema(default_schema);

	remote_pushdown = BooleanSetting(context, "pg_enable_remote_pushdown", true);
	pool = std::make_shared<PgConnectionPool>(PgConnectionPool::CreateConfig(context), connection_string, attach_path);
	{
		auto connection = pool->Acquire();
		version = connection->GetPostgresVersion(&context);
	}
	parallel_scans_supported =
	    BooleanSetting(context, "pg_use_ctid_scan", true) && !UseTextProtocol(context) && version.major_v >= 14;
	if (version.type_v != PostgresInstanceType::REDSHIFT) {
		// Redshift speaks a different SQL dialect
		input.EnableQueryPushdown();
		if (remote_pushdown) {
			// INSERT, UPDATE, DELETE and MERGE are offered too; those this database does not claim run in DuckDB
			input.EnableStatementPushdown();
		}
	}
	input.EnableConnect();
	RegisterDatabase(this);
}

PgDatabase::~PgDatabase() {
	UnregisterDatabase(this);
	pool->Shutdown();
}

std::unique_ptr<PGConnection> PgDatabase::Connect() {
	return PGConnection::Open(connection_string, attach_path);
}

std::string PgDatabase::BeginTransactionQuery() const {
	std::string query = "BEGIN TRANSACTION ISOLATION LEVEL ";
	switch (isolation_level) {
	case PgIsolationLevel::READ_COMMITTED:
		query += "READ COMMITTED";
		break;
	case PgIsolationLevel::SERIALIZABLE:
		query += "SERIALIZABLE";
		break;
	default:
		query += "REPEATABLE READ";
		break;
	}
	if (read_only) {
		query += " READ ONLY";
	}
	return query;
}

bool PgDatabase::UseTextProtocol(Context &context) const {
	switch (GetQueryMode(context)) {
	case PgQueryMode::COPY_BINARY:
	case PgQueryMode::PLAIN_QUERY_BINARY:
		return false;
	case PgQueryMode::PLAIN_QUERY_TEXT:
		return true;
	default:
		switch (text_protocol_mode) {
		case PgTextProtocolMode::TEXT:
			return true;
		case PgTextProtocolMode::BINARY:
			return false;
		default:
			// Redshift does not support the binary COPY protocol
			return BooleanSetting(context, "pg_use_text_protocol", false) ||
			       version.type_v == PostgresInstanceType::REDSHIFT;
		}
	}
}

std::unique_ptr<VirtualCatalogTransaction> PgDatabase::BeginTransaction(BeginTransactionInput &input) {
	return std::make_unique<PgTransaction>(*this, read_only || input.IsReadOnly());
}

VirtualSchemaEntry *PgDatabase::FindSchema(SchemaFindInput &input) {
	auto &transaction = input.GetTransaction().Cast<PgTransaction>();
	auto &context = input.GetContext();
	auto schema_name = std::string(input.GetName());
	if (schema_name == "pg_temp") {
		schema_name = transaction.GetTemporarySchema(context);
	}
	auto schema = transaction.GetSchema(context, schema_name);
	if (!schema && schema_name == "main") {
		// DuckDB's default schema name: the default schema of the Postgres database, unless Postgres has a "main"
		schema = transaction.GetSchema(context, default_schema);
	}
	return schema;
}

void PgDatabase::ListSchemas(SchemaListInput &input) {
	auto &transaction = input.GetTransaction().Cast<PgTransaction>();
	auto &context = input.GetContext();
	auto names = transaction.GetSchemaNames(context);
	for (auto &schema_name : names) {
		auto schema = transaction.GetSchema(context, schema_name);
		if (schema) {
			input.Add(*schema);
		}
	}
}

VirtualSchemaEntry &PgDatabase::CreateSchema(SchemaCreateInput &input) {
	auto &transaction = input.GetTransaction().Cast<PgTransaction>();
	auto &context = input.GetContext();
	auto schema_name = std::string(input.GetName());
	transaction.Execute(&context, "CREATE SCHEMA " + pgutil::WriteIdentifier(schema_name));
	transaction.SetWritten();
	InvalidateSchemaNames();
	auto schema = transaction.GetSchema(context, schema_name);
	if (!schema) {
		ThrowError(ErrorCode::CATALOG, "Postgres: the schema \"" + schema_name + "\" was created but cannot be read");
	}
	return *schema;
}

void PgDatabase::DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &input) {
	auto &transaction = input.GetTransaction().Cast<PgTransaction>();
	std::string sql = "DROP SCHEMA " + pgutil::WriteIdentifier(schema.Cast<PgSchema>().GetPgName());
	if (input.IsCascade()) {
		sql += " CASCADE";
	}
	transaction.Execute(&input.GetContext(), sql);
	transaction.SetWritten();
	InvalidateSchemaNames();
	schema.Cast<PgSchema>().GetTables()->ClearEntries();
}

void PgDatabase::OnDetach(Context &) {
	pool->Shutdown();
}

uint64_t PgDatabase::GetDatabaseSize(DatabaseSizeInput &input) {
	auto &transaction = input.GetTransaction().Cast<PgTransaction>();
	auto result = transaction.Query(&input.GetContext(), "SELECT pg_database_size(current_database())");
	return static_cast<uint64_t>(result->GetInt64(0, 0));
}

namespace {

//! The connections the CONNECT sessions of a DuckDB connection run on, pinned in the pools of the databases
struct PgConnectState final : public ContextState {
	struct Session {
		std::weak_ptr<PgConnectionPool> pool;
		uint64_t connection_id;
	};
	std::mutex lock;
	std::map<std::string, Session> sessions;

	//! A session ends with DISCONNECT, a CONNECT to another database or the DETACH of its database: its connection
	//! goes back to the pool, which resets it (temporary tables, settings, an open transaction)
	void OnQueryEnd(Context &context, std::optional<std::string_view>) override {
		std::vector<PgPooledConnection> ended;
		try {
			std::lock_guard<std::mutex> guard(lock);
			if (sessions.empty()) {
				return;
			}
			auto connected = VirtualCatalog::FindConnectedDatabase(context, POSTGRES_CATALOG_TYPE);
			auto database = connected ? &connected->Cast<PgDatabase>() : nullptr;
			for (auto entry = sessions.begin(); entry != sessions.end();) {
				auto pool = entry->second.pool.lock();
				if (pool && database && database->GetName() == entry->first && database->GetPoolPtr() == pool) {
					++entry;
					continue;
				}
				if (pool) {
					try {
						ended.push_back(pool->UnpinConnection(entry->second.connection_id));
					} catch (...) {
						// the connection was closed already
					}
				}
				entry = sessions.erase(entry);
			}
		} catch (...) {
			// checked again when the next query ends
		}
	}

	~PgConnectState() override {
		for (auto &session : sessions) {
			auto pool = session.second.pool.lock();
			if (!pool) {
				continue;
			}
			try {
				pool->UnpinConnection(session.second.connection_id);
			} catch (...) {
				// the connection was closed already
			}
		}
	}
};

constexpr const char *CONNECT_STATE_KEY = "postgres_connect_session";

} // namespace

uint64_t PgDatabase::GetConnectSessionConnection(Context &context) {
	auto &state = context.GetOrCreateState<PgConnectState>(
	    CONNECT_STATE_KEY, [](Context &) { return std::unique_ptr<PgConnectState>(new PgConnectState()); });
	std::lock_guard<std::mutex> guard(state.lock);
	auto entry = state.sessions.find(name);
	if (entry != state.sessions.end() && entry->second.pool.lock() == pool) {
		return entry->second.connection_id;
	}
	// like postgres_pin_connection, the session does not wait for a free slot in the pool
	auto connection = pool->ForceAcquire();
	try {
		if (read_only && version.type_v != PostgresInstanceType::REDSHIFT) {
			// the statements of the session used to run in read-only transactions: keep the transactions of the
			// session read-only (DISCARD ALL resets this when the connection is returned to the pool)
			connection->Execute(&context, "SET default_transaction_read_only = on");
		}
	} catch (...) {
		connection.Invalidate();
		throw;
	}
	auto id = pool->PinConnection(std::move(connection));
	state.sessions[name] = PgConnectState::Session {pool, id};
	return id;
}

void PgDatabase::PushdownQuery(QueryPushdownInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto kind = input.GetKind();
	if (kind == QueryPushdownInput::Kind::CONNECT) {
		// the statements issued while CONNECT-ed run on the connection of the CONNECT session as written, outside of
		// the transaction DuckDB runs them in: the client controls the transactions of the session
		auto connection_id = GetConnectSessionConnection(context);
		input.SetFunctionName("postgres_query");
		input.AddArgument(Value::Create(factory, varchar_t(name)));
		input.AddArgument(Value::Create(factory, varchar_t(std::string(input.GetSQL()))));
		input.AddNamedArgument("suppress_dml_output", Value::Create(factory, true));
		input.AddNamedArgument("connection", Value::Create(factory, static_cast<uint64_t>(connection_id)));
		return;
	}
	if (kind != QueryPushdownInput::Kind::QUERY || !remote_pushdown) {
		return;
	}
	PushdownRemoteQuery(input);
}

PgDatabase *PgDatabase::Find(Context &context, const std::string &database_name) {
	auto database = VirtualCatalog::FindDatabase(context, POSTGRES_CATALOG_TYPE, database_name);
	return database ? &database->Cast<PgDatabase>() : nullptr;
}

PgDatabase &PgDatabase::FindOrThrow(Context &context, const std::string &database_name) {
	auto database = Find(context, database_name);
	if (database) {
		return *database;
	}
	// as the original: a database that is attached but is not a Postgres database has its own message
	bool attached = false;
	try {
		auto connection = context.Connect();
		auto statement =
		    connection.ParseSQL("SELECT 1 FROM duckdb_databases() WHERE lower(database_name) = lower(?)").Next();
		std::vector<Value> values;
		values.push_back(Value::Create(connection.GetFactory(), varchar_t(database_name)));
		auto result = connection.Execute(statement, values);
		auto chunk = result.FetchChunk();
		attached = chunk && chunk.GetRowCount() > 0;
	} catch (std::exception &) {
		attached = false;
	}
	if (attached) {
		ThrowError(ErrorCode::BINDER,
		           "Attached database \"" + database_name + "\" does not refer to a Postgres database");
	}
	ThrowError(ErrorCode::BINDER, "Failed to find attached database \"" + database_name + "\"");
}

PgDatabase &PgDatabase::FindAttached(Context &context, const std::string &database_name) {
	auto database = Find(context, database_name);
	if (!database) {
		// as the original's lookup of an attached database during execution
		ThrowError(ErrorCode::INVALID_INPUT,
		           "Attached PostgreSQL database not found in the specified client session, name: \"" + database_name +
		               "\"");
	}
	return *database;
}

void PgTransaction::CheckExecutionWithoutTransaction() {
	if (started) {
		ThrowError(ErrorCode::INVALID,
		           "Execution without a Transaction is not possible if a Transaction already started");
	}
	if (read_only) {
		ThrowError(ErrorCode::INVALID, "Execution without a Transaction is not possible in Read Only Mode");
	}
}

PgTransaction &PgDatabase::GetTransaction(Context &context, const std::string &database_name, bool modifies) {
	auto &database = FindAttached(context, database_name);
	return database.VirtualDatabase::GetTransaction(context, modifies).Cast<PgTransaction>();
}

static void PostgresScanToString(TableFunction::ToStringInput &input) {
	auto &bind = input.GetBindData<PgScanBindData>();
	if (!bind.table_name.empty()) {
		input.Set("Table", bind.table_name);
	}
	std::string filters;
	for (auto &filter : bind.display_filters) {
		filters += (filters.empty() ? "" : "\n") + filter;
	}
	if (!filters.empty()) {
		input.Set("Filters", filters);
	}
}

TableFunction CreatePostgresScanFunction(Factory &factory) {
	auto function = TableFunction::Create(factory);
	function.SetName("postgres_scan")
	    .SetProjectionPushdown(true)
	    .SetInitGlobalCallback(PostgresScanInitGlobal)
	    .SetInitLocalCallback(PostgresScanInitLocal)
	    .SetExecCallback(PostgresScanExec)
	    .SetProgressCallback(PostgresScanProgress)
	    .SetFilterPushdownCallback(PostgresScanFilterPushdown)
	    .SetPartitionDataCallback(PostgresScanPartitionData)
	    .SetToStringCallback(PostgresScanToString);
	return function;
}

} // namespace postgres_scanner
