#include "pg_connection.hpp"

#include <map>

#include <openssl/ssl.h>

#include <chrono>
#include <cstdio>
#include <cstring>

namespace postgres_scanner {

//! How long a wait for the server lasts before the interrupt of the query is checked again
static constexpr pg_usec_time_t WAIT_INTERVAL_MICROS = 100 * 1000;
//! How long it can take to send a cancel request and to get the response of the server to it before the connection
//! is closed
static constexpr pg_usec_time_t CANCEL_TIMEOUT_MICROS = 5 * 1000 * 1000;
//! How many rows of COPY data are discarded between the checks of the interrupt of the query
static constexpr idx_t DISCARD_CHECK_INTERVAL_ROWS = 1024;
//! The rows a chunk of a streamed result holds
static constexpr int STREAM_CHUNK_ROWS = 2048;

static std::mutex &LibpqInitLock() {
	static NoDestructor<std::mutex> lock;
	return *lock;
}
static bool libpq_connect_succeeded = false;

//===--------------------------------------------------------------------===//
// PostgresVersion / PGResult
//===--------------------------------------------------------------------===//
PostgresVersion PostgresVersion::Parse(const std::string &version_str) {
	PostgresVersion result;
	idx_t pos = 0;
	if (!pgutil::Contains(version_str, "PostgreSQL")) {
		result.type_v = PostgresInstanceType::UNKNOWN;
	}
	while (pos < version_str.size() && !std::isdigit(static_cast<unsigned char>(version_str[pos]))) {
		pos++;
	}
	for (idx_t version_idx = 0; version_idx < 3; version_idx++) {
		idx_t digit_start = pos;
		while (pos < version_str.size() && std::isdigit(static_cast<unsigned char>(version_str[pos]))) {
			pos++;
		}
		if (digit_start == pos) {
			break;
		}
		auto digit = std::strtoll(version_str.substr(digit_start, pos - digit_start).c_str(), nullptr, 10);
		if (version_idx == 0) {
			result.major_v = digit;
		} else if (version_idx == 1) {
			result.minor_v = digit;
		} else {
			result.patch_v = digit;
		}
		if (pos >= version_str.size() || version_str[pos] != '.') {
			break;
		}
		pos++;
	}
	return result;
}

int64_t PGResult::GetInt64(idx_t row, idx_t col) const {
	return std::strtoll(PQgetvalue(res, static_cast<int>(row), static_cast<int>(col)), nullptr, 10);
}

bool PGResult::GetBool(idx_t row, idx_t col) const {
	auto value = GetView(row, col);
	return value == "t" || value == "true" || value == "1";
}

int64_t PGResult::AffectedRows() const {
	auto tuples = PQcmdTuples(res);
	if (!tuples || !*tuples) {
		return -1;
	}
	return std::strtoll(tuples, nullptr, 10);
}

//===--------------------------------------------------------------------===//
// Connecting
//===--------------------------------------------------------------------===//
static void PGNoticeProcessor(void *, const char *) {
}

static PGconn *ConnectInternal(const std::string &dsn, const std::string &attach_path, bool throw_on_failure) {
	PGconn *conn = PQconnectdb(dsn.c_str());
	if (PQstatus(conn) == CONNECTION_BAD) {
		if (!throw_on_failure) {
			return conn;
		}
		auto msg_cstr = PQerrorMessage(conn);
		std::string msg = msg_cstr ? msg_cstr : "";
		PQfinish(conn);
		ThrowError(ErrorCode::IO, "Unable to connect to Postgres at \"" + attach_path + "\": " + msg);
	}
	PQsetNoticeProcessor(conn, PGNoticeProcessor, nullptr);
	return conn;
}

std::unique_ptr<PGConnection> PGConnection::Open(const std::string &dsn, const std::string &attach_path) {
	bool lock_needed;
	{
		std::lock_guard<std::mutex> guard(LibpqInitLock());
		lock_needed = !libpq_connect_succeeded;
	}
	if (lock_needed) {
		std::lock_guard<std::mutex> guard(LibpqInitLock());
		// observed sporadic OpenSSL failures on the first connection
		for (idx_t i = 0; i < 2; i++) {
			PGconn *conn = ConnectInternal(dsn, attach_path, i == 1);
			if (PQstatus(conn) == CONNECTION_BAD) {
				PQfinish(conn);
				continue;
			}
			libpq_connect_succeeded = true;
			return std::unique_ptr<PGConnection>(new PGConnection(conn));
		}
	}
	return std::unique_ptr<PGConnection>(new PGConnection(ConnectInternal(dsn, attach_path, true)));
}

PGConnection::~PGConnection() {
	std::lock_guard<std::mutex> guard(connection_lock);
	CloseInternal();
}

PGconn *PGConnection::GetConn() {
	if (!connection) {
		ThrowError(ErrorCode::CONNECTION, "The connection to Postgres was closed");
	}
	return connection;
}

void PGConnection::CloseInternal() {
	if (!connection) {
		return;
	}
	PQfinish(connection);
	connection = nullptr;
	stream_active = false;
}

std::string PGConnection::GetErrorMessage(PGresult *result, PGconn *conn) {
	auto primary = result ? PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY) : nullptr;
	if (!primary) {
		if (result) {
			return PQresultErrorMessage(result);
		}
		return conn ? PQerrorMessage(conn) : "";
	}
	auto severity = PQresultErrorField(result, PG_DIAG_SEVERITY);
	std::string message = std::string(severity ? severity : "ERROR") + ":  " + primary + "\n";
	auto detail = PQresultErrorField(result, PG_DIAG_MESSAGE_DETAIL);
	if (detail) {
		message += "DETAIL:  " + std::string(detail) + "\n";
	}
	auto hint = PQresultErrorField(result, PG_DIAG_MESSAGE_HINT);
	if (hint) {
		message += "HINT:  " + std::string(hint) + "\n";
	}
	return message;
}

