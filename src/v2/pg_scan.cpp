#include "pg_scan.hpp"

#include "pg_column_check.hpp"

#include <cmath>
#include <cstring>
#include <map>

namespace postgres_scanner {

//===--------------------------------------------------------------------===//
// Bind
//===--------------------------------------------------------------------===//
void PgScanBindData::SetTablePages(Context &context, const PgDatabase &database, int64_t approx_num_pages,
                                   bool parallel) {
	auto setting = UnsignedSetting(context, "pg_pages_per_task");
	pages_per_task = setting && *setting > 0 ? *setting : DEFAULT_PAGES_PER_TASK;
	bool use_ctid_scan = BooleanSetting(context, "pg_use_ctid_scan", true);
	if (use_text_protocol) {
		// a ctid scan is only supported for the binary protocol
		use_ctid_scan = false;
	}
	if (database.GetVersion().major_v < 14) {
		// a parallel ctid scan is not efficient on older versions (duckdb/postgres_scanner#186)
		use_ctid_scan = false;
	}
	if (approx_num_pages < 0) {
		// e.g. a partitioned table
		use_ctid_scan = false;
	}
	pages_approx = use_ctid_scan ? static_cast<idx_t>(approx_num_pages) : 0;
	if (!parallel || use_text_protocol) {
		max_threads = 1;
	} else {
		max_threads = pages_approx / pages_per_task;
		if (max_threads < 1) {
			max_threads = 1;
		}
	}
}

namespace {

//===--------------------------------------------------------------------===//
// States
//===--------------------------------------------------------------------===//
//! The scans of a database in a query. A query with more than one materializes their streams in the buffer manager,
//! as the original does. The count does not depend on the order the scans are initialized in for correctness: a scan
//! that begins before another registers is detached by the transaction when the connection is used again
struct PgScanRegistry {
	struct Entry {
		idx_t registered = 0;
		idx_t alive = 0;
	};
	std::mutex lock;
	std::map<std::pair<const PgDatabase *, idx_t>, Entry> scans;
};

PgScanRegistry &GetScanRegistry() {
	static NoDestructor<PgScanRegistry> registry;
	return *registry;
}

struct PgScanGlobalState {
	std::mutex lock;
	PgDatabase *database = nullptr;
	PgTransaction *transaction = nullptr;
	//! For postgres_query without the transaction, or on a pinned connection
	PgPooledConnection own_connection;
	bool own_connection_pinned = false;
	std::vector<idx_t> column_ids;
	std::vector<PgType> column_types;
	std::string select_list;
	idx_t page_idx = 0;
	idx_t batch_idx = 0;
	idx_t max_threads = 1;
	bool single_task_taken = false;
	//! The table is read with one query rather than in ctid ranges
	bool single_query = false;
	bool used_main_connection = false;
	std::string snapshot;
	//! A command of postgres_query / postgres_execute: its row count, returned once
	bool command_done = false;
	int64_t command_rows = 0;
	//! The scan is counted in the registry for this query
	std::optional<idx_t> registered_query;
	bool materialize_checked = false;
	bool materialize = false;
	//! PgTransaction::GetSerial of the transaction the scan runs in
	uint64_t transaction_serial = 0;

	std::pair<const PgDatabase *, idx_t> RegistryKey(idx_t query_id) const {
		return std::make_pair(static_cast<const PgDatabase *>(database), query_id);
	}
	void Register(idx_t query_id) {
		auto &registry = GetScanRegistry();
		std::lock_guard<std::mutex> guard(registry.lock);
		auto &entry = registry.scans[RegistryKey(query_id)];
		entry.registered++;
		entry.alive++;
		registered_query = query_id;
	}
	//! Whether the streams of the scan are materialized: other scans of the database run in the query
	bool ShouldMaterialize() {
		std::lock_guard<std::mutex> guard(lock);
		if (!materialize_checked && registered_query) {
			auto &registry = GetScanRegistry();
			std::lock_guard<std::mutex> registry_guard(registry.lock);
			auto entry = registry.scans.find(RegistryKey(*registered_query));
			materialize = entry != registry.scans.end() && entry->second.registered > 1;
		}
		materialize_checked = true;
		return materialize;
	}

	~PgScanGlobalState() {
		if (registered_query) {
			auto &registry = GetScanRegistry();
			std::lock_guard<std::mutex> guard(registry.lock);
			auto entry = registry.scans.find(RegistryKey(*registered_query));
			if (entry != registry.scans.end() && --entry->second.alive == 0) {
				registry.scans.erase(entry);
			}
		}
		if (own_connection && own_connection_pinned) {
			try {
				own_connection.PinBack();
			} catch (...) {
				// the pool of the connection is gone
			}
		}
	}
};

struct PgScanLocalState {
	PgDatabase *database = nullptr;
	PgTransaction *transaction = nullptr;
	//! A connection of this thread, in a transaction on the snapshot of the transaction
	PgPooledConnection worker_connection;
	//! The pool had no connection for this thread
	bool no_connection = false;
	PGConnection *connection = nullptr;
	bool on_transaction = false;
	std::unique_ptr<PgResultStream> stream;
	//! The query of the task, "sql" is the same query or a COPY of it
	std::string query;
	std::string sql;
	//! COPY: the types of the columns were checked on the connection
	bool types_described = false;
	//! A plain query: the types of the result have to be checked before its first row is read
	bool check_result = false;
	//! The first data of the stream was not read yet
	bool first_fetch = false;
	bool has_task = false;
	bool exec = false;
	bool finished = false;
	idx_t batch_idx = 0;
	std::unique_ptr<PgBinaryParser> parser;
	bool header_read = false;
	std::unique_ptr<PGResult> chunk;
	idx_t chunk_row = 0;

