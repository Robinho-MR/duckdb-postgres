#include "pg_writer.hpp"

#include "pg_type_oids.hpp"

#include <cstring>
#include <limits>

namespace postgres_scanner {

namespace {

constexpr int64_t POSTGRES_EPOCH_JDATE = 2451545;
constexpr int64_t DUCKDB_EPOCH_DATE = 2440588;
constexpr int32_t POSTGRES_MIN_DATE = -2440589;
constexpr int32_t POSTGRES_MAX_DATE = 2145042906;
constexpr uint32_t POSTGRES_DATE_INF = 2147483647U;
constexpr uint32_t POSTGRES_DATE_NINF = 2147483648U;
constexpr uint64_t POSTGRES_EPOCH_TS = 211813488000000000ULL;
constexpr uint64_t DUCKDB_EPOCH_TS = 210866803200000000ULL;
constexpr int64_t POSTGRES_MIN_TIMESTAMP = -211813488000000000LL;
constexpr int64_t POSTGRES_END_TIMESTAMP = 9223371331200000000LL;
constexpr uint64_t POSTGRES_INFINITY = 9223372036854775807ULL;
constexpr uint64_t POSTGRES_NINFINITY = 9223372036854775808ULL;
constexpr uint16_t NBASE = 10000;
constexpr int32_t DEC_DIGITS = 4;
constexpr uint16_t NUMERIC_POS = 0x0000;
constexpr uint16_t NUMERIC_NEG = 0x4000;
constexpr const char COPY_HEADER[] = "PGCOPY\n\377\r\n\0";
constexpr idx_t COPY_HEADER_LENGTH = 11;

using hugeint = __int128;

template <class T>
T ByteSwap(T value) {
	T result;
	auto src = reinterpret_cast<const uint8_t *>(&value);
	auto dst = reinterpret_cast<uint8_t *>(&result);
	for (idx_t i = 0; i < sizeof(T); i++) {
		dst[i] = src[sizeof(T) - 1 - i];
	}
	return result;
}

template <class T>
T PowerOfTen(idx_t index) {
	T result = 1;
	for (idx_t i = 0; i < index; i++) {
		result *= 10;
	}
	return result;
}

const char NULL_BYTE_ERROR[] =
    "Attempting to write a VARCHAR value with a NULL-byte. Postgres does not support NULL-bytes "
    "in VARCHAR values.\n* SET pg_null_byte_replacement='' to remove NULL bytes or replace "
    "them with another character";

std::string DateText(int32_t days) {
	// days since 1970-01-01 to a civil date
	int64_t z = static_cast<int64_t>(days) + 719468;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	int64_t doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t y = yoe + era * 400;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;
	int64_t d = doy - (153 * mp + 2) / 5 + 1;
	int64_t m = mp < 10 ? mp + 3 : mp - 9;
	if (m <= 2) {
		y++;
	}
	char buffer[64];
	if (y <= 0) {
		snprintf(buffer, sizeof(buffer), "%04lld-%02lld-%02lld (BC)", static_cast<long long>(1 - y),
		         static_cast<long long>(m), static_cast<long long>(d));
	} else {
		snprintf(buffer, sizeof(buffer), "%04lld-%02lld-%02lld", static_cast<long long>(y), static_cast<long long>(m),
		         static_cast<long long>(d));
	}
	return buffer;
}

std::string TimestampText(int64_t micros) {
	auto days = micros / 86400000000LL;
	auto rem = micros % 86400000000LL;
	if (rem < 0) {
		rem += 86400000000LL;
		days--;
	}
	auto seconds = rem / 1000000;
	char buffer[64];
	snprintf(buffer, sizeof(buffer), " %02lld:%02lld:%02lld", static_cast<long long>(seconds / 3600),
	         static_cast<long long>((seconds / 60) % 60), static_cast<long long>(seconds % 60));
	std::string result = DateText(static_cast<int32_t>(days));
	auto bc = result.find(" (BC)");
	if (bc != std::string::npos) {
		return result.substr(0, bc) + buffer + " (BC)";
	}
	if (rem % 1000000 != 0) {
		char fraction[16];
		snprintf(fraction, sizeof(fraction), ".%06lld", static_cast<long long>(rem % 1000000));
		return result + buffer + fraction;
	}
	return result + buffer;
}

uint32_t ToPostgresDate(int32_t days) {
	if (days == std::numeric_limits<int32_t>::max()) {
		return POSTGRES_DATE_INF;
	}
	if (days == -std::numeric_limits<int32_t>::max()) {
		return POSTGRES_DATE_NINF;
	}
	if (days <= POSTGRES_MIN_DATE || days >= POSTGRES_MAX_DATE) {
		ThrowError(ErrorCode::INVALID_INPUT,
		           "DATE \"" + DateText(days) + "\" is out of range for Postgres' DATE field");
	}
	return static_cast<uint32_t>(days + DUCKDB_EPOCH_DATE - POSTGRES_EPOCH_JDATE);
}

uint64_t ToPostgresTimestamp(int64_t micros) {
	if (micros == std::numeric_limits<int64_t>::max()) {
		return POSTGRES_INFINITY;
	}
	if (micros == -std::numeric_limits<int64_t>::max()) {
		return POSTGRES_NINFINITY;
	}
	int64_t postgres_usec;
	if (__builtin_sub_overflow(micros, static_cast<int64_t>(POSTGRES_EPOCH_TS - DUCKDB_EPOCH_TS), &postgres_usec) ||
	    postgres_usec < POSTGRES_MIN_TIMESTAMP || postgres_usec >= POSTGRES_END_TIMESTAMP) {
		ThrowError(ErrorCode::INVALID_INPUT,
		           "TIMESTAMP \"" + TimestampText(micros) + "\" is out of range for Postgres' TIMESTAMP field");
	}
	return static_cast<uint64_t>(postgres_usec);
}

hugeint FromInt128(const int128_t &value) {
	return (static_cast<hugeint>(value.upper) << 64) | static_cast<hugeint>(value.lower);
}

uint32_t ElementOid(const LogicalType &type) {
	auto id = type.GetTypeId();
	if (id == LogicalTypeId::LIST) {
		// a multi-dimensional array has the type of its innermost elements
		return ElementOid(type.GetListChildType());
	}
	if (id == LogicalTypeId::STRUCT) {
		return 0;
	}
	return PostgresOidOf(id);
}

bool NeedsQuotes(const std::string &text) {
	if (text.empty()) {
		return true;
	}
	if (std::isspace(static_cast<unsigned char>(text.front())) ||
	    std::isspace(static_cast<unsigned char>(text.back()))) {
		return true;
	}
	for (auto c : text) {
		switch (c) {
		case '"':
		case '\\':
		case '{':
		case '}':
		case '(':
		case ')':
		case ',':
			return true;
		default:
			break;
		}
	}
	return false;
}

void QuoteAndEscapeIfNeeded(const std::string &text, std::string &result) {
	if (!NeedsQuotes(text)) {
		result += text;
		return;
	}
	result += '"';
	for (auto c : text) {
		if (c == '"' || c == '\\') {
			result += '\\';
		}
		result += c;
	}
	result += '"';
}

std::string HexText(std::string_view data, bool prefix) {
	static constexpr const char *HEX = "0123456789ABCDEF";
	std::string result = prefix ? "\\x" : "";
	for (auto c : data) {
		auto byte = static_cast<uint8_t>(c);
		result += HEX[byte >> 4];
		result += HEX[byte & 0x0F];
	}
	return result;
}

//! WKB with the SRID flag on the type and the SRID after it (EWKB), as PostGIS reads a geometry with an SRID
std::string ToEWKB(std::string_view wkb, int32_t srid) {
	if (srid <= 0 || wkb.size() < 5) {
		return std::string(wkb);
	}
	std::string result;
	result.reserve(wkb.size() + 4);
	result += wkb[0];
	bool little_endian = wkb[0] == 1;
	uint32_t wkb_type;
	std::memcpy(&wkb_type, wkb.data() + 1, 4);
	if (!little_endian) {
		wkb_type = ByteSwap(wkb_type);
	}
	wkb_type |= 0x20000000;
	uint32_t srid_value = static_cast<uint32_t>(srid);
	if (!little_endian) {
		wkb_type = ByteSwap(wkb_type);
		srid_value = ByteSwap(srid_value);
	}
	result.append(reinterpret_cast<const char *>(&wkb_type), 4);
	result.append(reinterpret_cast<const char *>(&srid_value), 4);
	result.append(wkb.data() + 5, wkb.size() - 5);
	return result;
}

} // namespace

//===--------------------------------------------------------------------===//
// Copy state and columns
//===--------------------------------------------------------------------===//
PgCopyState PgCopyState::FromContext(Context &context, PgCopyFormat format) {
	PgCopyState result;
	result.format = format;
	auto replacement = StringSetting(context, "pg_null_byte_replacement");
	if (replacement) {
		if (replacement->find('\0') != std::string::npos) {
			ThrowError(ErrorCode::INTERNAL, "NULL byte replacement string cannot contain NULL values");
		}
		result.has_null_byte_replacement = true;
		result.null_byte_replacement = std::move(*replacement);
	}
	return result;
}

WriteColumn::WriteColumn(Vector vec_p, int32_t srid_p) : vec(std::move(vec_p)), srid(srid_p) {
	auto type = vec.GetLogicalType();
	id = type.GetTypeId();
	switch (id) {
	case LogicalTypeId::DECIMAL:
		physical = type.GetDecimalInternalTypeId();
		scale = static_cast<uint8_t>(type.GetDecimalScale());
		break;
	case LogicalTypeId::ENUM:
		physical = type.GetEnumInternalTypeId();
		for (idx_t i = 0; i < type.GetEnumSize(); i++) {
			enum_values.push_back(type.GetEnumValue(i));
		}
		break;
	case LogicalTypeId::LIST:
		element_oid = ElementOid(type.GetListChildType());
		children.emplace_back(vec.GetChild(0));
		break;
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			auto child_type = type.GetStructChildType(i);
			field_oids.push_back(ElementOid(child_type));
			children.emplace_back(vec.GetChild(i));
		}
		break;
	default:
		break;
	}
	// a view can only be taken of a flat vector, e.g. not of the child of a list read from a dictionary
	vec.Flatten();
	view = vec.GetView();
}