//! The extra info of the error: the SQLSTATE tells errors apart in any language of the server. Absent if the server
//! sent none, e.g. for connection-level or client-generated errors
static std::map<std::string, std::string> ErrorInfo(PGresult *result) {
	std::map<std::string, std::string> info;
	auto state = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : nullptr;
	if (state) {
		info["sqlstate"] = state;
	}
	return info;
}

std::string PGConnection::ErrorMessage(PGresult *result) {
	auto state = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : nullptr;
	if (state && stale_catalog_errors) {
		std::string sqlstate(state);
		// undefined_function (an operator), datatype_mismatch, cannot_coerce, invalid_text_representation
		bool type_error = sqlstate == "42883" || sqlstate == "42804" || sqlstate == "42846" || sqlstate == "22P02";
		if (sqlstate == "42P01" || sqlstate == "42703" || (count_type_errors && type_error)) {
			++*stale_catalog_errors;
		}
	}
	return GetErrorMessage(result, connection);
}

void PGConnection::ThrowResultError(PGresult *result, const std::string &prefix) {
	auto message = prefix + ErrorMessage(result);
	auto info = ErrorInfo(result);
	if (result) {
		PQclear(result);
	}
	ThrowError(ErrorCode::INVALID, message, info);
}

void PGConnection::ThrowOwnedResultError(PGresult *result, ErrorCode code, const std::string &prefix) {
	ThrowError(code, prefix + ErrorMessage(result), ErrorInfo(result));
}

static int64_t CurrentTimeMillis() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

static void LogQuery(Context *context, const std::string &query, int64_t start_time) {
	if (!context) {
		return;
	}
	try {
		auto &factory = context->GetFactory();
		std::vector<std::pair<std::string, Value>> fields;
		fields.emplace_back("query", Value::Create(factory, varchar_t(query)));
		fields.emplace_back("duration_ms", Value::Create(factory, int64_t(CurrentTimeMillis() - start_time)));
		auto message = Value::CreateStruct(factory, fields);
		context->Log(LogLevel::LOG_DEBUG, message.ToText(), POSTGRES_QUERY_LOG_TYPE);
	} catch (...) {
		// logging never fails the query
	}
}

static void PrintQuery(const std::string &query) {
	if (DebugPrintQueries()) {
		fprintf(stdout, "%s\n", query.c_str());
		fflush(stdout);
	}
}

//===--------------------------------------------------------------------===//
// Waiting for the server, interrupts
//===--------------------------------------------------------------------===//
static bool IsInterrupted(Context *context, std::exception_ptr *interrupt = nullptr) {
	if (!context) {
		return false;
	}
	try {
		context->InterruptCheck();
	} catch (...) {
		if (interrupt) {
			*interrupt = std::current_exception();
		}
		return true;
	}
	return false;
}

//! Whether the TLS layer holds data that was read from the socket and was not passed to libpq yet
static bool TransportHasPendingData(PGconn *conn) {
	auto ssl = static_cast<SSL *>(PQsslStruct(conn, "OpenSSL"));
	return ssl && SSL_pending(ssl) > 0;
}

enum class CancelRequestResult { SENT, FAILED, TIMED_OUT };

static CancelRequestResult SendCancelRequestNonBlocking(PGconn *conn, pg_usec_time_t deadline) {
	PGcancelConn *cancel_conn = PQcancelCreate(conn);
	if (!cancel_conn) {
		return CancelRequestResult::FAILED;
	}
	auto result = CancelRequestResult::FAILED;
	if (PQcancelStart(cancel_conn)) {
		auto polling_status = PGRES_POLLING_WRITING;
		while (true) {
			auto now = PQgetCurrentTimeUSec();
			if (now > deadline) {
				result = CancelRequestResult::TIMED_OUT;
				break;
			}
			auto wait_until = deadline < now + WAIT_INTERVAL_MICROS ? deadline : now + WAIT_INTERVAL_MICROS;
			PQsocketPoll(PQcancelSocket(cancel_conn), polling_status == PGRES_POLLING_READING,
			             polling_status == PGRES_POLLING_WRITING, wait_until);
			polling_status = PQcancelPoll(cancel_conn);
			if (polling_status == PGRES_POLLING_OK) {
				result = CancelRequestResult::SENT;
				break;
			}
			if (polling_status == PGRES_POLLING_FAILED) {
				break;
			}
		}
	}
	PQcancelFinish(cancel_conn);
	return result;
}