	~PgScanLocalState() {
		stream.reset();
		if (worker_connection) {
			// the pool cancels a COPY that was not read to the end when the connection is returned
			worker_connection = PgPooledConnection();
		}
	}
};

bool IsRowIdColumn(idx_t column) {
	return column == VirtualTableInfo::ROW_ID_COLUMN;
}

bool IsTableOidColumn(const PgScanBindData &bind, idx_t column) {
	return bind.has_table_oid && column == VirtualTableInfo::FIRST_VIRTUAL_COLUMN;
}

bool ContainsCastToVarcharDeep(const PgType &type) {
	if (type.info == PgTypeAnnotation::CAST_TO_VARCHAR) {
		return true;
	}
	for (auto &child : type.children) {
		if (ContainsCastToVarcharDeep(child)) {
			return true;
		}
	}
	return false;
}

//! The select list of the scan, and the type each column is read as
void BuildSelectList(const PgScanBindData &bind, PgScanGlobalState &gstate, bool use_text_protocol) {
	std::string result;
	bool names_required = bind.names.size() != gstate.column_ids.size();
	for (idx_t i = 0; i < gstate.column_ids.size(); i++) {
		auto column = gstate.column_ids[i];
		if (column != i) {
			names_required = true;
		}
		if (!result.empty()) {
			result += ", ";
		}
		if (IsRowIdColumn(column)) {
			if (bind.table_name.empty()) {
				result += "NULL";
				gstate.column_types.push_back(PgType::Simple(LogicalTypeId::BIGINT, "BIGINT"));
			} else {
				result += "ctid";
				gstate.column_types.push_back(PgType::Simple(LogicalTypeId::BIGINT, "BIGINT", PgTypeAnnotation::CTID));
			}
			names_required = true;
			continue;
		}
		if (IsTableOidColumn(bind, column)) {
			result += bind.table_name.empty() ? "NULL" : "tableoid::BIGINT";
			gstate.column_types.push_back(PgType::Simple(LogicalTypeId::BIGINT, "BIGINT"));
			names_required = true;
			continue;
		}
		if (TableFunction::IsVirtualColumn(column) || column >= bind.names.size()) {
			// e.g. the column of COUNT(*)
			result += "NULL";
			gstate.column_types.push_back(PgType::Simple(LogicalTypeId::BIGINT, "BIGINT"));
			names_required = true;
			continue;
		}
		auto &type = bind.types[column];
		result += pgutil::WriteIdentifier(bind.names[column]);
		if (type.info == PgTypeAnnotation::TEXT_PROTOCOL_ONLY && !use_text_protocol) {
			ThrowError(ErrorCode::NOT_IMPLEMENTED, "Error reading table \"" + bind.table_name + "\" - column \"" +
			                                           bind.names[column] +
			                                           "\" can only be read using the text protocol, use "
			                                           "pg_query_mode = 'PLAIN_QUERY_TEXT'");
		}
		if (type.info == PgTypeAnnotation::CAST_TO_VARCHAR) {
			result += "::VARCHAR";
			names_required = true;
		} else if (type.id == LogicalTypeId::LIST) {
			if (type.info == PgTypeAnnotation::STANDARD && type.children[0].info == PgTypeAnnotation::CAST_TO_VARCHAR) {
				result += "::VARCHAR[]";
				names_required = true;
			}
		} else if (ContainsCastToVarcharDeep(type)) {
			ThrowError(ErrorCode::NOT_IMPLEMENTED, "Error reading table \"" + bind.table_name +
			                                           "\" - cast to varchar not implemented for composite column \"" +
			                                           bind.names[column] + "\" (type " + type.sql + ")");
		}
		gstate.column_types.push_back(type);
	}
	if (bind.table_name.empty() && !names_required) {
		result.clear();
	}
	gstate.select_list = std::move(result);
}

//! The query of a task, without the COPY
std::string BuildQuery(const PgScanBindData &bind, const PgScanGlobalState &gstate, bool ctid_range, idx_t task_min,
                       idx_t task_max) {
	std::string filter;
	if (ctid_range) {
		filter = "WHERE ctid BETWEEN '(" + std::to_string(task_min) + ",0)'::tid AND '(" + std::to_string(task_max) +
		         ",0)'::tid";
	}
	for (auto &condition : bind.conditions) {
		filter += filter.empty() ? "WHERE " : " AND ";
		filter += condition;
	}
	std::string query;
	if (bind.table_name.empty()) {
		if (!gstate.select_list.empty()) {
			query = "SELECT " + gstate.select_list + " FROM (" + bind.sql + ") AS __unnamed_subquery " + filter;
		} else if (!filter.empty()) {
			query = bind.sql + " " + filter;
		} else {
			query = bind.sql;
		}
	} else {
		query = "SELECT " + gstate.select_list + " FROM " + pgutil::WriteIdentifier(bind.schema_name) + "." +
		        pgutil::WriteIdentifier(bind.table_name) + " " + filter;
	}
	return query;
}

bool UsesCopy(const PgScanBindData &bind) {
	return !(bind.use_text_protocol || bind.query_mode == PgQueryMode::PLAIN_QUERY_BINARY);
}

void SetTaskQuery(const PgScanBindData &bind, PgScanLocalState &lstate, std::string query) {
	lstate.sql = UsesCopy(bind) ? "COPY (" + query + ") TO STDOUT (FORMAT \"binary\");" : query;
	lstate.query = std::move(query);
}

//! Gives the local state its next ctid range (or the whole table), false when there is none left
bool NextTask(const PgScanBindData &bind, PgScanGlobalState &gstate, PgScanLocalState &lstate) {
	std::lock_guard<std::mutex> guard(gstate.lock);
	lstate.exec = false;
	lstate.header_read = false;
	if (bind.pages_approx == 0 || gstate.single_query) {
		if (gstate.single_task_taken) {
			return false;
		}
		gstate.single_task_taken = true;
		lstate.batch_idx = gstate.batch_idx++;
		SetTaskQuery(bind, lstate, BuildQuery(bind, gstate, false, 0, POSTGRES_TID_MAX));
		return true;
	}
	if (gstate.page_idx >= bind.pages_approx) {
		return false;
	}
	lstate.batch_idx = gstate.batch_idx++;
	auto page_max = gstate.page_idx + bind.pages_per_task;
	if (page_max >= bind.pages_approx || page_max > POSTGRES_TID_MAX) {
		// relpages is an estimate: the last task reads to the end
		page_max = POSTGRES_TID_MAX;
	}
	SetTaskQuery(bind, lstate, BuildQuery(bind, gstate, true, gstate.page_idx, page_max));
	gstate.page_idx = page_max;
	return true;
}

//! Gives the thread a connection of the pool, false when the pool has none to spare
bool AcquireWorker(PgScanGlobalState &gstate, PgScanLocalState &lstate) {
	if (lstate.worker_connection) {
		return true;
	}
	return gstate.database->GetPool().TryGetConnection(lstate.worker_connection);
}

void ConnectWorker(Context &context, PgScanGlobalState &gstate, PgScanLocalState &lstate) {
	auto &database = *gstate.database;
	if (!lstate.worker_connection) {
		lstate.worker_connection = database.GetPool().ForceAcquire();
	}
	auto &connection = lstate.worker_connection.GetConnection();
	connection.Execute(&context, database.BeginTransactionQuery());
	if (!gstate.snapshot.empty()) {
		connection.Execute(&context, "SET TRANSACTION SNAPSHOT '" + gstate.snapshot + "'");
	}
	auto statement_timeout = UnsignedSetting(context, "pg_statement_timeout_millis");
	if (statement_timeout) {
		connection.Execute(&context, "SET statement_timeout=" + std::to_string(*statement_timeout));
	}
	auto idle_timeout = UnsignedSetting(context, "pg_idle_in_transaction_timeout_millis");
	if (idle_timeout) {
		connection.Execute(&context, "SET idle_in_transaction_session_timeout=" + std::to_string(*idle_timeout));
	}
	lstate.connection = &lstate.worker_connection.GetConnection();
}

//! COPY: describes the columns the scan reads on the connection of the local state and compares their types
void DescribeColumns(Context &context, const PgScanBindData &bind, PgScanGlobalState &gstate,
                     PgScanLocalState &lstate) {
	if (bind.table_name.empty() && bind.bind_transaction == gstate.transaction_serial) {
		// the transaction that has described the query keeps its tables locked
		return;
	}
	PGConnection *connection = lstate.connection;
	std::unique_lock<std::recursive_mutex> guard;
	if (lstate.on_transaction && lstate.transaction) {
		guard = lstate.transaction->LockConnection(&context, connection);
	}
	if (!bind.table_name.empty()) {
		PgColumnCheck::DescribeTable(context, *connection, bind, gstate.column_ids);
	} else {
		PgColumnCheck::DescribeQuery(context, *connection, bind, gstate.column_ids, lstate.query);
	}
}

struct PgScanGlobalHolder {
	std::unique_ptr<PgScanGlobalState> state;
};

struct PgScanLocalHolder {
	std::unique_ptr<PgScanLocalState> state;
};

bool UsesTextProtocol(const PgScanBindData &bind) {
	return bind.use_text_protocol;
}

} // namespace

//===--------------------------------------------------------------------===//
// Init
//===--------------------------------------------------------------------===//
void PostgresScanInitGlobal(TableFunction::InitGlobalInput &input) {
	auto &bind = input.GetBindData<PgScanBindData>();
	auto &context = input.GetContext();
	auto gstate = std::make_unique<PgScanGlobalState>();
	auto database = &PgDatabase::FindAttached(context, bind.database_name);
	gstate->database = database;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		gstate->column_ids.push_back(input.GetColumnIndex(i));
	}
	PGConnection *connection;
	std::unique_lock<std::recursive_mutex> guard;
	if (bind.pinned_connection_id > 0) {
		// the pinned connection is taken out of the pool while the scan uses it, so that no other scan can
		gstate->own_connection = UnpinConnection(*database, bind.pinned_connection_id);
		gstate->own_connection_pinned = true;
		connection = &gstate->own_connection.GetConnection();
	} else if (bind.use_transaction) {
		gstate->transaction = &PgDatabase::GetTransaction(context, bind.database_name, false);
		guard = gstate->transaction->LockConnection(&context, connection);
	} else {
		PgDatabase::GetTransaction(context, bind.database_name, false).CheckExecutionWithoutTransaction();
		gstate->own_connection = database->GetPool().Acquire();
		connection = &gstate->own_connection.GetConnection();
	}
	for (auto &query : bind.preliminary_queries) {
		connection->Execute(&context, query);
	}
	if (bind.check_column_types && bind.table_name.empty()) {
		gstate->transaction_serial = PgDatabase::GetTransaction(context, bind.database_name, false).GetSerial();
	}
	bool copy = !(bind.use_text_protocol || bind.query_mode == PgQueryMode::PLAIN_QUERY_BINARY);
	auto &statement = bind.prepared_statement;
	if (statement && statement->IsUsableOn(*connection) && (bind.command_only || copy)) {
		// a command and a COPY do not execute the statement prepared in bind
		statement->closed = true;
		connection->ClosePrepared(statement->name);
	}
	if (bind.command_only) {
		// run at execution rather than bind, so that EXPLAIN does not run it
		// a command without parameters runs as a simple query, which can hold several statements
		auto result = bind.params.Empty() ? connection->Query(&context, bind.sql)
		                                  : connection->QueryParams(&context, bind.sql, bind.params, 0);
		if (bind.clear_catalog_cache && gstate->transaction) {
			gstate->transaction->GetDatabase().ClearCache();
		}
		gstate->command_rows = result->AffectedRows();
		input.SetMaxThreads(1);
		input.SetGlobalState<PgScanGlobalHolder>(PgScanGlobalHolder {std::move(gstate)});
		return;
	}
	auto query_id = context.GetQueryId();
	if (query_id) {
		gstate->Register(*query_id);
	}
	BuildSelectList(bind, *gstate, UsesTextProtocol(bind));
	gstate->max_threads = bind.max_threads;
	if (gstate->transaction && database->TransactionModifies(context)) {
		// other connections do not see what the transaction wrote, and a query that starts after a write of the
		// statement would see it: the table is read with a single query
		gstate->max_threads = 1;
		gstate->single_query = true;
	}
	if (gstate->max_threads > 1 && database->GetIsolationLevel() != PgIsolationLevel::READ_COMMITTED &&
	    gstate->transaction) {
		// the threads read on the snapshot of the transaction
		std::string error;
		auto result = connection->TryQuery(&context, "SELECT pg_export_snapshot()", &error);
		if (result && result->Count() > 0) {
			gstate->snapshot = result->GetString(0, 0);
		}
	}
	input.SetMaxThreads(gstate->max_threads);
	input.SetGlobalState<PgScanGlobalHolder>(PgScanGlobalHolder {std::move(gstate)});
}