//===--------------------------------------------------------------------===//
// Writer
//===--------------------------------------------------------------------===//
std::string PgCopyWriter::CopyQuery(const std::string &schema_name, const std::string &table_name,
                                    const std::vector<std::string> &column_names, PgCopyFormat format) {
	std::string query = "COPY ";
	if (!schema_name.empty()) {
		query += pgutil::WriteIdentifier(schema_name) + ".";
	}
	query += pgutil::WriteIdentifier(table_name) + " ";
	if (!column_names.empty()) {
		query += "(";
		for (idx_t c = 0; c < column_names.size(); c++) {
			query += (c > 0 ? ", " : "") + pgutil::WriteIdentifier(column_names[c]);
		}
		query += ") ";
	}
	query += "FROM STDIN (FORMAT ";
	query += format == PgCopyFormat::BINARY ? "BINARY" : "TEXT, NULL '\b'";
	query += ")";
	return query;
}

template <class T>
void PgCopyWriter::WriteRawInteger(T value) {
	auto swapped = ByteSwap(value);
	buffer.append(reinterpret_cast<const char *>(&swapped), sizeof(T));
}

void PgCopyWriter::WriteHeader() {
	if (state.format != PgCopyFormat::BINARY) {
		return;
	}
	buffer.append(COPY_HEADER, COPY_HEADER_LENGTH);
	WriteRawInteger<int32_t>(0);
	WriteRawInteger<int32_t>(0);
}