static bool SendCancelRequest(PGconn *conn, pg_usec_time_t deadline) {
	switch (SendCancelRequestNonBlocking(conn, deadline)) {
	case CancelRequestResult::SENT:
		return true;
	case CancelRequestResult::TIMED_OUT:
		return false;
	default:
		break;
	}
	PGcancel *cancel = PQgetCancel(conn);
	if (!cancel) {
		return false;
	}
	char error_buffer[256];
	bool sent = PQcancel(cancel, error_buffer, sizeof(error_buffer));
	PQfreeCancel(cancel);
	return sent;
}

void PGConnection::ThrowInterrupted(WaitState &state) {
	if (state.interrupt) {
		std::rethrow_exception(state.interrupt);
	}
	ThrowInterrupted(state.context);
}

void PGConnection::ThrowInterrupted(Context *context) {
	if (context) {
		context->InterruptCheck();
	}
	ThrowError(ErrorCode::INTERRUPT, "Interrupted!");
}

bool PGConnection::HasActiveCommand() {
	return connection && PQtransactionStatus(connection) == PQTRANS_ACTIVE;
}

bool PGConnection::RequestCancel(WaitState &state) {
	state.cancelled = true;
	state.cancel_deadline = PQgetCurrentTimeUSec() + CANCEL_TIMEOUT_MICROS;
	if (!SendCancelRequest(connection, state.cancel_deadline)) {
		CloseInternal();
		return false;
	}
	return true;
}

bool PGConnection::CheckWait(WaitState &state) {
	if (!state.cancelled) {
		if (IsInterrupted(state.context, &state.interrupt)) {
			return RequestCancel(state);
		}
		return true;
	}
	if (PQgetCurrentTimeUSec() > state.cancel_deadline) {
		CloseInternal();
		return false;
	}
	return true;
}

bool PGConnection::WaitStep(WaitState &state, bool for_write) {
	if (!CheckWait(state)) {
		return false;
	}
	PGconn *conn = connection;
	if (for_write || !TransportHasPendingData(conn)) {
		PQsocketPoll(PQsocket(conn), 1, for_write ? 1 : 0, PQgetCurrentTimeUSec() + WAIT_INTERVAL_MICROS);
	}
	PQconsumeInput(conn);
	return true;
}

bool PGConnection::WaitForResult(WaitState &state) {
	while (connection && PQisBusy(connection)) {
		if (!WaitStep(state)) {
			return false;
		}
	}
	return connection != nullptr;
}

PGresult *PGConnection::GetResult(Context *context) {
	WaitState state(context);
	bool is_open = WaitForResult(state);
	if (state.cancelled) {
		if (is_open) {
			DiscardResults(state);
		}
		ThrowInterrupted(state);
	}
	return PQgetResult(GetConn());
}

PGresult *PGConnection::GetLastResult(Context *context) {
	PGresult *last_result = nullptr;
	try {
		while (true) {
			PGresult *result = GetResult(context);
			if (!result) {
				break;
			}
			PQclear(last_result);
			last_result = result;
			auto status = PQresultStatus(last_result);
			if (status == PGRES_COPY_IN || status == PGRES_COPY_OUT || status == PGRES_COPY_BOTH) {
				break;
			}
			if (PQstatus(GetConn()) == CONNECTION_BAD) {
				break;
			}
		}
	} catch (...) {
		PQclear(last_result);
		throw;
	}
	return last_result;
}

void PGConnection::DiscardResults(WaitState &state) {
	stream_active = false;
	while (connection) {
		PGconn *conn = connection;
		if (!CheckWait(state) || !WaitForResult(state)) {
			return;
		}
		PGresult *result = PQgetResult(conn);
		if (!result) {
			break;
		}
		auto status = PQresultStatus(result);
		PQclear(result);
		switch (status) {
		case PGRES_COPY_OUT: {
			idx_t rows = 0;
			while (true) {
				char *buffer = nullptr;
				int len = PQgetCopyData(conn, &buffer, 1);
				if (len > 0) {
					PQfreemem(buffer);
					if (++rows % DISCARD_CHECK_INTERVAL_ROWS == 0 && !CheckWait(state)) {
						return;
					}
					continue;
				}
				if (len == -1) {
					break;
				}
				if (len < 0 || PQstatus(conn) != CONNECTION_OK) {
					CloseInternal();
					return;
				}
				if (!WaitStep(state)) {
					return;
				}
			}
			break;
		}
		case PGRES_COPY_IN: {
			if (PQputCopyEnd(conn, "COPY terminated") < 0) {
				CloseInternal();
				return;
			}
			int flushed;
			while ((flushed = PQflush(conn)) > 0) {
				if (!WaitStep(state, true)) {
					return;
				}
			}
			if (flushed < 0) {
				CloseInternal();
				return;
			}
			break;
		}
		case PGRES_COPY_BOTH:
			CloseInternal();
			return;
		default:
			break;
		}
		if (PQstatus(conn) == CONNECTION_BAD) {
			break;
		}
	}
	if (connection && PQisnonblocking(connection) && PQsetnonblocking(connection, 0) != 0) {
		CloseInternal();
	}
}