void PostgresScanInitLocal(TableFunction::InitLocalInput &input) {
	auto &bind = input.GetBindData<PgScanBindData>();
	auto &gstate = *input.GetGlobalState<PgScanGlobalHolder>().state;
	auto &context = input.GetContext();
	auto lstate = std::make_unique<PgScanLocalState>();
	lstate->database = gstate.database;
	lstate->transaction = gstate.transaction;
	lstate->parser = std::make_unique<PgBinaryParser>(bind.type_config);
	if (bind.command_only) {
		input.SetLocalState<PgScanLocalHolder>(PgScanLocalHolder {std::move(lstate)});
		return;
	}
	bool use_main;
	{
		std::lock_guard<std::mutex> guard(gstate.lock);
		use_main = !gstate.used_main_connection;
		gstate.used_main_connection = true;
	}
	if (use_main) {
		if (gstate.transaction) {
			lstate->connection = &gstate.transaction->GetConnection(&context);
			lstate->on_transaction = true;
		} else {
			lstate->connection = &gstate.own_connection.GetConnection();
		}
		lstate->has_task = NextTask(bind, gstate, *lstate);
	} else if (!AcquireWorker(gstate, *lstate)) {
		// the pool is exhausted: the other threads read the table
		lstate->no_connection = true;
		lstate->finished = true;
	} else {
		lstate->has_task = NextTask(bind, gstate, *lstate);
		if (lstate->has_task) {
			ConnectWorker(context, gstate, *lstate);
		}
	}
	input.SetLocalState<PgScanLocalHolder>(PgScanLocalHolder {std::move(lstate)});
}