void PgCopyWriter::WriteFooter() {
	if (state.format == PgCopyFormat::BINARY) {
		WriteRawInteger<int16_t>(-1);
	} else {
		buffer += "\\.\n";
	}
}

void PgCopyWriter::Flush(Context *context, PGConnection &connection) {
	if (buffer.empty()) {
		return;
	}
	connection.CopyData(context, buffer.data(), buffer.size());
	buffer.clear();
}

void PgCopyWriter::WriteRawBlob(std::string_view value) {
	WriteRawInteger<int32_t>(static_cast<int32_t>(value.size()));
	buffer.append(value.data(), value.size());
}

void PgCopyWriter::WriteVarchar(std::string_view value) {
	if (std::memchr(value.data(), '\0', value.size()) == nullptr) {
		WriteRawBlob(value);
		return;
	}
	if (!state.has_null_byte_replacement) {
		ThrowError(ErrorCode::INVALID_INPUT, NULL_BYTE_ERROR);
	}
	std::string replaced;
	for (auto c : value) {
		if (c == '\0') {
			replaced += state.null_byte_replacement;
		} else {
			replaced += c;
		}
	}
	WriteRawBlob(replaced);
}

void PgCopyWriter::WriteGeometry(std::string_view value, int32_t srid) {
	if (srid <= 0) {
		WriteRawBlob(value);
		return;
	}
	WriteRawBlob(ToEWKB(value, srid));
}

