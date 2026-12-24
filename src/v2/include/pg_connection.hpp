//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_connection.hpp
//
// A libpq connection: queries, result streams and COPY in both directions.
// Every wait for the server can be interrupted through the context of the
// query, which cancels the command that runs on the server.
//===----------------------------------------------------------------------===//

#pragma once

#include "pg_common.hpp"

#include <libpq-fe.h>

#include <atomic>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace postgres_scanner {

enum class PostgresInstanceType { UNKNOWN, POSTGRES, AURORA, REDSHIFT };

struct PostgresVersion {
	int64_t major_v = 0;
	int64_t minor_v = 0;
	int64_t patch_v = 0;
	PostgresInstanceType type_v = PostgresInstanceType::POSTGRES;

	bool AtLeast(int64_t major, int64_t minor = 0) const {
		return major_v > major || (major_v == major && minor_v >= minor);
	}
	static PostgresVersion Parse(const std::string &version_text);
};

class PGResult {
public:
	explicit PGResult(PGresult *res) : res(res) {
	}
	~PGResult() {
		if (res) {
			PQclear(res);
		}
	}
	PGResult(const PGResult &) = delete;
	PGResult &operator=(const PGResult &) = delete;

	idx_t Count() const {
		return static_cast<idx_t>(PQntuples(res));
	}
	idx_t ColumnCount() const {
		return static_cast<idx_t>(PQnfields(res));
	}
	bool IsNull(idx_t row, idx_t col) const {
		return PQgetisnull(res, static_cast<int>(row), static_cast<int>(col));
	}
	std::string GetString(idx_t row, idx_t col) const {
		return std::string(PQgetvalue(res, static_cast<int>(row), static_cast<int>(col)),
		                   static_cast<size_t>(PQgetlength(res, static_cast<int>(row), static_cast<int>(col))));
	}
	std::string_view GetView(idx_t row, idx_t col) const {
		return std::string_view(PQgetvalue(res, static_cast<int>(row), static_cast<int>(col)),
		                        static_cast<size_t>(PQgetlength(res, static_cast<int>(row), static_cast<int>(col))));
	}
	int64_t GetInt64(idx_t row, idx_t col) const;
	bool GetBool(idx_t row, idx_t col) const;
	int64_t AffectedRows() const;

	PGresult *res;
};

//! The parameters of a query, as the original passes them: integers and floats in the binary format, strings as text
struct PgQueryParams {
	//! The type of each parameter, as Postgres described it
	std::vector<Oid> types;
	std::vector<std::string> values;
	std::vector<bool> is_null;
	std::vector<int> formats;

	bool Empty() const {
		return types.empty();
	}
	int Count() const {
		return static_cast<int>(types.size());
	}
};

class PGConnection;

//! A statement prepared on a connection under a name, executed by the scan when it runs the same query on the same
//! session; it is closed when it has been executed or will not be
struct PgPreparedStatement {
	std::string name;
	std::string query;
	//! The connection and its session the statement was prepared on. The connection is only compared, never used
	const PGConnection *connection = nullptr;
	uint64_t session_id = 0;
	std::atomic<bool> closed {false};

	//! Whether the statement is still prepared on the session of the connection
	bool IsUsableOn(const PGConnection &other) const;
	//! A name that is unique in the process
	static std::string GenerateName();
};

//! A statement that is parsed and described, see PGConnection::PrepareAndDescribe
struct PgDescribeCommand {
	PgDescribeCommand(std::string name_p, std::string sql_p) : name(std::move(name_p)), sql(std::move(sql_p)) {
	}

	//! Empty for the unnamed statement
	std::string name;
	std::string sql;
	std::unique_ptr<PGResult> prepare_result;
	std::unique_ptr<PGResult> describe_result;
};

class PGConnection {
public:
	//! Connects to the server, the error names the attach path (the connection string can hold a password)
	static std::unique_ptr<PGConnection> Open(const std::string &dsn, const std::string &attach_path);
	~PGConnection();
	PGConnection(const PGConnection &) = delete;
	PGConnection &operator=(const PGConnection &) = delete;

	bool IsOpen() const {
		return connection != nullptr;
	}
	PGconn *GetConn();
	//! Counts the errors of the connection that say a table or a column does not exist (sqlstate 42P01, 42703)
	void SetStaleCatalogErrors(std::shared_ptr<std::atomic<uint64_t>> counter) {
		stale_catalog_errors = std::move(counter);
	}
	//! Counts an error that a stale catalog cache has caused, e.g. a column whose type was changed
	void CountStaleCatalogError() {
		if (stale_catalog_errors) {
			++*stale_catalog_errors;
		}
	}
	//! While set, the errors of Postgres that say an operator or a cast cannot be applied (the type of a column has
	//! probably changed) are counted as errors a stale catalog cache can cause, see TypeErrorScope
	void SetCountTypeErrors(bool value) {
		count_type_errors = value;
	}

	//! Runs a query (or several), throws on an error
	std::unique_ptr<PGResult> Query(Context *context, const std::string &query);
	//! Runs a query, nothing on an error (with its message in error if given)
	std::unique_ptr<PGResult> TryQuery(Context *context, const std::string &query, std::string *error = nullptr,
	                                   std::string *sqlstate = nullptr);
	void Execute(Context *context, const std::string &query) {
		Query(context, query);
	}
	//! Runs a query that is not cancelled when the query of the context is interrupted (COMMIT, ROLLBACK)
	std::unique_ptr<PGResult> QueryNoInterrupt(Context *context, const std::string &query);
	//! Runs several statements, the results of those that return rows
	std::vector<std::unique_ptr<PGResult>> ExecuteQueries(Context *context, const std::string &queries);
	//! Runs a query with parameters, the result in the given format (0 text, 1 binary)
	std::unique_ptr<PGResult> QueryParams(Context *context, const std::string &query, const PgQueryParams &params,
	                                      int result_format);

