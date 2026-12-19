#include "pg_reader.hpp"

#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

namespace postgres_scanner {

namespace {

constexpr int64_t POSTGRES_EPOCH_JDATE = 2451545;
constexpr int64_t DUCKDB_EPOCH_DATE = 2440588;
constexpr uint32_t POSTGRES_DATE_INF = 2147483647U;
constexpr uint32_t POSTGRES_DATE_NINF = 2147483648U;
constexpr uint64_t POSTGRES_EPOCH_TS = 211813488000000000ULL;
constexpr uint64_t DUCKDB_EPOCH_TS = 210866803200000000ULL;
constexpr uint64_t POSTGRES_INFINITY = 9223372036854775807ULL;
constexpr uint64_t POSTGRES_NINFINITY = 9223372036854775808ULL;
constexpr int64_t MICROS_PER_DAY = 86400000000LL;

constexpr uint16_t NBASE = 10000;
constexpr int32_t DEC_DIGITS = 4;
constexpr uint16_t NUMERIC_POS = 0x0000;
constexpr uint16_t NUMERIC_NEG = 0x4000;
constexpr uint16_t NUMERIC_NAN = 0xC000;
constexpr uint16_t NUMERIC_PINF = 0xD000;
constexpr uint16_t NUMERIC_NINF = 0xF000;

constexpr const char COPY_HEADER[] = "PGCOPY\n\377\r\n\0";
constexpr idx_t COPY_HEADER_LENGTH = 11;

using hugeint = __int128;

template <class T>
T PowerOfTen(idx_t index) {
	T result = 1;
	for (idx_t i = 0; i < index; i++) {
		result *= 10;
	}
	return result;
}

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

[[noreturn]] void ThrowOutOfBuffer(const char *function_name) {
	ThrowError(ErrorCode::IO, std::string("Postgres binary reader - out of buffer in ") + function_name);
}

void CheckValueLength(int32_t value_len, idx_t expected_len, const PgType &type) {
	if (value_len < 0 || static_cast<idx_t>(value_len) != expected_len) {
		ThrowError(ErrorCode::INVALID_INPUT, "Postgres binary reader - expected " + std::to_string(expected_len) +
		                                         " bytes for a value of type " + type.sql + ", got " +
		                                         std::to_string(value_len));
	}
}

std::string NonFiniteName(uint16_t sign) {
	switch (sign) {
	case NUMERIC_NAN:
		return "NaN";
	case NUMERIC_PINF:
		return "Infinity";
	default:
		return "-Infinity";
	}
}

int64_t ReadTimestampMicros(uint64_t usec) {
	if (usec == POSTGRES_INFINITY) {
		return std::numeric_limits<int64_t>::max();
	}
	if (usec == POSTGRES_NINFINITY) {
		return -std::numeric_limits<int64_t>::max();
	}
	int64_t result;
	if (__builtin_add_overflow(static_cast<int64_t>(usec), static_cast<int64_t>(POSTGRES_EPOCH_TS - DUCKDB_EPOCH_TS),
	                           &result) ||
	    result == std::numeric_limits<int64_t>::max() || result == -std::numeric_limits<int64_t>::max()) {
		ThrowError(ErrorCode::CONVERSION, "timestamp out of range");
	}
	return result;
}

int32_t ReadDateDays(uint32_t jd) {
	if (jd == POSTGRES_DATE_INF) {
		return std::numeric_limits<int32_t>::max();
	}
	if (jd == POSTGRES_DATE_NINF) {
		return -std::numeric_limits<int32_t>::max();
	}
	return static_cast<int32_t>(static_cast<int64_t>(static_cast<int32_t>(jd)) + POSTGRES_EPOCH_JDATE -
	                            DUCKDB_EPOCH_DATE);
}

int128_t ToInt128(hugeint value) {
	int128_t result;
	result.lower = static_cast<uint64_t>(value);
	result.upper = static_cast<int64_t>(value >> 64);
	return result;
}

} // namespace

//===--------------------------------------------------------------------===//
// VectorSink
//===--------------------------------------------------------------------===//
VectorSink::VectorSink(Vector vec_p, const PgType &type_p, Factory *factory_p)
    : vec(std::move(vec_p)), type(&type_p), factory(factory_p) {
	physical = type->InternalType();
	if (type->id == LogicalTypeId::GEOMETRY) {
		if (!factory) {
			ThrowError(ErrorCode::INTERNAL, "Reading a GEOMETRY column needs a factory");
		}
		std::vector<LogicalType> types;
		types.push_back(factory->ParseType("BLOB"));
		staging = std::make_shared<DataChunk>(factory->CreateDataChunk(types));
		target.reset(new Vector(std::move(vec)));
		vec = staging->GetVector(0);
		physical = LogicalTypeId::BLOB;
	}
	if (type->id == LogicalTypeId::LIST) {
		children.emplace_back(vec.GetChild(0), type->children[0], factory);
	} else if (type->id == LogicalTypeId::STRUCT) {
		for (idx_t i = 0; i < type->children.size(); i++) {
			children.emplace_back(vec.GetChild(i), type->children[i], factory);
		}
	}
}

void VectorSink::Refresh() {
	if (type->id != LogicalTypeId::STRUCT) {
		data = vec.GetDataMutable();
	}
	validity = vec.GetValidityMutable().words;
	if (type->id == LogicalTypeId::STRUCT) {
		for (auto &child : children) {
			child.Refresh();
		}
	}
}

static void ResizeSink(VectorSink &sink, idx_t size) {
	sink.vec.SetSize(size);
	if (sink.type->id == LogicalTypeId::STRUCT) {
		for (auto &child : sink.children) {
			ResizeSink(child, size);
		}
	}
}

static void ResetLists(VectorSink &sink) {
	sink.child_count = 0;
	sink.child_capacity = 0;
	for (auto &child : sink.children) {
		ResetLists(child);
	}
}

void VectorSink::Begin(idx_t capacity) {
	ResetLists(*this);
	ResizeSink(*this, capacity);
	Refresh();
}

void VectorSink::Finish(idx_t count) {
	if (type->id == LogicalTypeId::LIST) {
		children[0].Finish(child_count);
	} else if (type->id == LogicalTypeId::STRUCT) {
		for (auto &child : children) {
			child.Finish(count);
		}
	}
	vec.SetSize(count);
	if (target) {
		vec.Cast(*factory, *target);
	}
}

void VectorSink::SetNull(idx_t row) {
	validity[row >> 6] &= ~(uint64_t(1) << (row & 63));
	if (type->id == LogicalTypeId::STRUCT) {
		for (auto &child : children) {
			child.SetNull(row);
		}
	}
}

idx_t VectorSink::ReserveChildren(idx_t count) {
	auto offset = child_count;
	if (child_count + count > child_capacity) {
		auto new_capacity = child_capacity * 2;
		if (new_capacity < child_count + count) {
			new_capacity = child_count + count;
		}
		if (new_capacity < 64) {
			new_capacity = 64;
		}
		ResizeSink(children[0], new_capacity);
		children[0].Refresh();
		child_capacity = new_capacity;
	}
	child_count += count;
	return offset;
}

//===--------------------------------------------------------------------===//
// Binary parser
//===--------------------------------------------------------------------===//
template <class T>
T PgBinaryParser::ReadInteger() {
	if (buffer_ptr + sizeof(T) > end) {
		ThrowOutOfBuffer("ReadInteger");
	}
	T value;
	std::memcpy(&value, buffer_ptr, sizeof(T));
	buffer_ptr += sizeof(T);
	return ByteSwap(value);
}

const char *PgBinaryParser::ReadString(idx_t length) {
	if (buffer_ptr + length > end) {
		ThrowOutOfBuffer("ReadString");
	}
	auto result = reinterpret_cast<const char *>(buffer_ptr);
	buffer_ptr += length;
	return result;
}

void PgBinaryParser::CheckHeader() {
	auto header_len = COPY_HEADER_LENGTH + 8;
	if (!buffer_ptr) {
		ThrowError(ErrorCode::IO, "buffer_ptr not set in CheckHeader");
	}
	if (buffer_ptr + header_len > end) {
		ThrowError(ErrorCode::IO, "Unable to read binary COPY data, invalid header");
	}
	if (std::memcmp(buffer_ptr, COPY_HEADER, COPY_HEADER_LENGTH) != 0) {
		ThrowError(ErrorCode::IO, "Expected Postgres binary COPY header, got something else");
	}
	buffer_ptr += header_len;
}

bool PgBinaryParser::ReadRow(std::vector<VectorSink> &sinks, idx_t row) {
	auto field_count = ReadInteger<int16_t>();
	if (field_count < 0) {
		// the trailer
		Clear();
		return false;
	}
	if (static_cast<idx_t>(field_count) != sinks.size()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Postgres binary reader - expected " + std::to_string(sinks.size()) +
		                                         " field(s) per row, got " + std::to_string(field_count));
	}
	for (auto &sink : sinks) {
		ReadValue(sink, row);
	}
	return true;
}