//===--------------------------------------------------------------------===//
// Exec
//===--------------------------------------------------------------------===//
static void ReadPlainRows(Factory &factory, const PgScanBindData &bind, PgScanLocalState &lstate, PGResult &result,
                          idx_t &result_row, std::vector<VectorSink> &sinks, idx_t &row, idx_t capacity) {
	auto columns = result.ColumnCount();
	if (columns != sinks.size()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Postgres reader - expected " + std::to_string(sinks.size()) +
		                                         " column(s), got " + std::to_string(columns));
	}
	auto binary = PQfformat(result.res, 0) == 1 || (columns > 0 && PQbinaryTuples(result.res));
	while (row < capacity && result_row < result.Count()) {
		for (idx_t c = 0; c < columns; c++) {
			auto &sink = sinks[c];
			if (result.IsNull(result_row, c)) {
				sink.SetNull(row);
				continue;
			}
			auto value = result.GetView(result_row, c);
			if (binary) {
				lstate.parser->SetBuffer(value.data(), value.size());
				lstate.parser->ParseValue(sink, static_cast<int32_t>(value.size()), row);
			} else {
				ParseTextValue(factory, sink, value, row, bind.type_config.numeric_nan_as_null);
			}
		}
		result_row++;
		row++;
	}
}

void PostgresScanExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<PgScanBindData>();
	auto &gstate = *input.GetGlobalState<PgScanGlobalHolder>().state;
	auto &lstate = *input.GetLocalState<PgScanLocalHolder>().state;
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto output = input.GetOutputChunk();
	if (bind.command_only) {
		std::lock_guard<std::mutex> guard(gstate.lock);
		auto vec = output.GetVector(0);
		if (gstate.command_done) {
			vec.SetSize(0);
			return;
		}
		gstate.command_done = true;
		vec.SetSize(1);
		vec.GetDataMutable<int64_t>()[0] = gstate.command_rows;
		vec.GetValidityMutable().SetValid(0);
		return;
	}
	auto capacity = output.GetCapacity();
	std::vector<VectorSink> sinks;
	auto &types = gstate.column_types;
	for (idx_t i = 0; i < output.GetVectorCount(); i++) {
		sinks.emplace_back(output.GetVector(i), types[i], &factory);
		sinks.back().Begin(capacity);
	}
	idx_t row = 0;
	bool copy = !(bind.use_text_protocol || bind.query_mode == PgQueryMode::PLAIN_QUERY_BINARY);
	while (row < capacity && !lstate.finished) {
		if (!lstate.has_task) {
			if (!NextTask(bind, gstate, lstate)) {
				lstate.finished = true;
				break;
			}
			lstate.has_task = true;
			if (!lstate.connection) {
				ConnectWorker(context, gstate, lstate);
			}
		}
		if (!lstate.exec) {
			if (copy && bind.check_column_types && !lstate.types_described) {
				// the data has no types, the results of plain queries are checked when they are read. Every
				// connection of the scan runs its own transaction and has to do this once
				DescribeColumns(context, bind, gstate, lstate);
				lstate.types_described = true;
			}
			lstate.stream = std::make_unique<PgResultStream>(*lstate.connection,
			                                                 lstate.on_transaction ? lstate.transaction : nullptr, copy,
			                                                 bind.use_text_protocol ? 0 : 1);
			lstate.stream->SetParams(&bind.params);
			lstate.stream->SetPreparedStatement(bind.prepared_statement);
			lstate.stream->SetCloseOnDestroy(gstate.own_connection_pinned && !lstate.on_transaction);
			{
				// Postgres reports an error when it cannot apply an operator or a cast of the query to a column:
				// its type has probably changed, the table is removed from the cache
				std::optional<TypeErrorScope> type_errors;
				if (bind.check_column_types && !bind.table_name.empty()) {
					type_errors.emplace(*lstate.connection);
				}
				lstate.stream->Begin(&context, lstate.sql);
				if (gstate.ShouldMaterialize()) {
					// another scan of the database runs in the query: the rows are read whole into the buffer manager
					lstate.stream->Detach(&context);
				}
			}
			lstate.check_result = bind.check_column_types && !copy;
			lstate.first_fetch = bind.check_column_types && !bind.table_name.empty();
			lstate.exec = true;
			lstate.header_read = false;
			lstate.chunk.reset();
			lstate.chunk_row = 0;
			if (bind.clear_catalog_cache && lstate.transaction) {
				lstate.transaction->GetDatabase().ClearCache();
			}
		}
		bool task_done = false;
		if (copy) {
			auto &parser = *lstate.parser;
			while (row < capacity) {
				if (!parser.Ready()) {
					const char *data;
					idx_t size;
					bool has_data;
					if (lstate.first_fetch) {
						TypeErrorScope type_errors(*lstate.connection);
						has_data = lstate.stream->NextCopyRow(&context, data, size);
						lstate.first_fetch = false;
					} else {
						has_data = lstate.stream->NextCopyRow(&context, data, size);
					}
					if (!has_data) {
						task_done = true;
						break;
					}
					parser.SetBuffer(data, size);
				}
				if (!lstate.header_read) {
					parser.CheckHeader();
					lstate.header_read = true;
					continue;
				}
				bool has_row = sinks.empty() ? parser.SkipRow() : parser.ReadRow(sinks, row);
				if (has_row) {
					row++;
				}
			}
		} else {
			while (row < capacity) {
				if (!lstate.chunk || lstate.chunk_row >= lstate.chunk->Count()) {
					if (lstate.first_fetch) {
						TypeErrorScope type_errors(*lstate.connection);
						lstate.chunk = lstate.stream->NextChunk(&context);
						lstate.first_fetch = false;
					} else {
						lstate.chunk = lstate.stream->NextChunk(&context);
					}
					lstate.chunk_row = 0;
					if (!lstate.chunk) {
						task_done = true;
						break;
					}
					if (lstate.check_result) {
						PgColumnCheck::VerifyScanResult(context, bind, gstate.column_ids, lstate.chunk->res,
						                                bind.use_text_protocol);
						lstate.check_result = false;
					}
				}
				ReadPlainRows(factory, bind, lstate, *lstate.chunk, lstate.chunk_row, sinks, row, capacity);
			}
		}
		if (task_done) {
			lstate.stream.reset();
			lstate.has_task = false;
		}
	}
	for (auto &sink : sinks) {
		sink.Finish(row);
	}
}

