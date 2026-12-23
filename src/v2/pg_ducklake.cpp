#include "pg_scan.hpp"

#include <cmath>
#include <limits>

// DuckLake keeps the min/max stats of a data file as DuckDB text. On Postgres it prunes files on the server, so it
// compares a filter constant with the stats bounds in Postgres SQL, which these functions write. A NULL result means
// that the constant or the bounds cannot be compared on Postgres, so the files are not pruned. The _v1 suffix names
// this stats text format, so that a DuckLake that changes the format asks for other functions instead of these.

namespace postgres_scanner {

namespace {

constexpr int64_t NANOS_PER_MICRO = 1000;
constexpr int64_t TIMESTAMP_INFINITY = std::numeric_limits<int64_t>::max();

enum class StatsBound : uint8_t { ORDERING, MIN, MAX };

bool IsNumeric(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
		return true;
	default:
		return false;
	}
}

bool IsTemporal(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
		return true;
	default:
		return false;
	}
}

bool IsFloating(LogicalTypeId id) {
	return id == LogicalTypeId::FLOAT || id == LogicalTypeId::DOUBLE;
}

//! Whether DuckLake compares the stats of the type by value instead of as text
bool RequiresValueComparison(LogicalTypeId id) {
	return IsNumeric(id) || IsTemporal(id) || id == LogicalTypeId::BOOLEAN;
}

bool ValueIsFinite(const Value &value) {
	if (!IsFloating(value.GetLogicalType().GetTypeId())) {
		return true;
	}
	return std::isfinite(value.Get<double>());
}

bool IsDigit(char c) {
	return c >= '0' && c <= '9';
}

//! A DuckDB string literal, as SQLString::ToString writes it
std::string SqlLiteral(const std::string &text) {
	return "'" + pgutil::Replace(text, "'", "''") + "'";
}

//! The text expression compared byte for byte, as DuckDB compares text
std::string WithBinaryCollation(const std::string &expression) {
	return "(" + expression + " COLLATE \"C\")";
}

//! A bound that is unknown widens to the end of the range
std::string BoundOrInfinity(const std::string &bound, const std::string &type_name, StatsBound stats_bound) {
	return "COALESCE(" + bound + ", CAST('" + (stats_bound == StatsBound::MIN ? "-infinity" : "infinity") + "' AS " +
	       type_name + "))";
}

bool HasFourDigitDatePrefix(const std::string &value) {
	return value.size() >= 10 && IsDigit(value[0]) && IsDigit(value[1]) && IsDigit(value[2]) && IsDigit(value[3]) &&
	       value[4] == '-' && IsDigit(value[5]) && IsDigit(value[6]) && value[7] == '-' && IsDigit(value[8]) &&
	       IsDigit(value[9]);
}

bool IsInfinityLiteral(const std::string &value) {
	return value == "infinity" || value == "-infinity";
}

bool IsPostgresTemporalStatsType(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
		return true;
	default:
		return false;
	}
}

bool IsNanosecondTemporalType(LogicalTypeId id) {
	return id == LogicalTypeId::TIMESTAMP_NS || id == LogicalTypeId::TIMESTAMP_TZ_NS || id == LogicalTypeId::TIME_NS;
}

bool IsTimeOfDayType(LogicalTypeId id) {
	return id == LogicalTypeId::TIME || id == LogicalTypeId::TIME_NS;
}

std::string GetPostgresStatsType(const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UINTEGER:
		return "BIGINT";
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
		return "NUMERIC";
	case LogicalTypeId::FLOAT:
		return "REAL";
	case LogicalTypeId::DOUBLE:
		return "DOUBLE PRECISION";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
		return "TIMESTAMP";
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return "TIMESTAMPTZ";
	case LogicalTypeId::DECIMAL:
		return "DECIMAL(" + std::to_string(type.GetDecimalWidth()) + "," + std::to_string(type.GetDecimalScale()) + ")";
	default:
		return std::string();
	}
}

bool CanCastPostgresStatsForValueComparison(LogicalTypeId id) {
	return IsNumeric(id) || id == LogicalTypeId::BOOLEAN || IsPostgresTemporalStatsType(id);
}

