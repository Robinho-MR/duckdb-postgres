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

#include <exception>
#include <memory>
#include <atomic>
#include <mutex>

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
	//! Runs a query with parameters in the text format, the result in the given format (0 text, 1 binary)
	std::unique_ptr<PGResult> QueryParams(Context *context, const std::string &query,
	                                      const std::vector<std::optional<std::string>> &params, int result_format);

	//! Prepares the unnamed statement of a query and describes its parameters and result columns
	std::unique_ptr<PGResult> Describe(Context *context, const std::string &query);

	//! Sends a query whose rows are read in chunks with NextChunk
	void BeginStream(Context *context, const std::string &query, int result_format);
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
	explicit PGConnection(PGconn *conn) : connection(conn) {
	}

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
	PGresult *PQExecute(Context *context, const std::string &query, bool interruptible = true);
	void FlushOutput(Context *context);
	[[noreturn]] void ThrowCopyError(Context *context);
	[[noreturn]] void ThrowResultError(PGresult *result, const std::string &prefix);
	//! GetErrorMessage, counting the errors that a stale catalog cache can cause
	std::string ErrorMessage(PGresult *result);

private:
	std::shared_ptr<std::atomic<uint64_t>> stale_catalog_errors;
	std::mutex connection_lock;
	PGconn *connection = nullptr;
	bool stream_active = false;
	bool stream_cancelled = false;
};

} // namespace postgres_scanner