template <class T>
void PgCopyWriter::WriteDecimal(T value, uint16_t scale) {
	constexpr idx_t MAX_DIGITS = sizeof(T) * 4;
	uint16_t sign;
	if (value < 0) {
		value = -value;
		sign = NUMERIC_NEG;
	} else {
		sign = NUMERIC_POS;
	}
	T integer_part;
	T fractional_part;
	if (scale == 0) {
		integer_part = value;
		fractional_part = 0;
	} else {
		integer_part = value / PowerOfTen<T>(scale);
		fractional_part = value % PowerOfTen<T>(scale);
	}
	uint16_t integral_digits[MAX_DIGITS];
	uint16_t fractional_digits[MAX_DIGITS];
	int32_t integral_ndigits = 0;
	while (integer_part > 0) {
		integral_digits[integral_ndigits++] = static_cast<uint16_t>(integer_part % T(NBASE));
		integer_part /= T(NBASE);
	}
	// fractional digits are left aligned: ".12" with a scale of 2 is written as 1200
	int32_t fractional_ndigits = (scale + DEC_DIGITS - 1) / DEC_DIGITS;
	int32_t correction = fractional_ndigits * DEC_DIGITS - scale;
	fractional_part *= PowerOfTen<T>(static_cast<idx_t>(correction));
	for (int32_t i = 0; i < fractional_ndigits; i++) {
		fractional_digits[i] = static_cast<uint16_t>(fractional_part % T(NBASE));
		fractional_part /= T(NBASE);
	}
	int32_t ndigits = integral_ndigits + fractional_ndigits;
	int32_t weight = integral_ndigits - 1;
	WriteRawInteger<int32_t>(static_cast<int32_t>(sizeof(uint16_t)) * (4 + ndigits));
	WriteRawInteger<uint16_t>(static_cast<uint16_t>(ndigits));
	WriteRawInteger<int16_t>(static_cast<int16_t>(weight));
	WriteRawInteger<uint16_t>(sign);
	WriteRawInteger<uint16_t>(scale);
	for (int32_t i = integral_ndigits; i > 0; i--) {
		WriteRawInteger<uint16_t>(integral_digits[i - 1]);
	}
	for (int32_t i = fractional_ndigits; i > 0; i--) {
		WriteRawInteger<uint16_t>(fractional_digits[i - 1]);
	}
}