void PostgresScanProgress(TableFunction::ProgressInput &input) {
	auto &bind = input.GetBindData<PgScanBindData>();
	auto holder = input.TryGetGlobalState<PgScanGlobalHolder>();
	if (!holder || !holder->state || bind.pages_approx == 0) {
		input.SetProgress(0);
		return;
	}
	auto &gstate = *holder->state;
	std::lock_guard<std::mutex> guard(gstate.lock);
	double progress = static_cast<double>(gstate.page_idx) / static_cast<double>(bind.pages_approx);
	input.SetProgress(progress > 1 ? 1 : progress);
}

void PostgresScanPartitionData(TableFunction::PartitionDataInput &input) {
	auto &lstate = *input.GetLocalState<PgScanLocalHolder>().state;
	input.SetBatchIndex(lstate.batch_idx);
}

//===--------------------------------------------------------------------===//
// Filter pushdown
//===--------------------------------------------------------------------===//
namespace {

struct FilterContext {
	PgScanBindData &bind;
	TableFunction::FilterPushdownInput &input;
};

struct PushableColumn {
	std::string sql;
	LogicalTypeId id;
	bool is_text = false;
};

std::optional<PushableColumn> GetPushableColumn(FilterContext &filter, const Expression &expr) {
	if (expr.GetType() != ExpressionType::BOUND_COLUMN_REF) {
		return std::nullopt;
	}
	auto column = filter.input.GetColumnIndex(expr.GetColumnIndex());
	auto &bind = filter.bind;
	if (IsTableOidColumn(bind, column)) {
		return PushableColumn {"tableoid", LogicalTypeId::BIGINT, false};
	}
	if (TableFunction::IsVirtualColumn(column) || column >= bind.names.size()) {
		return std::nullopt;
	}
	auto &type = bind.types[column];
	auto name = pgutil::WriteIdentifier(bind.names[column]);
	switch (type.info) {
	case PgTypeAnnotation::STANDARD:
		break;
	case PgTypeAnnotation::FIXED_LENGTH_CHAR:
	case PgTypeAnnotation::JSONB:
	case PgTypeAnnotation::CAST_TO_VARCHAR:
		// compared as the text DuckDB reads
		return PushableColumn {name + "::TEXT", LogicalTypeId::VARCHAR, true};
	default:
		return std::nullopt;
	}
	switch (type.id) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::UUID:
		return PushableColumn {name, type.id, false};
	case LogicalTypeId::VARCHAR: {
		auto type_name = column < bind.pg_type_names.size() ? bind.pg_type_names[column] : std::string();
		if (!type_name.empty() && type_name != "text" && type_name != "character varying" &&
		    !pgutil::StartsWith(type_name, "character varying(")) {
			// e.g. JSON, which has no comparison, or CITEXT, which ignores the case
			return PushableColumn {name + "::TEXT", LogicalTypeId::VARCHAR, true};
		}
		return PushableColumn {name, LogicalTypeId::VARCHAR, true};
	}
	default:
		return std::nullopt;
	}
}