void PGConnection::PrepareForCommand(Context *context) {
	PGconn *conn = GetConn();
	if (stream_active || HasActiveCommand()) {
		// the previous results were not read to the end: read them, without cancelling the command
		WaitState state(context);
		DiscardResults(state);
		if (state.cancelled) {
			ThrowInterrupted(state);
		}
		conn = GetConn();
	}
	stream_active = false;
	if (PQisnonblocking(conn)) {
		PQsetnonblocking(conn, 0);
	}
	if (PQtransactionStatus(conn) == PQTRANS_IDLE) {
		stream_cancelled = false;
	}
}

void PGConnection::CancelActiveCommand() {
	std::lock_guard<std::mutex> guard(connection_lock);
	if (stream_active || HasActiveCommand()) {
		bool had_stream = stream_active;
		stream_active = false;
		WaitState state(nullptr);
		if (RequestCancel(state)) {
			DiscardResults(state);
		}
		if (had_stream) {
			stream_cancelled = true;
		}
	}
}

bool PGConnection::PingServer(const std::string &health_check_query) {
	std::lock_guard<std::mutex> guard(connection_lock);
	if (!connection || PQstatus(connection) != CONNECTION_OK) {
		return false;
	}
	stream_active = false;
	if (health_check_query.empty()) {
		return true;
	}
	PGResult result(PQexec(connection, health_check_query.c_str()));
	return PQresultStatus(result.res) == PGRES_TUPLES_OK;
}

bool PGConnection::IsAliveNoRoundTrip() {
	std::lock_guard<std::mutex> guard(connection_lock);
	if (!connection || PQstatus(connection) != CONNECTION_OK) {
		return false;
	}
	// PQconsumeInput does not block, it fails (and sets CONNECTION_BAD) when it reads EOF from the server. Before
	// closing the connection the server sends an error message (e.g. on pg_terminate_backend): the call that reads it
	// succeeds and only the next one reads the EOF, so it is called a few times
	for (idx_t i = 0; i < 3; i++) {
		if (!PQconsumeInput(connection)) {
			return false;
		}
	}
	return PQstatus(connection) == CONNECTION_OK;
}

void PGConnection::Reset(const std::string &health_check_query) {
	{
		std::lock_guard<std::mutex> guard(connection_lock);
		if (!connection) {
			ThrowError(ErrorCode::INTERNAL, "Cannot reset a connection that is not open");
		}
		stream_cancelled = false;
		if (stream_active || HasActiveCommand()) {
			// the results of the command that was not read to the end are not needed, do not wait for all of them
			stream_active = false;
			WaitState state(nullptr);
			if (RequestCancel(state)) {
				DiscardResults(state);
			}
			if (!connection) {
				ThrowError(ErrorCode::IO, "Cannot reset a connection: the command that runs on it cannot be cancelled");
			}
		}
		if (PQisnonblocking(connection)) {
			PQsetnonblocking(connection, 0);
		}
		auto tx_status = PQtransactionStatus(connection);
		if (tx_status == PQTRANS_INTRANS || tx_status == PQTRANS_INERROR) {
			PGResult rollback(PQexec(connection, "ROLLBACK"));
		}
		// the prepared statements of the session are dropped
		session_id = NextSessionId();
		PGResult discard(PQexec(connection, "DISCARD ALL"));
		if (PQresultStatus(discard.res) == PGRES_COMMAND_OK) {
			return;
		}
		PQreset(connection);
	}
	if (!PingServer(health_check_query)) {
		ThrowError(ErrorCode::INTERNAL, "Connection reset failure");
	}
}

bool PGConnection::ResetStreamCancelled() {
	std::lock_guard<std::mutex> guard(connection_lock);
	bool result = stream_cancelled;
	stream_cancelled = false;
	return result;
}

//===--------------------------------------------------------------------===//
// Commands
//===--------------------------------------------------------------------===//
static bool ResultHasError(PGresult *result) {
	if (!result) {
		return true;
	}
	switch (PQresultStatus(result)) {
	case PGRES_COMMAND_OK:
	case PGRES_TUPLES_OK:
		return false;
	default:
		return true;
	}
}

PGresult *PGConnection::PQExecute(Context *context, const std::string &query, bool interruptible) {
	PrintQuery(query);
	Context *wait_context = interruptible ? context : nullptr;
	PrepareForCommand(wait_context);
	auto start_time = CurrentTimeMillis();
	int sent = PQsendQuery(GetConn(), query.c_str());
	PGresult *res;
	try {
		res = sent ? GetLastResult(wait_context) : nullptr;
	} catch (...) {
		LogQuery(context, query, start_time);
		throw;
	}
	LogQuery(context, query, start_time);
	return res;
}

