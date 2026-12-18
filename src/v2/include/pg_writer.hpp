//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_writer.hpp
//
// Writes DuckDB chunks as the data of a COPY ... FROM STDIN, in the binary or
// the text format.
//===----------------------------------------------------------------------===//

#pragma once

#include "pg_connection.hpp"
#include "pg_types.hpp"

namespace postgres_scanner {

enum class PgCopyFormat { BINARY, TEXT };

struct PgCopyState {
	PgCopyFormat format = PgCopyFormat::BINARY;
	bool has_null_byte_replacement = false;
	std::string null_byte_replacement;

	static PgCopyState FromContext(Context &context, PgCopyFormat format);
};

//! A column of a chunk to write, with what writing its values needs
struct WriteColumn {
	WriteColumn(Vector vec, int32_t srid = 0);

	Vector vec;
	VectorView view;
	LogicalTypeId id;
	LogicalTypeId physical = LogicalTypeId::INVALID;
	uint8_t scale = 0;
	//! GEOMETRY written as WKB (BLOB): the SRID of the column, written as EWKB
	int32_t srid = 0;
	std::vector<std::string> enum_values;
	//! LIST: the OID of the elements
	uint32_t element_oid = 0;
	//! STRUCT: the OID of each field
	std::vector<uint32_t> field_oids;
	std::vector<WriteColumn> children;
};

class PgCopyWriter {
public:
	explicit PgCopyWriter(const PgCopyState &state) : state(state) {
	}

	//! The COPY statement for a table and its columns
	static std::string CopyQuery(const std::string &schema_name, const std::string &table_name,
	                             const std::vector<std::string> &column_names, PgCopyFormat format);

	void WriteHeader();
	void WriteFooter();
	//! Writes rows [offset, offset + count) of the columns
	void WriteRows(Factory &factory, std::vector<WriteColumn> &columns, idx_t offset, idx_t count);

	//! Sends what was written and clears it
	void Flush(Context *context, PGConnection &connection);
	//! The text format: a value of a column, and a string field
	void WriteTextValue(Factory &factory, WriteColumn &column, idx_t row);
	void WriteTextString(std::string_view text);

	std::string buffer;

private:
	template <class T>
	void WriteRawInteger(T value);
	template <class T>
	void WriteInteger(T value) {
		WriteRawInteger<int32_t>(sizeof(T));
		WriteRawInteger<T>(value);
	}
	void WriteBinaryValue(WriteColumn &column, idx_t row);
	void WriteArray(WriteColumn &column, idx_t row, const std::vector<uint32_t> &dimensions, idx_t depth, idx_t count);
	void WriteRawBlob(std::string_view value);
	void WriteVarchar(std::string_view value);
	void WriteGeometry(std::string_view value, int32_t srid);
	template <class T>
	void WriteDecimal(T value, uint16_t scale);

	void WriteTextChar(char c);

private:
	const PgCopyState &state;
};

//! The Postgres text of a value, as COPY reads it (before the COPY escaping)
std::string PostgresText(const Value &value, int32_t srid, bool nested);

} // namespace postgres_scanner