void PgCopyWriter::WriteArray(WriteColumn &column, idx_t row, const std::vector<uint32_t> &dimensions, idx_t depth,
                              idx_t count) {
	auto entries = column.view.Data<list_entry_t>();
	auto &child = column.children[0];
	for (idx_t i = 0; i < count; i++) {
		auto &entry = entries[column.view.SelAt(row + i)];
		if (entry.length != dimensions[depth]) {
			ThrowError(ErrorCode::INVALID_INPUT,
			           "Postgres multidimensional arrays must all have matching dimensions - found a length mismatch "
			           "(found " +
			               std::to_string(entry.length) + " entries, expected " + std::to_string(dimensions[depth]) +
			               ")");
		}
		if (child.id == LogicalTypeId::LIST) {
			WriteArray(child, entry.offset, dimensions, depth + 1, entry.length);
		} else {
			for (idx_t c = 0; c < entry.length; c++) {
				WriteBinaryValue(child, entry.offset + c);
			}
		}
	}
}

void PgCopyWriter::WriteBinaryValue(WriteColumn &column, idx_t row) {
	auto &view = column.view;
	auto index = view.SelAt(row);
	if (!view.RowIsValid(index)) {
		WriteRawInteger<int32_t>(-1);
		return;
	}
	switch (column.id) {
	case LogicalTypeId::BOOLEAN:
		WriteInteger<uint8_t>(view.Data<bool>()[index] ? 1 : 0);
		break;
	case LogicalTypeId::SMALLINT:
		WriteInteger<int16_t>(view.Data<int16_t>()[index]);
		break;
	case LogicalTypeId::INTEGER:
		WriteInteger<int32_t>(view.Data<int32_t>()[index]);
		break;
	case LogicalTypeId::BIGINT:
		WriteInteger<int64_t>(view.Data<int64_t>()[index]);
		break;
	case LogicalTypeId::FLOAT: {
		uint32_t bits;
		std::memcpy(&bits, &view.Data<float>()[index], sizeof(bits));
		WriteInteger<uint32_t>(bits);
		break;
	}
	case LogicalTypeId::DOUBLE: {
		uint64_t bits;
		std::memcpy(&bits, &view.Data<double>()[index], sizeof(bits));
		WriteInteger<uint64_t>(bits);
		break;
	}
	case LogicalTypeId::DECIMAL:
		switch (column.physical) {
		case LogicalTypeId::SMALLINT:
			WriteDecimal<int16_t>(view.Data<int16_t>()[index], column.scale);
			break;
		case LogicalTypeId::INTEGER:
			WriteDecimal<int32_t>(view.Data<int32_t>()[index], column.scale);
			break;
		case LogicalTypeId::BIGINT:
			WriteDecimal<int64_t>(view.Data<int64_t>()[index], column.scale);
			break;
		default:
			WriteDecimal<hugeint>(FromInt128(view.Data<int128_t>()[index]), column.scale);
			break;
		}
		break;
	case LogicalTypeId::DATE:
		WriteInteger<uint32_t>(ToPostgresDate(view.Data<date_t>()[index].days));
		break;
	case LogicalTypeId::TIME:
		WriteInteger<uint64_t>(static_cast<uint64_t>(view.Data<dtime_t>()[index].micros));
		break;
	case LogicalTypeId::TIME_TZ: {
		auto value = view.Data<dtime_tz_t>()[index];
		WriteRawInteger<int32_t>(sizeof(uint64_t) + sizeof(int32_t));
		WriteRawInteger<uint64_t>(static_cast<uint64_t>(value.GetMicros()));
		WriteRawInteger<int32_t>(-value.GetOffset());
		break;
	}
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		WriteInteger<uint64_t>(ToPostgresTimestamp(view.Data<int64_t>()[index]));
		break;
	case LogicalTypeId::INTERVAL: {
		auto value = view.Data<interval_t>()[index];
		WriteRawInteger<int32_t>(16);
		WriteRawInteger<uint64_t>(static_cast<uint64_t>(value.micros));
		WriteRawInteger<uint32_t>(static_cast<uint32_t>(value.days));
		WriteRawInteger<uint32_t>(static_cast<uint32_t>(value.months));
		break;
	}
	case LogicalTypeId::UUID: {
		auto value = view.Data<int128_t>()[index];
		WriteRawInteger<int32_t>(16);
		WriteRawInteger<uint64_t>(static_cast<uint64_t>(value.upper) ^ (uint64_t(1) << 63));
		WriteRawInteger<uint64_t>(value.lower);
		break;
	}
	case LogicalTypeId::VARCHAR:
		WriteVarchar(view.Data<varchar_t>()[index].view());
		break;
	case LogicalTypeId::BLOB:
		if (column.srid > 0) {
			WriteGeometry(view.Data<blob_t>()[index].view(), column.srid);
		} else {
			WriteRawBlob(view.Data<blob_t>()[index].view());
		}
		break;
	case LogicalTypeId::ENUM: {
		idx_t pos;
		switch (column.physical) {
		case LogicalTypeId::UTINYINT:
			pos = view.Data<uint8_t>()[index];
			break;
		case LogicalTypeId::USMALLINT:
			pos = view.Data<uint16_t>()[index];
			break;
		default:
			pos = view.Data<uint32_t>()[index];
			break;
		}
		WriteVarchar(column.enum_values[pos]);
		break;
	}
	case LogicalTypeId::LIST: {
		auto entry = view.Data<list_entry_t>()[index];
		if (entry.length == 0) {
			WriteRawInteger<int32_t>(sizeof(uint32_t) * 3);
			WriteRawInteger<uint32_t>(0);
			WriteRawInteger<uint32_t>(0);
			WriteRawInteger<uint32_t>(column.element_oid);
			return;
		}
		// the dimensions of the array are those of its first elements
		std::vector<uint32_t> dimensions;
		WriteColumn *current = &column;
		idx_t position = row;
		while (current->id == LogicalTypeId::LIST) {
			auto current_entry = current->view.Data<list_entry_t>()[current->view.SelAt(position)];
			dimensions.push_back(static_cast<uint32_t>(current_entry.length));
			position = current_entry.offset;
			current = &current->children[0];
		}
		uint32_t element_oid = current->id == LogicalTypeId::STRUCT ? 0 : PostgresOidOf(current->id);
		auto start = buffer.size();
		WriteRawInteger<int32_t>(0);
		WriteRawInteger<uint32_t>(static_cast<uint32_t>(dimensions.size()));
		WriteRawInteger<uint32_t>(1);
		WriteRawInteger<uint32_t>(element_oid);
		for (auto dimension : dimensions) {
			WriteRawInteger<uint32_t>(dimension);
			WriteRawInteger<uint32_t>(1);
		}
		WriteArray(column, row, dimensions, 0, 1);
		auto size = ByteSwap(static_cast<int32_t>(buffer.size() - start - sizeof(int32_t)));
		std::memcpy(&buffer[start], &size, sizeof(int32_t));
		break;
	}
	case LogicalTypeId::STRUCT: {
		auto start = buffer.size();
		WriteRawInteger<int32_t>(0);
		WriteRawInteger<uint32_t>(static_cast<uint32_t>(column.children.size()));
		for (idx_t c = 0; c < column.children.size(); c++) {
			WriteRawInteger<uint32_t>(column.field_oids[c]);
			WriteBinaryValue(column.children[c], row);
		}
		auto size = ByteSwap(static_cast<int32_t>(buffer.size() - start - sizeof(int32_t)));
		std::memcpy(&buffer[start], &size, sizeof(int32_t));
		break;
	}
	default:
		ThrowError(ErrorCode::NOT_IMPLEMENTED,
		           "Type \"" + column.vec.GetLogicalType().ToText() + "\" is not supported for Postgres binary copy");
	}
}