std::unique_ptr<PGResult> PGConnection::TryQuery(Context *context, const std::string &query, std::string *error,
                                                 std::string *sqlstate) {
	std::lock_guard<std::mutex> guard(connection_lock);
	auto result = PQExecute(context, query);
	if (ResultHasError(result)) {
		if (error) {
			*error = "Failed to execute query: " + ErrorMessage(result);
		}
		if (sqlstate) {
			auto state = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : nullptr;
			*sqlstate = state ? state : "";
		}
		PQclear(result);
		return nullptr;
	}
	return std::make_unique<PGResult>(result);
}

std::unique_ptr<PGResult> PGConnection::Query(Context *context, const std::string &query) {
	std::string error;
	std::string sqlstate;
	auto result = TryQuery(context, query, &error, &sqlstate);
	if (!result) {
		std::map<std::string, std::string> info;
		if (!sqlstate.empty()) {
			info["sqlstate"] = sqlstate;
		}
		ThrowError(ErrorCode::INVALID, error, info);
	}
	return result;
}

std::unique_ptr<PGResult> PGConnection::QueryNoInterrupt(Context *context, const std::string &query) {
	std::lock_guard<std::mutex> guard(connection_lock);
	auto result = PQExecute(context, query, false);
	if (ResultHasError(result)) {
		ThrowResultError(result, "Failed to execute query: ");
	}
	return std::make_unique<PGResult>(result);
}

std::vector<std::unique_ptr<PGResult>> PGConnection::ExecuteQueries(Context *context, const std::string &queries) {
	PrintQuery(queries);
	auto start_time = CurrentTimeMillis();
	std::lock_guard<std::mutex> guard(connection_lock);
	PrepareForCommand(context);
	if (!PQsendQuery(GetConn(), queries.c_str())) {
		ThrowError(ErrorCode::INVALID, "Failed to execute query: " + std::string(PQerrorMessage(connection)));
	}
	std::vector<std::unique_ptr<PGResult>> results;
	std::string error_message;
	std::map<std::string, std::string> error_info;
	while (true) {
		PGresult *res;
		try {
			res = GetResult(context);
		} catch (...) {
			LogQuery(context, queries, start_time);
			throw;
		}
		if (!res) {
			break;
		}
		auto result = std::make_unique<PGResult>(res);
		if (ResultHasError(res)) {
			if (error_message.empty()) {
				error_message = "Failed to execute query: " + ErrorMessage(res);
				error_info = ErrorInfo(res);
			}
			continue;
		}
		if (PQresultStatus(res) != PGRES_TUPLES_OK) {
			continue;
		}
		results.push_back(std::move(result));
	}
	LogQuery(context, queries, start_time);
	if (!error_message.empty()) {
		ThrowError(ErrorCode::INVALID, error_message, error_info);
	}
	return results;
}

//! The arrays libpq takes the parameters of a query in
struct ParamArrays {
	explicit ParamArrays(const PgQueryParams &params) {
		for (idx_t i = 0; i < params.types.size(); i++) {
			bool null = params.is_null[i];
			values.push_back(null ? nullptr : params.values[i].data());
			lengths.push_back(null ? 0 : static_cast<int>(params.values[i].size()));
		}
	}
	std::vector<const char *> values;
	std::vector<int> lengths;
};

std::unique_ptr<PGResult> PGConnection::QueryParams(Context *context, const std::string &query,
                                                    const PgQueryParams &params, int result_format) {
	PrintQuery(query);
	auto start_time = CurrentTimeMillis();
	std::lock_guard<std::mutex> guard(connection_lock);
	PrepareForCommand(context);
	ParamArrays arrays(params);
	int sent = PQsendQueryParams(GetConn(), query.c_str(), params.Count(), params.types.data(), arrays.values.data(),
	                             arrays.lengths.data(), params.formats.data(), result_format);
	PGresult *result;
	try {
		result = sent ? GetLastResult(context) : nullptr;
	} catch (...) {
		LogQuery(context, query, start_time);
		throw;
	}
	LogQuery(context, query, start_time);
	if (ResultHasError(result)) {
		ThrowResultError(result, "Failed to execute query: ");
	}
	return std::make_unique<PGResult>(result);
}