bool PgBinaryParser::SkipRow() {
	auto field_count = ReadInteger<int16_t>();
	if (field_count < 0) {
		Clear();
		return false;
	}
	for (int16_t i = 0; i < field_count; i++) {
		auto value_len = ReadInteger<int32_t>();
		if (value_len > 0) {
			ReadString(static_cast<idx_t>(value_len));
		}
	}
	return true;
}

void PgBinaryParser::ReadValue(VectorSink &sink, idx_t row) {
	auto value_len = ReadInteger<int32_t>();
	ParseValue(sink, value_len, row);
}

bool PgBinaryParser::HandleNonFinite(VectorSink &sink, idx_t row, uint16_t sign) {
	if (!config.numeric_nan_as_null) {
		ThrowError(ErrorCode::INVALID_INPUT, "Unsupported NUMERIC value: " + NonFiniteName(sign));
	}
	sink.SetNull(row);
	return true;
}

template <class T>
bool PgBinaryParser::ReadDecimal(T &result, uint8_t, uint8_t) {
	auto ndigits = ReadInteger<uint16_t>();
	auto weight = ReadInteger<int16_t>();
	auto sign = ReadInteger<uint16_t>();
	if (!(sign == NUMERIC_POS || sign == NUMERIC_NAN || sign == NUMERIC_PINF || sign == NUMERIC_NINF ||
	      sign == NUMERIC_NEG)) {
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "Postgres numeric NA/Inf");
	}
	auto scale = ReadInteger<uint16_t>();
	if (sign == NUMERIC_NAN || sign == NUMERIC_PINF || sign == NUMERIC_NINF) {
		result = static_cast<T>(sign);
		return false;
	}
	if (ndigits == 0) {
		result = 0;
		return true;
	}
	auto scale_power = PowerOfTen<T>(scale);
	T integral_part = 0;
	T fractional_part = 0;
	if (weight >= 0) {
		integral_part = ReadInteger<uint16_t>();
		for (int32_t i = 1; i <= weight; i++) {
			integral_part *= NBASE;
			if (i < ndigits) {
				integral_part += ReadInteger<uint16_t>();
			}
		}
		integral_part *= scale_power;
	}
	if (ndigits > weight + 1) {
		auto fractional_power = (ndigits - weight - 1) * DEC_DIGITS;
		auto correction = fractional_power - scale;
		for (int32_t i = weight + 1 > 0 ? weight + 1 : 0; i < ndigits; i++) {
			if (i + 1 < ndigits) {
				fractional_part *= NBASE;
				fractional_part += ReadInteger<uint16_t>();
			} else {
				T final_base = NBASE;
				T final_digit = ReadInteger<uint16_t>();
				if (correction >= 0) {
					T compensation = PowerOfTen<T>(static_cast<idx_t>(correction));
					final_base /= compensation;
					final_digit /= compensation;
				} else {
					T compensation = PowerOfTen<T>(static_cast<idx_t>(-correction));
					final_base *= compensation;
					final_digit *= compensation;
				}
				fractional_part *= final_base;
				fractional_part += final_digit;
			}
		}
	}
	T value = integral_part + fractional_part;
	result = sign == NUMERIC_NEG ? -value : value;
	return true;
}