//===--------------------------------------------------------------------===//
// Text format
//===--------------------------------------------------------------------===//
std::string PostgresText(const Value &value, int32_t srid, bool nested) {
	auto type = value.GetLogicalType();
	switch (type.GetTypeId()) {
	case LogicalTypeId::VARCHAR:
		return std::string(value.Get<varchar_t>().view());
	case LogicalTypeId::BLOB:
		if (srid > 0 || (!nested && srid < 0)) {
			// a geometry: hex (E)WKB
			return HexText(ToEWKB(value.Get<blob_t>().view(), srid), false);
		}
		return HexText(value.Get<blob_t>().view(), true);
	case LogicalTypeId::LIST: {
		bool skip_quoting = type.GetListChildType().GetTypeId() == LogicalTypeId::LIST;
		std::string result = "{";
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			if (i > 0) {
				result += ",";
			}
			auto child = value.GetChild(i);
			if (child.IsNull()) {
				result += "NULL";
				continue;
			}
			auto text = PostgresText(child, 0, true);
			if (skip_quoting) {
				result += text;
			} else {
				QuoteAndEscapeIfNeeded(text, result);
			}
		}
		return result + "}";
	}
	case LogicalTypeId::STRUCT: {
		std::string result = "(";
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			if (i > 0) {
				result += ",";
			}
			auto child = value.GetChild(i);
			if (child.IsNull()) {
				continue;
			}
			QuoteAndEscapeIfNeeded(PostgresText(child, 0, true), result);
		}
		return result + ")";
	}
	default:
		return value.ToText();
	}
}