bool CanCastPostgresTemporalValue(const Value &value, LogicalTypeId id) {
	auto string_value = value.ToText();
	if (IsInfinityLiteral(string_value)) {
		return true;
	}
	if (!HasFourDigitDatePrefix(string_value)) {
		return false;
	}
	return id != LogicalTypeId::DATE || string_value.size() == 10;
}

std::string ValueSql(Factory &factory, const Value &value, const LogicalType &type) {
	auto id = type.GetTypeId();
	if (value.IsNull() || value.ToText().find('\0') != std::string::npos || id == LogicalTypeId::BLOB) {
		return std::string();
	}
	if (RequiresValueComparison(id) && (!CanCastPostgresStatsForValueComparison(id) || !ValueIsFinite(value))) {
		return std::string();
	}
	if (id == LogicalTypeId::UUID) {
		// canonical text sorts like the bytes
		return WithBinaryCollation(SqlLiteral(value.ToText()));
	}
	if (!RequiresValueComparison(id) && id != LogicalTypeId::VARCHAR) {
		return std::string();
	}
	if (IsTimeOfDayType(id)) {
		// Anchor time to the epoch date so timestamp bounds can widen without wrapping.
		auto micros = id == LogicalTypeId::TIME_NS ? value.Get<dtime_ns_t>().nanos / NANOS_PER_MICRO
		                                           : value.Get<dtime_t>().micros;
		auto timestamp = Value::Create(factory, timestamp_t {micros});
		return ValueSql(factory, timestamp, timestamp.GetLogicalType());
	}
	if (IsNanosecondTemporalType(id)) {
		// postgres keeps microseconds, so floor the constant and widen the stats bounds to match
		auto nanos = id == LogicalTypeId::TIMESTAMP_NS ? value.Get<timestamp_ns_t>().nanos
		                                               : value.Get<timestamp_tz_ns_t>().nanos;
		if (nanos != TIMESTAMP_INFINITY && nanos != -TIMESTAMP_INFINITY) {
			auto micros = nanos / NANOS_PER_MICRO - (nanos % NANOS_PER_MICRO < 0 ? 1 : 0);
			auto floored = id == LogicalTypeId::TIMESTAMP_NS ? Value::Create(factory, timestamp_t {micros})
			                                                 : Value::Create(factory, timestamp_tz_t {micros});
			return ValueSql(factory, floored, floored.GetLogicalType());
		}
	}
	if (IsPostgresTemporalStatsType(id) && !CanCastPostgresTemporalValue(value, id)) {
		return std::string();
	}
	if (id == LogicalTypeId::FLOAT) {
		// a bare number is NUMERIC, which compares with REAL bounds as DOUBLE PRECISION
		return "CAST(" + value.ToText() + " AS " + GetPostgresStatsType(type) + ")";
	}
	if (IsNumeric(id)) {
		return value.ToText();
	}
	auto literal = SqlLiteral(value.ToText());
	if (id == LogicalTypeId::VARCHAR) {
		return WithBinaryCollation(literal);
	}
	if (IsPostgresTemporalStatsType(id)) {
		return literal + "::" + GetPostgresStatsType(type);
	}
	if (id == LogicalTypeId::BOOLEAN) {
		return literal + "::BOOLEAN";
	}
	return std::string();
}

//! Whether two values of the same numeric type are equal, NaN equal to NaN
bool NumbersNotDistinct(const Value &a, const Value &b) {
	if (IsFloating(a.GetLogicalType().GetTypeId())) {
		auto x = a.Get<double>();
		auto y = b.Get<double>();
		return x == y || (std::isnan(x) && std::isnan(y));
	}
	return a.ToText() == b.ToText();
}