bool IsIntegral(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
		return true;
	default:
		return false;
	}
}

std::optional<std::string> PushableConstant(const Expression &expr, const PushableColumn &column) {
	if (expr.GetType() != ExpressionType::VALUE_CONSTANT) {
		return std::nullopt;
	}
	auto value = expr.GetConstantValue();
	if (value.IsNull()) {
		return std::nullopt;
	}
	auto id = value.GetLogicalType().GetTypeId();
	switch (column.id) {
	case LogicalTypeId::BOOLEAN:
		if (id != LogicalTypeId::BOOLEAN) {
			return std::nullopt;
		}
		return std::string(value.Get<bool>() ? "true" : "false");
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UINTEGER:
		if (!IsIntegral(id)) {
			return std::nullopt;
		}
		return value.ToText();
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		if (id != LogicalTypeId::FLOAT && id != LogicalTypeId::DOUBLE) {
			return std::nullopt;
		}
		auto number = value.Get<double>();
		if (std::isnan(number)) {
			// Postgres orders NaN above every other value and equal to itself, as DuckDB does
			return std::string("'NaN'::DOUBLE PRECISION");
		}
		if (std::isinf(number)) {
			return std::string(number > 0 ? "'Infinity'::DOUBLE PRECISION" : "'-Infinity'::DOUBLE PRECISION");
		}
		if (number == 0 && std::signbit(number)) {
			return std::nullopt;
		}
		// the exact value, which Postgres compares as DOUBLE PRECISION like DuckDB compares the FLOAT
		char buffer[64];
		snprintf(buffer, sizeof(buffer), "%.17g", number);
		return std::string(buffer) + "::DOUBLE PRECISION";
	}
	case LogicalTypeId::DECIMAL:
		if (id != LogicalTypeId::DECIMAL && !IsIntegral(id)) {
			return std::nullopt;
		}
		return value.ToText();
	case LogicalTypeId::DATE:
		if (id != LogicalTypeId::DATE) {
			return std::nullopt;
		}
		return pgutil::WriteLiteral(value.ToText()) + "::DATE";
	case LogicalTypeId::TIMESTAMP:
		if (id != LogicalTypeId::TIMESTAMP) {
			return std::nullopt;
		}
		return pgutil::WriteLiteral(value.ToText()) + "::TIMESTAMP";
	case LogicalTypeId::UUID:
		if (id != LogicalTypeId::UUID) {
			return std::nullopt;
		}
		return pgutil::WriteLiteral(value.ToText()) + "::UUID";
	case LogicalTypeId::VARCHAR: {
		if (id != LogicalTypeId::VARCHAR) {
			return std::nullopt;
		}
		auto text = std::string(value.Get<varchar_t>().view());
		if (text.find('\0') != std::string::npos) {
			return std::nullopt;
		}
		return pgutil::WriteLiteral(text);
	}
	default:
		return std::nullopt;
	}
}