std::unique_ptr<PGResult> PGConnection::Describe(Context *context, const std::string &query,
                                                 const std::string &statement_name) {
	PrintQuery("PREPARE " + (statement_name.empty() ? std::string("<unnamed>") : statement_name) + ": " + query);
	std::lock_guard<std::mutex> guard(connection_lock);
	PrepareForCommand(context);
	auto name = statement_name.c_str();
	// as in the original, only the execution of a query is logged, not its preparation
	PGresult *result;
	try {
		result = PQsendPrepare(GetConn(), name, query.c_str(), 0, nullptr) ? GetLastResult(context) : nullptr;
	} catch (...) {
		// interrupted: if the server prepared the statement before the cancel request arrived, nothing would close it.
		// Closing a statement that does not exist is not an error
		if (connection && !statement_name.empty()) {
			PGResult close_result(PQclosePrepared(connection, name));
		}
		throw;
	}
	if (!result || PQresultStatus(result) != PGRES_COMMAND_OK) {
		ThrowResultError(result, "Failed to prepare query: ");
	}
	PQclear(result);
	try {
		result = PQsendDescribePrepared(GetConn(), name) ? GetLastResult(context) : nullptr;
	} catch (...) {
		if (connection && !statement_name.empty()) {
			PGResult close_result(PQclosePrepared(connection, name));
		}
		throw;
	}
	if (!result || PQresultStatus(result) != PGRES_COMMAND_OK) {
		if (connection && !statement_name.empty()) {
			PGResult close_result(PQclosePrepared(connection, name));
		}
		ThrowResultError(result, "Failed to describe prepared statement: ");
	}
	return std::make_unique<PGResult>(result);
}

void PGConnection::PrepareAndDescribe(Context *context, std::vector<PgDescribeCommand> &commands) {
	for (auto &command : commands) {
		PrintQuery("PREPARE " + (command.name.empty() ? std::string("<unnamed>") : command.name) + ": " + command.sql);
	}
	if (PipelinePrepareAndDescribe(context, commands)) {
		return;
	}
	// one round trip for each Parse and each Describe. Unlike the pipeline, this holds the lock of the connection
	// for each request only, and closes a named statement itself when the wait for it is interrupted
	for (auto &command : commands) {
		auto name = command.name.c_str();
		{
			std::lock_guard<std::mutex> guard(connection_lock);
			PrepareForCommand(context);
			try {
				auto result =
				    PQsendPrepare(GetConn(), name, command.sql.c_str(), 0, nullptr) ? GetLastResult(context) : nullptr;
				command.prepare_result = std::make_unique<PGResult>(result);
			} catch (...) {
				if (connection && !command.name.empty()) {
					PGResult close_result(PQclosePrepared(connection, name));
				}
				throw;
			}
		}
		if (PQresultStatus(command.prepare_result->res) != PGRES_COMMAND_OK) {
			return;
		}
		std::lock_guard<std::mutex> guard(connection_lock);
		PrepareForCommand(context);
		try {
			auto result = PQsendDescribePrepared(GetConn(), name) ? GetLastResult(context) : nullptr;
			command.describe_result = std::make_unique<PGResult>(result);
		} catch (...) {
			if (connection && !command.name.empty()) {
				PGResult close_result(PQclosePrepared(connection, name));
			}
			throw;
		}
	}
}

bool PGConnection::PipelinePrepareAndDescribe(Context *context, std::vector<PgDescribeCommand> &commands) {
	std::lock_guard<std::mutex> guard(connection_lock);
	PrepareForCommand(context);
	PGconn *conn = GetConn();
	if (!PQenterPipelineMode(conn)) {
		return false;
	}

	for (auto &command : commands) {
		if (!PQsendPrepare(conn, command.name.c_str(), command.sql.c_str(), 0, nullptr) ||
		    !PQsendDescribePrepared(conn, command.name.c_str())) {
			break;
		}
	}

	// end with a Sync even if a command could not be queued, so the results can be read up to it and the pipeline
	// left. A missing result is reported as the error of the Parse or the Describe
	bool sent = PQpipelineSync(conn);
	// read up to the synchronization point: each command's results end with a NULL. If a Parse fails, the commands
	// after it report PGRES_PIPELINE_ABORTED. When the query of the context is interrupted, the cancel request is
	// sent and the results are still read up to the synchronization point (the Parse can wait for a lock)
	WaitState state(context);
	bool synced = false;
	idx_t result_index = 0;
	bool has_result = false;
	while (sent && WaitForResult(state) && PQstatus(conn) == CONNECTION_OK) {
		PGresult *res = PQgetResult(conn);
		if (!res) {
			if (!has_result) {
				// nothing left to read, do not wait for results that will not come
				break;
			}
			result_index++;
			has_result = false;
			continue;
		}
		auto result = std::make_unique<PGResult>(res);
		if (PQresultStatus(res) == PGRES_PIPELINE_SYNC) {
			synced = true;
			break;
		}
		has_result = true;
		if (result_index / 2 >= commands.size()) {
			continue;
		}
		// the Parse and the Describe of each statement
		auto &command = commands[result_index / 2];
		auto &target = result_index % 2 == 0 ? command.prepare_result : command.describe_result;
		if (!target) {
			target = std::move(result);
		}
	}

	if (!connection || !synced || !PQexitPipelineMode(conn) || state.cancelled) {
		// the results are incomplete and the connection is broken: report its error. A connection that is still in
		// pipeline mode fails every further query, so it is never used as if nothing happened, and the pool
		// resets it when it is returned
		for (auto &command : commands) {
			command.prepare_result.reset();
			command.describe_result.reset();
		}
	}
	if (state.cancelled) {
		if (connection && PQpipelineStatus(connection) == PQ_PIPELINE_OFF) {
			// a named statement that was prepared before the cancel request arrived is not closed by anyone else
			for (auto &command : commands) {
				if (!command.name.empty()) {
					PGResult close_result(PQclosePrepared(connection, command.name.c_str()));
				}
			}
		}
		ThrowInterrupted(state);
	}
	return true;
}