bool PgBinaryParser::ReadNumericAsDouble(double &result) {
	auto ndigits = ReadInteger<uint16_t>();
	auto weight = ReadInteger<int16_t>();
	auto sign = ReadInteger<uint16_t>();
	ReadInteger<uint16_t>();
	if (sign == NUMERIC_NAN) {
		result = std::numeric_limits<double>::quiet_NaN();
		return true;
	}
	if (sign == NUMERIC_PINF) {
		result = std::numeric_limits<double>::infinity();
		return true;
	}
	if (sign == NUMERIC_NINF) {
		result = -std::numeric_limits<double>::infinity();
		return true;
	}
	if (sign != NUMERIC_POS && sign != NUMERIC_NEG) {
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "Postgres numeric NA/Inf");
	}
	if (ndigits == 0) {
		result = 0;
		return true;
	}
	auto exponent = (static_cast<int32_t>(weight) + 1 - static_cast<int32_t>(ndigits)) * DEC_DIGITS;
	std::string text;
	if (sign == NUMERIC_NEG) {
		text.push_back('-');
	}
	for (idx_t i = 0; i < ndigits; i++) {
		auto digit = ReadInteger<uint16_t>();
		if (digit >= NBASE) {
			ThrowError(ErrorCode::INVALID_INPUT, "Invalid Postgres numeric digit: " + std::to_string(digit));
		}
		text.push_back(static_cast<char>('0' + digit / 1000));
		text.push_back(static_cast<char>('0' + (digit / 100) % 10));
		text.push_back(static_cast<char>('0' + (digit / 10) % 10));
		text.push_back(static_cast<char>('0' + digit % 10));
	}
	text += "e" + std::to_string(exponent);
	result = std::strtod(text.c_str(), nullptr);
	return true;
}