const char *ComparisonOperator(ExpressionType type, bool flip) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		return "=";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "<>";
	case ExpressionType::COMPARE_LESSTHAN:
		return flip ? ">" : "<";
	case ExpressionType::COMPARE_GREATERTHAN:
		return flip ? "<" : ">";
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return flip ? ">=" : "<=";
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return flip ? "<=" : ">=";
	case ExpressionType::COMPARE_DISTINCT_FROM:
		return "IS DISTINCT FROM";
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		return "IS NOT DISTINCT FROM";
	default:
		return nullptr;
	}
}

//! A string column compared by order: in the byte order DuckDB compares strings in
std::string OrderedColumn(const PushableColumn &column) {
	return column.is_text ? column.sql + " COLLATE \"C\"" : column.sql;
}

std::optional<std::string> TransformFilter(FilterContext &filter, const Expression &expr) {
	auto type = expr.GetType();
	switch (type) {
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR: {
		std::string result;
		for (idx_t i = 0; i < expr.GetChildCount(); i++) {
			auto child = TransformFilter(filter, expr.GetChild(i));
			if (!child) {
				return std::nullopt;
			}
			result += (i == 0 ? "(" : (type == ExpressionType::CONJUNCTION_AND ? " AND " : " OR ")) + *child;
		}
		return result + ")";
	}
	case ExpressionType::OPERATOR_IS_NULL:
	case ExpressionType::OPERATOR_IS_NOT_NULL: {
		auto column = GetPushableColumn(filter, expr.GetChild(0));
		if (!column) {
			return std::nullopt;
		}
		return "(" + column->sql + (type == ExpressionType::OPERATOR_IS_NULL ? " IS NULL)" : " IS NOT NULL)");
	}
	case ExpressionType::COMPARE_IN:
	case ExpressionType::COMPARE_NOT_IN: {
		auto column = GetPushableColumn(filter, expr.GetChild(0));
		if (!column) {
			return std::nullopt;
		}
		std::string list;
		for (idx_t i = 1; i < expr.GetChildCount(); i++) {
			auto constant = PushableConstant(expr.GetChild(i), *column);
			if (!constant) {
				return std::nullopt;
			}
			list += (i == 1 ? "" : ", ") + *constant;
		}
		return "(" + column->sql + (type == ExpressionType::COMPARE_IN ? " IN (" : " NOT IN (") + list + "))";
	}
	case ExpressionType::COMPARE_BETWEEN: {
		auto column = GetPushableColumn(filter, expr.GetChild(0));
		if (!column) {
			return std::nullopt;
		}
		auto lower = PushableConstant(expr.GetChild(1), *column);
		auto upper = PushableConstant(expr.GetChild(2), *column);
		if (!lower || !upper) {
			return std::nullopt;
		}
		return "(" + OrderedColumn(*column) + " BETWEEN " + *lower + " AND " + *upper + ")";
	}
	case ExpressionType::OPERATOR_NOT: {
		auto child = TransformFilter(filter, expr.GetChild(0));
		if (!child) {
			return std::nullopt;
		}
		return "(NOT " + *child + ")";
	}
	default:
		break;
	}
	if (expr.GetChildCount() != 2) {
		return std::nullopt;
	}
	bool flip = false;
	auto column = GetPushableColumn(filter, expr.GetChild(0));
	auto constant_expr = expr.GetChild(1);
	if (!column) {
		column = GetPushableColumn(filter, expr.GetChild(1));
		constant_expr = expr.GetChild(0);
		flip = true;
	}
	auto op = ComparisonOperator(type, flip);
	if (!column || !op) {
		return std::nullopt;
	}
	auto constant = PushableConstant(constant_expr, *column);
	if (!constant) {
		return std::nullopt;
	}
	bool ordered = type != ExpressionType::COMPARE_EQUAL && type != ExpressionType::COMPARE_NOTEQUAL &&
	               type != ExpressionType::COMPARE_DISTINCT_FROM && type != ExpressionType::COMPARE_NOT_DISTINCT_FROM;
	return "(" + (ordered ? OrderedColumn(*column) : column->sql) + " " + op + " " + *constant + ")";
}