	//! Prepares a query, as the unnamed statement when the name is empty, and describes its parameters and result
	//! columns. A named statement that was prepared is closed again when the description fails
	std::unique_ptr<PGResult> Describe(Context *context, const std::string &query,
	                                   const std::string &statement_name = std::string());
	//! Parses and describes the statements. They are sent behind a single Sync, in libpq pipeline mode: one round trip,
	//! where Describe takes two for every statement. When the connection cannot enter pipeline mode they are sent one
	//! by one. The results are stored in the commands (NULL or an error when a statement has failed, the ones after it
	//! are not executed), the connection has left pipeline mode.
	void PrepareAndDescribe(Context *context, std::vector<PgDescribeCommand> &commands);
	//! Throws the error of a result that the caller owns (it is not cleared), counting the errors a stale catalog
	//! cache can cause
	[[noreturn]] void ThrowOwnedResultError(PGresult *result, ErrorCode code, const std::string &prefix);
	//! Closes a named statement prepared on this connection. The rest of a result that is not read is discarded first
	void ClosePrepared(const std::string &statement_name);
	//! Changes when the prepared statements of the session are dropped (DISCARD ALL, a reconnect)
	uint64_t GetSessionId() const {
		return session_id;
	}

	//! Sends a query whose rows are read in chunks with NextChunk: the text of the query with its parameters (if any),
	//! or the prepared statement of the same query
	void BeginStream(Context *context, const std::string &query, int result_format,
	                 const PgQueryParams *params = nullptr, const PgPreparedStatement *statement = nullptr);
	//! The next chunk of rows of the stream, nothing at its end
	std::unique_ptr<PGResult> NextChunk(Context *context);

	//! COPY ... TO STDOUT: begins the copy, its data is read with ReadCopyData
	void BeginCopyFrom(Context *context, const std::string &query);
	//! The next row of the COPY (freed with PQfreemem), false at its end
	bool ReadCopyData(Context *context, char *&buffer, int &length);

	//! COPY ... FROM STDIN
	void BeginCopyTo(Context *context, const std::string &query);
	void CopyData(Context *context, const char *data, idx_t size);
	//! Ends the COPY, the number of rows it wrote
	int64_t FinishCopy(Context *context);

	//! Cancels the command that runs on the connection (e.g. a scan that was not read to the end) and discards its
	//! results
	void CancelActiveCommand();
	//! Whether a scan of the transaction was cancelled, the transaction cannot commit then
	bool ResetStreamCancelled();

	//! The checks and the reset of the connection pool
	bool PingServer(const std::string &health_check_query);
	bool IsAliveNoRoundTrip();
	void Reset(const std::string &health_check_query);

	PostgresVersion GetPostgresVersion(Context *context);
	//! The text of an error of a result (or of the connection)
	static std::string GetErrorMessage(PGresult *result, PGconn *conn);

private:
	explicit PGConnection(PGconn *conn) : connection(conn), session_id(NextSessionId()) {
	}
	static uint64_t NextSessionId();

	struct WaitState {
		explicit WaitState(Context *context) : context(context) {
		}
		Context *context;
		bool cancelled = false;
		pg_usec_time_t cancel_deadline = 0;
		//! The interrupt that cancelled the command, rethrown once the command has stopped
		std::exception_ptr interrupt;
	};

	void CloseInternal();
	[[noreturn]] void ThrowInterrupted(Context *context);
	[[noreturn]] void ThrowInterrupted(WaitState &state);
	bool HasActiveCommand();
	bool RequestCancel(WaitState &state);
	bool CheckWait(WaitState &state);
	bool WaitStep(WaitState &state, bool for_write = false);
	bool WaitForResult(WaitState &state);
	PGresult *GetResult(Context *context);
	PGresult *GetLastResult(Context *context);
	void DiscardResults(WaitState &state);
	void PrepareForCommand(Context *context);
	//! Returns false, having sent nothing, if the connection cannot enter pipeline mode
	bool PipelinePrepareAndDescribe(Context *context, std::vector<PgDescribeCommand> &commands);
	PGresult *PQExecute(Context *context, const std::string &query, bool interruptible = true);
	void FlushOutput(Context *context);
	[[noreturn]] void ThrowCopyError(Context *context);
	[[noreturn]] void ThrowResultError(PGresult *result, const std::string &prefix);
	//! GetErrorMessage, counting the errors that a stale catalog cache can cause
	std::string ErrorMessage(PGresult *result);

private:
	std::shared_ptr<std::atomic<uint64_t>> stale_catalog_errors;
	std::atomic<bool> count_type_errors {false};
	std::mutex connection_lock;
	PGconn *connection = nullptr;
	bool stream_active = false;
	bool stream_cancelled = false;
	std::atomic<uint64_t> session_id;
};

//! Counts the type errors of the queries of a table that run on the connection while the scope exists
class TypeErrorScope {
public:
	explicit TypeErrorScope(PGConnection &connection) : connection(connection) {
		connection.SetCountTypeErrors(true);
	}
	~TypeErrorScope() {
		connection.SetCountTypeErrors(false);
	}
	TypeErrorScope(const TypeErrorScope &) = delete;
	TypeErrorScope &operator=(const TypeErrorScope &) = delete;

private:
	PGConnection &connection;
};

} // namespace postgres_scanner
