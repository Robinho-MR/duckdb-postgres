//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_common.hpp
//
// What the files of the Postgres scanner share: errors, string helpers and
// the settings of the extension. The extension is written against DuckDB's
// stable C++ API only (tools/cpp/duckdb_cpp.hpp).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp.hpp"

#include <cstdint>
#include <new>
#include <optional>
#include <map>
#include <utility>
#include <string>
#include <vector>

namespace postgres_scanner {

using namespace duckdb::cxx;
using duckdb::cxx::idx_t;

//! The name the virtual catalog is registered under, as ATTACH ... (TYPE postgres) resolves it
constexpr const char *POSTGRES_CATALOG_TYPE = "postgres_scanner";

//! The error codes of the C API (DUCKDB_V2_ERROR), which decide the kind of error DuckDB reports
enum class ErrorCode : int {
	IO = 1004,
	INVALID_INPUT = 2001,
	OUT_OF_RANGE = 2003,
	CONNECTION = 3003,
	CONVERSION = 4001,
	MISMATCH_TYPE = 4004,
	PARSER = 5001,
	BINDER = 5003,
	NOT_IMPLEMENTED = 5009,
	CATALOG = 6001,
	TRANSACTION = 6002,
	CONSTRAINT = 6003,
	PERMISSION = 7003,
	INTERNAL = 8001,
	INTERRUPT = 8003,
	//! DuckDB's "Invalid Error", which the original raises for the errors of the server
	INVALID = 8005,
};

[[noreturn]] void ThrowError(ErrorCode code, const std::string &message);
//! The error with its extra info, e.g. the SQLSTATE of a Postgres error
[[noreturn]] void ThrowError(ErrorCode code, const std::string &message,
                             const std::map<std::string, std::string> &extra_info);

namespace pgutil {

std::string Lower(std::string_view text);
std::string Upper(std::string_view text);
bool CIEquals(std::string_view a, std::string_view b);
bool StartsWith(std::string_view text, std::string_view prefix);
bool Contains(std::string_view text, std::string_view needle);
std::string Replace(std::string text, std::string_view from, std::string_view to);
std::vector<std::string> Split(const std::string &text, char delimiter);
//! A Postgres identifier, always quoted
std::string WriteIdentifier(const std::string &identifier);
//! A Postgres identifier, quoted when it needs to be
std::string QuoteIdentifier(const std::string &identifier);
//! A Postgres string literal
std::string WriteLiteral(const std::string &literal);
std::string WriteLiteralsCommaSeparated(const std::vector<std::string> &literals);
//! A DuckDB string literal
std::string DuckLiteral(const std::string &text);
//! The value of a key/value connection string option, quoted for libpq
std::string EscapeConnectionValue(const std::string &value);

} // namespace pgutil

//! Reads a setting of the context, nothing if it is not set (or NULL)
std::optional<Value> GetSetting(Context &context, const char *name);
bool BooleanSetting(Context &context, const char *name, bool default_value);
std::optional<uint64_t> UnsignedSetting(Context &context, const char *name);
std::optional<std::string> StringSetting(Context &context, const char *name);

//! pg_debug_show_queries
bool DebugPrintQueries();
void SetDebugPrintQueries(bool enabled);

//! The log type the queries sent to Postgres are written as
constexpr const char *POSTGRES_QUERY_LOG_TYPE = "PostgresQueryLog";

//! A function-local static that is never destroyed: queries can still run while the process exits
template <class T>
class NoDestructor {
public:
	template <class... ARGS>
	explicit NoDestructor(ARGS &&...args) {
		new (storage) T(std::forward<ARGS>(args)...);
	}
	NoDestructor(const NoDestructor &) = delete;
	NoDestructor &operator=(const NoDestructor &) = delete;

	T &operator*() {
		return *std::launder(reinterpret_cast<T *>(storage));
	}
	T *operator->() {
		return std::launder(reinterpret_cast<T *>(storage));
	}

private:
	alignas(T) unsigned char storage[sizeof(T)];
};

} // namespace postgres_scanner