void PGConnection::ClosePrepared(const std::string &statement_name) {
	std::lock_guard<std::mutex> guard(connection_lock);
	// the rest of a result that was not read to the end is discarded, without cancelling its command
	PrepareForCommand(nullptr);
	PGconn *conn = GetConn();
	auto result = PQclosePrepared(conn, statement_name.c_str());
	if (!result || PQresultStatus(result) != PGRES_COMMAND_OK) {
		ThrowResultError(result, "Failed to close prepared statement \"" + statement_name + "\": ");
	}
	PQclear(result);
}

uint64_t PGConnection::NextSessionId() {
	static std::atomic<uint64_t> counter {1};
	return counter.fetch_add(1, std::memory_order_relaxed);
}

bool PgPreparedStatement::IsUsableOn(const PGConnection &other) const {
	return !closed && connection == &other && other.GetSessionId() == session_id;
}

std::string PgPreparedStatement::GenerateName() {
	// statement names only need to be unique within a Postgres session, a process-wide counter guarantees this
	static std::atomic<uint64_t> counter {0};
	return "duckdb_stmt_" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

//===--------------------------------------------------------------------===//
// Result streams
//===--------------------------------------------------------------------===//
void PGConnection::BeginStream(Context *context, const std::string &query, int result_format,
                               const PgQueryParams *params, const PgPreparedStatement *statement) {
	PrintQuery(query);
	auto start_time = CurrentTimeMillis();
	std::lock_guard<std::mutex> guard(connection_lock);
	PrepareForCommand(context);
	PGconn *conn = GetConn();
	int sent;
	std::string error_prefix = "Failed to execute query: ";
	PgQueryParams no_params;
	auto &query_params = params ? *params : no_params;
	ParamArrays arrays(query_params);
	if (statement) {
		sent = PQsendQueryPrepared(conn, statement->name.c_str(), query_params.Count(), arrays.values.data(),
		                           arrays.lengths.data(), query_params.formats.data(), result_format);
		error_prefix = "Failed to execute prepared statement \"" + statement->name + "\": ";
	} else if (result_format == 0 && query_params.Empty()) {
		sent = PQsendQuery(conn, query.c_str());
	} else {
		sent =
		    PQsendQueryParams(conn, query.c_str(), query_params.Count(), query_params.types.data(),
		                      arrays.values.data(), arrays.lengths.data(), query_params.formats.data(), result_format);
	}
	LogQuery(context, query, start_time);
	if (!sent) {
		ThrowError(ErrorCode::INVALID, error_prefix + std::string(PQerrorMessage(conn)));
	}
	if (!PQsetChunkedRowsMode(conn, STREAM_CHUNK_ROWS)) {
		std::string error = PQerrorMessage(conn);
		WaitState state(nullptr);
		DiscardResults(state);
		ThrowError(ErrorCode::INTERNAL, "Failed to read the Postgres query result in chunks: " + error);
	}
	stream_active = true;
}

std::unique_ptr<PGResult> PGConnection::NextChunk(Context *context) {
	std::lock_guard<std::mutex> guard(connection_lock);
	if (!stream_active) {
		return nullptr;
	}
	while (true) {
		PGresult *res;
		try {
			res = GetResult(context);
		} catch (...) {
			stream_active = false;
			throw;
		}
		if (!res) {
			stream_active = false;
			return nullptr;
		}
		auto status = PQresultStatus(res);
		if (status == PGRES_TUPLES_CHUNK || status == PGRES_TUPLES_OK) {
			auto result = std::make_unique<PGResult>(res);
			if (result->Count() > 0) {
				return result;
			}
			continue;
		}
		if (status == PGRES_COMMAND_OK) {
			PQclear(res);
			continue;
		}
		stream_active = false;
		auto message = "Failed to execute query: " + ErrorMessage(res);
		auto info = ErrorInfo(res);
		PQclear(res);
		WaitState state(context);
		DiscardResults(state);
		ThrowError(ErrorCode::INVALID, message, info);
	}
}

//===--------------------------------------------------------------------===//
// COPY ... TO STDOUT
//===--------------------------------------------------------------------===//
void PGConnection::BeginCopyFrom(Context *context, const std::string &query) {
	std::lock_guard<std::mutex> guard(connection_lock);
	auto result = PQExecute(context, query);
	if (!result || PQresultStatus(result) != PGRES_COPY_OUT) {
		ThrowResultError(result, "Failed to prepare COPY: ");
	}
	PQclear(result);
	stream_active = true;
}

bool PGConnection::ReadCopyData(Context *context, char *&buffer, int &length) {
	std::lock_guard<std::mutex> guard(connection_lock);
	if (!stream_active) {
		ThrowError(ErrorCode::IO, "Postgres COPY data was not read to the end: another command was run on the same "
		                          "connection while the data was being read");
	}
	PGconn *conn = GetConn();
	char *out_buffer = nullptr;
	int len;
	WaitState state(context);
	while ((len = PQgetCopyData(conn, &out_buffer, 1)) == 0) {
		if (PQstatus(conn) != CONNECTION_OK) {
			len = -2;
			break;
		}
		bool is_open = WaitStep(state);
		if (state.cancelled) {
			if (is_open) {
				DiscardResults(state);
			}
			ThrowInterrupted(state);
		}
	}
	if (len == -1) {
		stream_active = false;
		while (true) {
			auto final_result = GetResult(context);
			if (!final_result) {
				break;
			}
			if (PQresultStatus(final_result) != PGRES_COMMAND_OK) {
				auto message = "Failed to fetch header for COPY: " + ErrorMessage(final_result);
				auto info = ErrorInfo(final_result);
				PQclear(final_result);
				WaitState discard_state(context);
				DiscardResults(discard_state);
				ThrowError(ErrorCode::IO, message, info);
			}
			PQclear(final_result);
		}
		return false;
	}
	if (len < 0) {
		stream_active = false;
		ThrowError(ErrorCode::IO,
		           "Unable to read binary COPY data from Postgres: " + std::string(PQerrorMessage(conn)));
	}
	buffer = out_buffer;
	length = len;
	return true;
}

//===--------------------------------------------------------------------===//
// COPY ... FROM STDIN
//===--------------------------------------------------------------------===//
void PGConnection::BeginCopyTo(Context *context, const std::string &query) {
	std::lock_guard<std::mutex> guard(connection_lock);
	auto result = PQExecute(context, query);
	if (!result || PQresultStatus(result) != PGRES_COPY_IN) {
		ThrowResultError(result, "Failed to prepare COPY: ");
	}
	PQclear(result);
}

void PGConnection::FlushOutput(Context *context) {
	PGconn *conn = GetConn();
	WaitState state(context);
	int flushed;
	while ((flushed = PQflush(conn)) > 0) {
		bool is_open = WaitStep(state, true);
		if (state.cancelled) {
			if (is_open) {
				DiscardResults(state);
			}
			ThrowInterrupted(state);
		}
	}
	if (flushed < 0) {
		ThrowError(ErrorCode::IO, "Failed to send COPY data to Postgres: " + std::string(PQerrorMessage(conn)));
	}
}

void PGConnection::ThrowCopyError(Context *context) {
	PGconn *conn = GetConn();
	std::string libpq_error = PQerrorMessage(conn);
	if (PQisnonblocking(conn)) {
		PQsetnonblocking(conn, 0);
	}
	auto result = GetLastResult(context);
	if (result && PQresultStatus(result) == PGRES_FATAL_ERROR) {
		ThrowResultError(result, "Failed to copy data: ");
	}
	if (result) {
		PQclear(result);
	}
	ThrowError(ErrorCode::INTERNAL, "Error during COPY: " + libpq_error);
}

void PGConnection::CopyData(Context *context, const char *data, idx_t size) {
	std::lock_guard<std::mutex> guard(connection_lock);
	PGconn *conn = GetConn();
	if (PQsetnonblocking(conn, 1) != 0) {
		ThrowCopyError(context);
	}
	if (PQputCopyData(conn, data, static_cast<int>(size)) != 1) {
		ThrowCopyError(context);
	}
	FlushOutput(context);
	if (PQsetnonblocking(conn, 0) != 0) {
		ThrowCopyError(context);
	}
}

int64_t PGConnection::FinishCopy(Context *context) {
	std::lock_guard<std::mutex> guard(connection_lock);
	PGconn *conn = GetConn();
	if (PQsetnonblocking(conn, 1) != 0) {
		ThrowCopyError(context);
	}
	if (PQputCopyEnd(conn, nullptr) != 1) {
		ThrowCopyError(context);
	}
	FlushOutput(context);
	if (PQsetnonblocking(conn, 0) != 0) {
		ThrowCopyError(context);
	}
	auto result = GetLastResult(context);
	if (!result || PQresultStatus(result) != PGRES_COMMAND_OK) {
		ThrowResultError(result, "Failed to copy data: ");
	}
	PGResult holder(result);
	return holder.AffectedRows();
}

PostgresVersion PGConnection::GetPostgresVersion(Context *context) {
	auto result = TryQuery(context, "SELECT version(), (SELECT COUNT(*) FROM pg_settings WHERE name LIKE 'rds%')");
	if (!result) {
		PostgresVersion version;
		version.type_v = PostgresInstanceType::UNKNOWN;
		return version;
	}
	auto version_text = result->GetString(0, 0);
	auto version = PostgresVersion::Parse(version_text);
	if (result->GetInt64(0, 1) > 0) {
		version.type_v = PostgresInstanceType::AURORA;
	}
	if (pgutil::Contains(version_text, "Redshift")) {
		version.type_v = PostgresInstanceType::REDSHIFT;
	}
	return version;
}

} // namespace postgres_scanner