void PgCopyWriter::WriteTextChar(char c) {
	switch (c) {
	case '\n':
		buffer += "\\n";
		break;
	case '\r':
		buffer += "\\r";
		break;
	case '\b':
		buffer += "\\b";
		break;
	case '\f':
		buffer += "\\f";
		break;
	case '\t':
		buffer += "\\t";
		break;
	case '\v':
		buffer += "\\v";
		break;
	case '\\':
		buffer += "\\\\";
		break;
	case '"':
		buffer += "\\\"";
		break;
	case '\0':
		if (!state.has_null_byte_replacement) {
			ThrowError(ErrorCode::INVALID_INPUT, NULL_BYTE_ERROR);
		}
		for (auto r : state.null_byte_replacement) {
			WriteTextChar(r);
		}
		break;
	default:
		buffer += c;
		break;
	}
}

void PgCopyWriter::WriteTextString(std::string_view text) {
	for (auto c : text) {
		WriteTextChar(c);
	}
}

void PgCopyWriter::WriteTextValue(Factory &, WriteColumn &column, idx_t row) {
	if (!column.view.IsValid(row)) {
		buffer += '\b';
		return;
	}
	auto value = column.vec.GetValue(row);
	for (auto c : PostgresText(value, column.srid, false)) {
		WriteTextChar(c);
	}
}

void PgCopyWriter::WriteRows(Factory &factory, std::vector<WriteColumn> &columns, idx_t offset, idx_t count) {
	for (idx_t r = offset; r < offset + count; r++) {
		if (state.format == PgCopyFormat::BINARY) {
			WriteRawInteger<int16_t>(static_cast<int16_t>(columns.size()));
			for (auto &column : columns) {
				WriteBinaryValue(column, r);
			}
		} else {
			for (idx_t c = 0; c < columns.size(); c++) {
				if (c > 0) {
					buffer += '\t';
				}
				WriteTextValue(factory, columns[c], r);
			}
			buffer += '\n';
		}
	}
}

} // namespace postgres_scanner