void PgBinaryParser::ReadGeometricType(VectorSink &sink, idx_t row) {
	idx_t element_count = 0;
	switch (sink.type->info) {
	case PgTypeAnnotation::GEOM_LINE:
	case PgTypeAnnotation::GEOM_CIRCLE:
		element_count = 3;
		break;
	case PgTypeAnnotation::GEOM_LINE_SEGMENT:
	case PgTypeAnnotation::GEOM_BOX:
		element_count = 4;
		break;
	case PgTypeAnnotation::GEOM_PATH:
		ReadInteger<uint8_t>();
		element_count = 2 * ReadInteger<uint32_t>();
		break;
	case PgTypeAnnotation::GEOM_POLYGON:
		element_count = 2 * ReadInteger<uint32_t>();
		break;
	default:
		ThrowError(ErrorCode::INTERNAL, "Unsupported type for ReadGeometry");
	}
	auto offset = sink.ReserveChildren(element_count);
	auto &entry = sink.Data<list_entry_t>()[row];
	entry.offset = offset;
	entry.length = element_count;
	auto &child = sink.children[0];
	for (idx_t i = 0; i < element_count; i++) {
		auto bits = ReadInteger<uint64_t>();
		double value;
		std::memcpy(&value, &bits, sizeof(double));
		child.Data<double>()[offset + i] = value;
		child.SetValid(offset + i);
	}
}

void PgBinaryParser::ReadArray(VectorSink &sink, idx_t row, idx_t current_count, const uint32_t *dimensions,
                               uint32_t ndim) {
	auto child_dimension = dimensions[0];
	auto child_count = current_count * child_dimension;
	auto offset = sink.ReserveChildren(child_count);
	auto entries = sink.Data<list_entry_t>();
	for (idx_t c = 0; c < current_count; c++) {
		entries[row + c].offset = offset + c * child_dimension;
		entries[row + c].length = child_dimension;
		sink.SetValid(row + c);
	}
	auto &child = sink.children[0];
	if (ndim > 1) {
		ReadArray(child, offset, child_count, dimensions + 1, ndim - 1);
	} else {
		for (idx_t i = 0; i < child_count; i++) {
			ReadValue(child, offset + i);
		}
	}
}