//! The SQL of the constant as a value of the column type; a number of another numeric type only when it converts
//! exactly, as the SQL is chosen by the column type and a constant of another type could be read as other SQL
std::string TryValueSql(Factory &factory, const Value &value, const LogicalType &type) {
	try {
		auto value_type = value.GetLogicalType();
		if (value_type == type) {
			return ValueSql(factory, value, type);
		}
		if (value.IsNull() || !IsNumeric(value_type.GetTypeId()) || !IsNumeric(type.GetTypeId())) {
			return std::string();
		}
		std::optional<Value> converted;
		try {
			converted = value.Cast(factory, type);
			// a cast to an integer rounds and a cast to a float loses digits, so the value has to come back unchanged
			auto round_trip = converted->Cast(factory, value_type);
			if (!NumbersNotDistinct(round_trip, value)) {
				return std::string();
			}
		} catch (const Exception &) {
			return std::string();
		}
		return ValueSql(factory, *converted, type);
	} catch (const ConversionException &) {
		// a timestamp outside the range its type can print
		return std::string();
	}
}

std::string PostgresSafeTemporalStatsCast(const std::string &stats, const LogicalType &type) {
	auto id = type.GetTypeId();
	std::string regex;
	std::string fraction = IsNanosecondTemporalType(id) ? "9" : "6";
	auto value = stats;
	if (IsNanosecondTemporalType(id)) {
		value = "regexp_replace(" + stats + ", '(\\.[0-9]{6})[0-9]+', '\\1')";
	}
	if (IsTimeOfDayType(id)) {
		regex = "'^(([01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9](\\.[0-9]{1," + fraction + "})?|24:00:00(\\.0+)?)$'";
		return "(CASE WHEN " + stats + " ~ " + regex + " THEN DATE '1970-01-01' + " + value + "::TIME END)";
	}
	if (id == LogicalTypeId::DATE) {
		regex = "'^[0-9]{4}-(0[1-9]|1[0-2])-([0][1-9]|[12][0-9]|3[01])$'";
	} else if (id == LogicalTypeId::TIMESTAMP_TZ || id == LogicalTypeId::TIMESTAMP_TZ_NS) {
		regex = "'^[0-9]{4}-(0[1-9]|1[0-2])-([0][1-9]|[12][0-9]|3[01]) "
		        "([01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9](\\.[0-9]{1," +
		        fraction + "})?(Z|[+-](0[0-9]|1[0-5])(:[0-5][0-9])?)$'";
	} else {
		regex = "'^[0-9]{4}-(0[1-9]|1[0-2])-([0][1-9]|[12][0-9]|3[01])"
		        "( ([01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9](\\.[0-9]{1," +
		        fraction + "})?)?$'";
	}

	auto pg_type = GetPostgresStatsType(type);
	auto year = "substring(" + stats + " FROM 1 FOR 4)::INTEGER";
	auto month = "substring(" + stats + " FROM 6 FOR 2)::INTEGER";
	auto day = "substring(" + stats + " FROM 9 FOR 2)::INTEGER";
	auto max_day = "(CASE WHEN " + month + " = 2 THEN CASE WHEN mod(" + year + ", 4) = 0 AND (mod(" + year +
	               ", 100) <> 0 OR mod(" + year + ", 400) = 0) THEN 29 ELSE 28 END WHEN " + month +
	               " IN (4, 6, 9, 11) THEN 30 ELSE 31 END)";
	auto valid_date = year + " > 0 AND " + day + " <= " + max_day;
	return "(CASE WHEN " + stats + " ~ " + regex + " THEN CASE WHEN " + valid_date + " THEN " + value + "::" + pg_type +
	       " END WHEN " + stats + " IN ('infinity', '-infinity') THEN " + stats + "::" + pg_type + " END)";
}

std::string StatsSql(const std::string &stats, const LogicalType &type, StatsBound stats_bound) {
	auto id = type.GetTypeId();
	if (IsPostgresTemporalStatsType(id)) {
		auto cast = PostgresSafeTemporalStatsCast(stats, type);
		if (stats_bound == StatsBound::ORDERING) {
			return cast;
		}
		if (IsNanosecondTemporalType(id)) {
			// widen truncated bounds by a microsecond
			cast = "(" + cast + (stats_bound == StatsBound::MIN ? " - " : " + ") + "INTERVAL '1 microsecond')";
		}
		return BoundOrInfinity(cast, GetPostgresStatsType(type), stats_bound);
	}
	if (CanCastPostgresStatsForValueComparison(id)) {
		return stats + "::" + GetPostgresStatsType(type);
	}
	if (id == LogicalTypeId::VARCHAR || id == LogicalTypeId::UUID) {
		return WithBinaryCollation(stats);
	}
	return std::string();
}