//! A filter as DuckDB shows the filters of a scan: a comparison of a column and a constant or a NULL test without
//! parentheses, any other expression as DuckDB prints it
std::string DisplayFilter(FilterContext &filter, const Expression &expr, bool top) {
	auto type = expr.GetType();
	auto child = [&](idx_t i) {
		return DisplayFilter(filter, expr.GetChild(i), false);
	};
	switch (type) {
	case ExpressionType::BOUND_COLUMN_REF: {
		auto column = filter.input.GetColumnIndex(expr.GetColumnIndex());
		auto &bind = filter.bind;
		if (IsTableOidColumn(bind, column)) {
			return "tableoid";
		}
		if (column < bind.display_names.size()) {
			return bind.display_names[column];
		}
		if (column < bind.names.size()) {
			return bind.names[column];
		}
		return "#" + std::to_string(column);
	}
	case ExpressionType::VALUE_CONSTANT:
		return expr.GetConstantValue().ToSQLString();
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR: {
		std::string result = "(" + child(0);
		for (idx_t i = 1; i < expr.GetChildCount(); i++) {
			result += (type == ExpressionType::CONJUNCTION_AND ? " AND " : " OR ") + child(i);
		}
		return result + ")";
	}
	case ExpressionType::OPERATOR_IS_NULL:
	case ExpressionType::OPERATOR_IS_NOT_NULL: {
		auto text = child(0) + (type == ExpressionType::OPERATOR_IS_NULL ? " IS NULL" : " IS NOT NULL");
		return top ? text : "(" + text + ")";
	}
	case ExpressionType::OPERATOR_NOT:
		return "(NOT " + child(0) + ")";
	case ExpressionType::COMPARE_IN:
	case ExpressionType::COMPARE_NOT_IN: {
		std::string list;
		for (idx_t i = 1; i < expr.GetChildCount(); i++) {
			list += (i == 1 ? "" : ", ") + child(i);
		}
		return "(" + child(0) + (type == ExpressionType::COMPARE_IN ? " IN (" : " NOT IN (") + list + "))";
	}
	case ExpressionType::COMPARE_BETWEEN:
		return "(" + child(0) + " BETWEEN " + child(1) + " AND " + child(2) + ")";
	case ExpressionType::OPERATOR_CAST:
		return "CAST(" + child(0) + " AS " + expr.GetReturnType().ToText() + ")";
	default:
		break;
	}
	const char *op = nullptr;
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		op = "=";
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
		op = "!=";
		break;
	case ExpressionType::COMPARE_LESSTHAN:
		op = "<";
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
		op = ">";
		break;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		op = "<=";
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		op = ">=";
		break;
	case ExpressionType::COMPARE_DISTINCT_FROM:
		op = "IS DISTINCT FROM";
		break;
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		op = "IS NOT DISTINCT FROM";
		break;
	default:
		break;
	}
	if (op && expr.GetChildCount() == 2) {
		auto text = child(0) + " " + op + " " + child(1);
		return top ? text : "(" + text + ")";
	}
	std::string args;
	for (idx_t i = 0; i < expr.GetChildCount(); i++) {
		args += (i == 0 ? "" : ", ") + child(i);
	}
	return (type == ExpressionType::BOUND_FUNCTION ? expr.GetFunctionName() : std::string("?")) + "(" + args + ")";
}

} // namespace

//! Whether the pushed condition is exactly the predicate: the bounds of a BETWEEN can be exclusive, which the API does
//! not tell, so it is pushed as an inclusive BETWEEN and DuckDB applies the predicate again
bool IsExactlyPushed(const Expression &expr) {
	if (expr.GetType() == ExpressionType::COMPARE_BETWEEN) {
		return false;
	}
	for (idx_t c = 0; c < expr.GetChildCount(); c++) {
		if (!IsExactlyPushed(expr.GetChild(c))) {
			return false;
		}
	}
	return true;
}

void PostgresScanFilterPushdown(TableFunction::FilterPushdownInput &input) {
	auto &bind = input.GetBindData<PgScanBindData>();
	if (bind.table_name.empty() || !BooleanSetting(input.GetContext(), "pg_enable_filter_pushdown", true)) {
		return;
	}
	FilterContext filter {bind, input};
	auto add_condition = [&](std::string condition) {
		for (auto &existing : bind.conditions) {
			if (existing == condition) {
				return;
			}
		}
		bind.conditions.push_back(std::move(condition));
	};
	auto add_display = [&](std::string text) {
		for (auto &existing : bind.display_filters) {
			if (existing == text) {
				return;
			}
		}
		bind.display_filters.push_back(std::move(text));
	};
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto expr = input.GetFilter(i);
		// a part of a conjunction narrows the rows as well, the predicate is accepted when every part is pushed
		bool complete = true;
		if (expr.GetType() == ExpressionType::CONJUNCTION_AND) {
			for (idx_t c = 0; c < expr.GetChildCount(); c++) {
				auto condition = TransformFilter(filter, expr.GetChild(c));
				if (condition) {
					add_condition(std::move(*condition));
				} else {
					complete = false;
				}
			}
		} else {
			auto condition = TransformFilter(filter, expr);
			if (condition) {
				add_condition(std::move(*condition));
			} else {
				complete = false;
			}
		}
		if (complete && IsExactlyPushed(expr)) {
			input.Accept(i);
			// EXPLAIN shows the accepted filters as DuckDB shows the filters of its own scans
			if (expr.GetType() == ExpressionType::CONJUNCTION_AND) {
				for (idx_t c = 0; c < expr.GetChildCount(); c++) {
					add_display(DisplayFilter(filter, expr.GetChild(c), true));
				}
			} else {
				add_display(DisplayFilter(filter, expr, true));
			}
		}
	}
}

} // namespace postgres_scanner