void PgBinaryParser::ParseValue(VectorSink &sink, int32_t value_len, idx_t row) {
	if (value_len == -1) {
		sink.SetNull(row);
		return;
	}
	auto &type = *sink.type;
	switch (type.id) {
	case LogicalTypeId::SMALLINT:
		CheckValueLength(value_len, sizeof(int16_t), type);
		sink.Data<int16_t>()[row] = ReadInteger<int16_t>();
		break;
	case LogicalTypeId::INTEGER:
		CheckValueLength(value_len, sizeof(int32_t), type);
		sink.Data<int32_t>()[row] = ReadInteger<int32_t>();
		break;
	case LogicalTypeId::UINTEGER:
		CheckValueLength(value_len, sizeof(uint32_t), type);
		sink.Data<uint32_t>()[row] = ReadInteger<uint32_t>();
		break;
	case LogicalTypeId::BIGINT:
		if (type.info == PgTypeAnnotation::CTID) {
			CheckValueLength(value_len, sizeof(int32_t) + sizeof(int16_t), type);
			int64_t page_index = ReadInteger<uint32_t>();
			int64_t row_in_page = ReadInteger<uint16_t>();
			sink.Data<int64_t>()[row] = (page_index << 16LL) + row_in_page;
			break;
		}
		CheckValueLength(value_len, sizeof(int64_t), type);
		sink.Data<int64_t>()[row] = ReadInteger<int64_t>();
		break;
	case LogicalTypeId::FLOAT: {
		CheckValueLength(value_len, sizeof(float), type);
		auto bits = ReadInteger<uint32_t>();
		std::memcpy(&sink.Data<float>()[row], &bits, sizeof(float));
		break;
	}
	case LogicalTypeId::DOUBLE: {
		if (type.info == PgTypeAnnotation::NUMERIC_AS_DOUBLE) {
			ReadNumericAsDouble(sink.Data<double>()[row]);
			break;
		}
		CheckValueLength(value_len, sizeof(double), type);
		auto bits = ReadInteger<uint64_t>();
		std::memcpy(&sink.Data<double>()[row], &bits, sizeof(double));
		break;
	}
	case LogicalTypeId::BLOB:
	case LogicalTypeId::VARCHAR: {
		idx_t length = static_cast<idx_t>(value_len);
		if (type.info == PgTypeAnnotation::JSONB) {
			auto version = ReadInteger<uint8_t>();
			length--;
			if (version != 1) {
				ThrowError(ErrorCode::NOT_IMPLEMENTED,
				           "JSONB version number mismatch, expected 1, got " + std::to_string(version));
			}
		}
		auto str = ReadString(length);
		if (type.info == PgTypeAnnotation::FIXED_LENGTH_CHAR) {
			while (length > 0 && str[length - 1] == ' ') {
				length--;
			}
		}
		sink.vec.AssignString(row, std::string_view(str, length));
		break;
	}
	case LogicalTypeId::GEOMETRY:
		// PostGIS sends EWKB, which the BLOB to GEOMETRY cast accepts
		sink.vec.AssignString(
		    row, std::string_view(ReadString(static_cast<idx_t>(value_len)), static_cast<size_t>(value_len)));
		break;
	case LogicalTypeId::BOOLEAN:
		CheckValueLength(value_len, sizeof(bool), type);
		sink.Data<bool>()[row] = ReadInteger<uint8_t>() > 0;
		break;
	case LogicalTypeId::DECIMAL: {
		if (value_len < static_cast<int32_t>(sizeof(uint16_t) * 4)) {
			ThrowError(ErrorCode::INVALID_INPUT,
			           "Need at least 8 bytes to read a Postgres decimal. Got " + std::to_string(value_len));
		}
		switch (sink.physical) {
		case LogicalTypeId::SMALLINT: {
			int64_t value;
			if (!ReadDecimal<int64_t>(value, type.width, type.scale)) {
				HandleNonFinite(sink, row, static_cast<uint16_t>(value));
				return;
			}
			sink.Data<int16_t>()[row] = static_cast<int16_t>(value);
			break;
		}
		case LogicalTypeId::INTEGER: {
			int64_t value;
			if (!ReadDecimal<int64_t>(value, type.width, type.scale)) {
				HandleNonFinite(sink, row, static_cast<uint16_t>(value));
				return;
			}
			sink.Data<int32_t>()[row] = static_cast<int32_t>(value);
			break;
		}
		case LogicalTypeId::BIGINT: {
			int64_t value;
			if (!ReadDecimal<int64_t>(value, type.width, type.scale)) {
				HandleNonFinite(sink, row, static_cast<uint16_t>(value));
				return;
			}
			sink.Data<int64_t>()[row] = value;
			break;
		}
		default: {
			hugeint value;
			if (!ReadDecimal<hugeint>(value, type.width, type.scale)) {
				HandleNonFinite(sink, row, static_cast<uint16_t>(value));
				return;
			}
			sink.Data<int128_t>()[row] = ToInt128(value);
			break;
		}
		}
		break;
	}
	case LogicalTypeId::DATE:
		CheckValueLength(value_len, sizeof(int32_t), type);
		sink.Data<date_t>()[row].days = ReadDateDays(ReadInteger<uint32_t>());
		break;
	case LogicalTypeId::TIME:
		CheckValueLength(value_len, sizeof(int64_t), type);
		sink.Data<dtime_t>()[row].micros = ReadInteger<int64_t>();
		break;
	case LogicalTypeId::TIME_TZ: {
		CheckValueLength(value_len, sizeof(int64_t) + sizeof(int32_t), type);
		auto usec = ReadInteger<int64_t>();
		auto tzoffset = ReadInteger<int32_t>();
		sink.Data<dtime_tz_t>()[row] = dtime_tz_t(usec, -tzoffset);
		break;
	}
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP:
		CheckValueLength(value_len, sizeof(int64_t), type);
		sink.Data<int64_t>()[row] = ReadTimestampMicros(ReadInteger<uint64_t>());
		break;
	case LogicalTypeId::ENUM: {
		auto str = std::string(ReadString(static_cast<idx_t>(value_len)), static_cast<size_t>(value_len));
		auto entry = type.enum_index.find(str);
		if (entry == type.enum_index.end()) {
			ThrowError(ErrorCode::IO, "Could not map ENUM value " + str);
		}
		switch (sink.physical) {
		case LogicalTypeId::UTINYINT:
			sink.Data<uint8_t>()[row] = static_cast<uint8_t>(entry->second);
			break;
		case LogicalTypeId::USMALLINT:
			sink.Data<uint16_t>()[row] = static_cast<uint16_t>(entry->second);
			break;
		default:
			sink.Data<uint32_t>()[row] = entry->second;
			break;
		}
		break;
	}
	case LogicalTypeId::INTERVAL: {
		interval_t interval;
		if (type.info == PgTypeAnnotation::INTERVAL_YEAR_TO_MONTH) {
			CheckValueLength(value_len, sizeof(int32_t), type);
			interval.months = ReadInteger<int32_t>();
			interval.days = 0;
			interval.micros = 0;
		} else if (type.info == PgTypeAnnotation::INTERVAL_DAY_TO_SECOND) {
			CheckValueLength(value_len, sizeof(int64_t), type);
			auto micros = ReadInteger<int64_t>();
			interval.months = 0;
			interval.days = static_cast<int32_t>(micros / MICROS_PER_DAY);
			interval.micros = micros % MICROS_PER_DAY;
		} else {
			CheckValueLength(value_len, 16, type);
			interval.micros = ReadInteger<int64_t>();
			interval.days = ReadInteger<int32_t>();
			interval.months = ReadInteger<int32_t>();
		}
		sink.Data<interval_t>()[row] = interval;
		break;
	}
	case LogicalTypeId::UUID: {
		CheckValueLength(value_len, 2 * sizeof(int64_t), type);
		auto upper = ReadInteger<uint64_t>();
		auto lower = ReadInteger<uint64_t>();
		int128_t value;
		value.upper = static_cast<int64_t>(upper ^ (uint64_t(1) << 63));
		value.lower = lower;
		sink.Data<int128_t>()[row] = value;
		break;
	}
	case LogicalTypeId::LIST: {
		auto &entry = sink.Data<list_entry_t>()[row];
		entry.offset = sink.child_count;
		entry.length = 0;
		sink.SetValid(row);
		if (value_len < 1) {
			return;
		}
		switch (type.info) {
		case PgTypeAnnotation::GEOM_LINE:
		case PgTypeAnnotation::GEOM_LINE_SEGMENT:
		case PgTypeAnnotation::GEOM_BOX:
		case PgTypeAnnotation::GEOM_PATH:
		case PgTypeAnnotation::GEOM_POLYGON:
		case PgTypeAnnotation::GEOM_CIRCLE:
			ReadGeometricType(sink, row);
			return;
		default:
			break;
		}
		if (value_len < static_cast<int32_t>(3 * sizeof(uint32_t))) {
			ThrowError(ErrorCode::INVALID_INPUT,
			           "Postgres binary reader - expected at least 12 bytes for an array header of type " + type.sql +
			               ", got " + std::to_string(value_len));
		}
		auto array_dim = ReadInteger<uint32_t>();
		ReadInteger<uint32_t>(); // whether the array has NULLs
		ReadInteger<uint32_t>(); // the OID of the elements
		if (array_dim == 0) {
			return;
		}
		uint32_t expected_dimensions = 0;
		for (auto current = &type; current->id == LogicalTypeId::LIST; current = &current->children[0]) {
			expected_dimensions++;
		}
		if (expected_dimensions != array_dim) {
			ThrowError(ErrorCode::INVALID_INPUT,
			           "Expected an array with " + std::to_string(expected_dimensions) +
			               " dimensions, but this array has " + std::to_string(array_dim) +
			               " dimensions. The array stored in Postgres does not match the schema. Postgres does not "
			               "enforce that arrays match the provided schema but DuckDB requires this.\nSet "
			               "pg_array_as_varchar=true to read the array as a varchar instead.");
		}
		std::unique_ptr<uint32_t[]> dimensions(new uint32_t[array_dim]);
		for (idx_t d = 0; d < array_dim; d++) {
			dimensions[d] = ReadInteger<uint32_t>();
			ReadInteger<uint32_t>(); // the lower bound
		}
		ReadArray(sink, row, 1, dimensions.get(), array_dim);
		return;
	}
	case LogicalTypeId::STRUCT: {
		if (type.info == PgTypeAnnotation::GEOM_POINT) {
			CheckValueLength(value_len, sizeof(double) * 2, type);
			for (idx_t c = 0; c < 2; c++) {
				auto bits = ReadInteger<uint64_t>();
				std::memcpy(&sink.children[c].Data<double>()[row], &bits, sizeof(double));
				sink.children[c].SetValid(row);
			}
			break;
		}
		auto entry_count = ReadInteger<uint32_t>();
		if (entry_count != sink.children.size()) {
			ThrowError(ErrorCode::INTERNAL, "Mismatch in entry count: expected " +
			                                    std::to_string(sink.children.size()) + " but got " +
			                                    std::to_string(entry_count));
		}
		for (auto &child : sink.children) {
			ReadInteger<uint32_t>(); // the OID of the field
			ReadValue(child, row);
		}
		break;
	}
	default:
		ThrowError(ErrorCode::INTERNAL, "Unsupported Type " + type.sql);
	}
	sink.SetValid(row);
}