StatsBound ParseStatsBound(const Value &bound) {
	if (!bound.IsNull()) {
		auto name = bound.ToText();
		if (pgutil::CIEquals(name, "ordering")) {
			return StatsBound::ORDERING;
		}
		if (pgutil::CIEquals(name, "min")) {
			return StatsBound::MIN;
		}
		if (pgutil::CIEquals(name, "max")) {
			return StatsBound::MAX;
		}
	}
	ThrowError(ErrorCode::INVALID_INPUT,
	           "postgres_ducklake_stats_sql_v1: bound must be 'ordering', 'min' or 'max', not " +
	               (bound.IsNull() ? std::string("NULL") : bound.ToSQLString()));
}

void WriteSqlOrNull(Vector &result, idx_t row, const std::string &sql) {
	if (sql.empty()) {
		result.SetNull(row);
	} else {
		result.AssignString(row, sql);
	}
}

//! postgres_ducklake_value_sql_v1(value, column_type): the SQL of a filter constant, column_type has the column type
void DucklakeValueSqlExec(ScalarFunction::ExecInput &input) {
	auto &factory = input.GetContext().GetFactory();
	auto values = input.GetArg(0);
	auto column_type = input.GetArg(1).GetLogicalType();
	auto result = input.GetResult();
	auto count = input.GetRowCount();
	result.SetSize(count);
	for (idx_t row = 0; row < count; row++) {
		WriteSqlOrNull(result, row, TryValueSql(factory, values.GetValue(row), column_type));
	}
}

//! postgres_ducklake_stats_sql_v1(stats, column_type, bound): the SQL of the stats expression as a bound of the column
void DucklakeStatsSqlExec(ScalarFunction::ExecInput &input) {
	auto stats_vector = input.GetArg(0);
	auto column_type = input.GetArg(1).GetLogicalType();
	auto bound_vector = input.GetArg(2);
	auto result = input.GetResult();
	auto count = input.GetRowCount();
	result.SetSize(count);
	for (idx_t row = 0; row < count; row++) {
		auto stats_bound = ParseStatsBound(bound_vector.GetValue(row));
		auto stats = stats_vector.GetValue(row);
		if (stats.IsNull()) {
			result.SetNull(row);
			continue;
		}
		WriteSqlOrNull(result, row, StatsSql(stats.ToText(), column_type, stats_bound));
	}
}

} // namespace

void RegisterPostgresDucklakeFunctions(Extension &extension, Factory &factory) {
	auto varchar = factory.ParseType("VARCHAR");
	auto any = factory.CreateType(LogicalTypeId::ANY);

	// the column type is the type of the second argument, a typed NULL such as NULL::DATE, which must not make the
	// result NULL
	auto value_sql = ScalarFunction::Create(factory);
	value_sql.SetName("postgres_ducklake_value_sql_v1").SetExecCallback(DucklakeValueSqlExec);
	value_sql.GetSignature().AddParameter(any).AddParameter(any).SetReturnType(varchar);
	value_sql.SetNullHandling(FunctionNullHandling::SPECIAL).SetFallibility(FunctionFallibility::FALLIBLE);
	extension.Register(value_sql);

	auto stats_sql = ScalarFunction::Create(factory);
	stats_sql.SetName("postgres_ducklake_stats_sql_v1").SetExecCallback(DucklakeStatsSqlExec);
	stats_sql.GetSignature().AddParameter(varchar).AddParameter(any).AddParameter(varchar).SetReturnType(varchar);
	stats_sql.SetNullHandling(FunctionNullHandling::SPECIAL).SetFallibility(FunctionFallibility::FALLIBLE);
	extension.Register(stats_sql);
}

} // namespace postgres_scanner