//===--------------------------------------------------------------------===//
// Text values
//===--------------------------------------------------------------------===//
namespace {

int HexValue(char c) {
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	ThrowError(ErrorCode::CONVERSION, "Invalid hex digit in Postgres bytea value");
}

std::string DecodeHex(std::string_view text) {
	std::string result;
	for (idx_t i = 0; i + 1 < text.size(); i += 2) {
		result.push_back(static_cast<char>(HexValue(text[i]) * 16 + HexValue(text[i + 1])));
	}
	return result;
}

//! The escape format of bytea (bytea_output = 'escape')
std::string DecodeEscapedBytea(std::string_view text) {
	std::string result;
	for (idx_t i = 0; i < text.size(); i++) {
		if (text[i] == '\\' && i + 1 < text.size()) {
			if (text[i + 1] == '\\') {
				result.push_back('\\');
				i++;
				continue;
			}
			if (i + 3 < text.size()) {
				int value = (text[i + 1] - '0') * 64 + (text[i + 2] - '0') * 8 + (text[i + 3] - '0');
				result.push_back(static_cast<char>(value));
				i += 3;
				continue;
			}
		}
		result.push_back(text[i]);
	}
	return result;
}

struct TextElement {
	std::string text;
	bool quoted = false;
};

//! The elements of an array ({...}) or a composite value ((...)) in the text format
std::vector<TextElement> SplitNested(std::string_view text, char start, char end) {
	if (text.empty() || text.front() != start || text.back() != end) {
		ThrowError(ErrorCode::INVALID_INPUT, std::string("Invalid Postgres list - expected ") + start + "..." + end +
		                                         " - got " + std::string(text));
	}
	std::vector<TextElement> result;
	bool quoted = false;
	bool was_quoted = false;
	std::vector<char> delims;
	std::string current;
	bool has_element = false;
	for (idx_t i = 1; i + 1 < text.size(); i++) {
		auto c = text[i];
		if (quoted) {
			if (c == '"') {
				if (start == '(' && i + 1 < text.size() && text[i + 1] == '"') {
					current += '"';
					i++;
				} else {
					quoted = false;
				}
			} else if (c == '\\') {
				if (i + 1 < text.size()) {
					current += text[i + 1];
				}
				i++;
			} else {
				current += c;
			}
			continue;
		}
		switch (c) {
		case '{':
			delims.push_back('}');
			current += c;
			break;
		case '(':
			delims.push_back(')');
			current += c;
			break;
		case '}':
		case ')':
			if (delims.empty() || delims.back() != c) {
				ThrowError(ErrorCode::INVALID_INPUT,
				           "Failed to convert list " + std::string(text) + " - mismatch in brackets");
			}
			delims.pop_back();
			current += c;
			break;
		case '"':
			quoted = true;
			was_quoted = true;
			break;
		case ',':
			if (!delims.empty()) {
				current += c;
				break;
			}
			result.push_back({std::move(current), was_quoted});
			current.clear();
			was_quoted = false;
			has_element = false;
			continue;
		default:
			current += c;
			break;
		}
		has_element = true;
	}
	if (has_element || was_quoted || !result.empty()) {
		result.push_back({std::move(current), was_quoted});
	}
	return result;
}

std::vector<double> ExtractNumbers(std::string_view text) {
	std::vector<double> result;
	std::string current;
	auto flush = [&]() {
		if (!current.empty()) {
			result.push_back(std::strtod(current.c_str(), nullptr));
			current.clear();
		}
	};
	for (auto c : text) {
		if (std::isdigit(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E') {
			current += c;
		} else {
			flush();
		}
	}
	flush();
	return result;
}

} // namespace

void ParseTextValue(Factory &factory, VectorSink &sink, std::string_view text, idx_t row, bool numeric_nan_as_null) {
	auto &type = *sink.type;
	switch (type.id) {
	case LogicalTypeId::VARCHAR: {
		if (type.info == PgTypeAnnotation::FIXED_LENGTH_CHAR) {
			while (!text.empty() && text.back() == ' ') {
				text.remove_suffix(1);
			}
		}
		sink.vec.AssignString(row, text);
		break;
	}
	case LogicalTypeId::BLOB: {
		if (type.info == PgTypeAnnotation::HEX_BLOB) {
			sink.vec.AssignString(row, DecodeHex(text));
		} else if (text.size() >= 2 && text[0] == '\\' && text[1] == 'x') {
			sink.vec.AssignString(row, DecodeHex(text.substr(2)));
		} else {
			sink.vec.AssignString(row, DecodeEscapedBytea(text));
		}
		break;
	}
	case LogicalTypeId::GEOMETRY:
		sink.vec.AssignString(row, DecodeHex(text));
		break;
	case LogicalTypeId::BIGINT:
		if (type.info == PgTypeAnnotation::CTID) {
			auto numbers = ExtractNumbers(text);
			if (numbers.size() != 2) {
				ThrowError(ErrorCode::INVALID_INPUT, "CTID mismatch - expected (page_index, row_in_page)");
			}
			sink.Data<int64_t>()[row] = (static_cast<int64_t>(numbers[0]) << 16LL) + static_cast<int64_t>(numbers[1]);
			break;
		}
		sink.Data<int64_t>()[row] = std::strtoll(std::string(text).c_str(), nullptr, 10);
		break;
	case LogicalTypeId::ENUM: {
		auto entry = type.enum_index.find(std::string(text));
		if (entry == type.enum_index.end()) {
			ThrowError(ErrorCode::IO, "Could not map ENUM value " + std::string(text));
		}
		switch (sink.physical) {
		case LogicalTypeId::UTINYINT:
			sink.Data<uint8_t>()[row] = static_cast<uint8_t>(entry->second);
			break;
		case LogicalTypeId::USMALLINT:
			sink.Data<uint16_t>()[row] = static_cast<uint16_t>(entry->second);
			break;
		default:
			sink.Data<uint32_t>()[row] = entry->second;
			break;
		}
		break;
	}
	case LogicalTypeId::LIST: {
		auto &entry = sink.Data<list_entry_t>()[row];
		if (type.info != PgTypeAnnotation::STANDARD) {
			auto numbers = ExtractNumbers(text);
			auto offset = sink.ReserveChildren(numbers.size());
			entry.offset = offset;
			entry.length = numbers.size();
			for (idx_t i = 0; i < numbers.size(); i++) {
				sink.children[0].Data<double>()[offset + i] = numbers[i];
				sink.children[0].SetValid(offset + i);
			}
			break;
		}
		auto elements = SplitNested(text, '{', '}');
		auto offset = sink.ReserveChildren(elements.size());
		entry.offset = offset;
		entry.length = elements.size();
		for (idx_t i = 0; i < elements.size(); i++) {
			if (!elements[i].quoted && elements[i].text == "NULL") {
				sink.children[0].SetNull(offset + i);
				continue;
			}
			ParseTextValue(factory, sink.children[0], elements[i].text, offset + i, numeric_nan_as_null);
		}
		break;
	}
	case LogicalTypeId::STRUCT: {
		if (type.info == PgTypeAnnotation::GEOM_POINT) {
			auto numbers = ExtractNumbers(text);
			if (numbers.size() != 2) {
				ThrowError(ErrorCode::INVALID_INPUT, "Invalid Postgres point " + std::string(text));
			}
			for (idx_t c = 0; c < 2; c++) {
				sink.children[c].Data<double>()[row] = numbers[c];
				sink.children[c].SetValid(row);
			}
			break;
		}
		auto elements = SplitNested(text, '(', ')');
		if (elements.size() != sink.children.size()) {
			ThrowError(ErrorCode::INVALID_INPUT, "Mismatch in data for parsing struct - expected " +
			                                         std::to_string(sink.children.size()) + " columns but got " +
			                                         std::to_string(elements.size()));
		}
		for (idx_t c = 0; c < elements.size(); c++) {
			if (!elements[c].quoted && elements[c].text.empty()) {
				sink.children[c].SetNull(row);
				continue;
			}
			ParseTextValue(factory, sink.children[c], elements[c].text, row, numeric_nan_as_null);
		}
		break;
	}
	case LogicalTypeId::DECIMAL:
		if (text == "NaN" || text == "Infinity" || text == "-Infinity") {
			if (numeric_nan_as_null) {
				sink.SetNull(row);
				return;
			}
			ThrowError(ErrorCode::INVALID_INPUT, "Unsupported NUMERIC value: " + std::string(text));
		}
		sink.vec.SetValue(row, Value::Create(factory, varchar_t(text)).Cast(factory, type.ToLogicalType(factory)));
		break;
	default:
		sink.vec.SetValue(row, Value::Create(factory, varchar_t(text)).Cast(factory, type.ToLogicalType(factory)));
		break;
	}
	sink.SetValid(row);
}

} // namespace postgres_scanner
