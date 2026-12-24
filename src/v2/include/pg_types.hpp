//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_types.hpp
//
// How Postgres types map to DuckDB types, in both directions. A type is
// described by a copyable PgType that holds the DuckDB type as SQL text, so
// that it can be kept in catalog entries and bind data.
//===----------------------------------------------------------------------===//

#pragma once

#include "pg_common.hpp"

#include <functional>
#include <unordered_map>

namespace postgres_scanner {

enum class PgTypeAnnotation : uint8_t {
	STANDARD,
	CAST_TO_VARCHAR,
	NUMERIC_AS_DOUBLE,
	CTID,
	JSONB,
	FIXED_LENGTH_CHAR,
	GEOM_POINT,
	GEOM_LINE,
	GEOM_LINE_SEGMENT,
	GEOM_BOX,
	GEOM_PATH,
	GEOM_POLYGON,
	GEOM_CIRCLE,
	TEXT_PROTOCOL_ONLY,
	HEX_BLOB,
	INTERVAL_YEAR_TO_MONTH,
	INTERVAL_DAY_TO_SECOND,
};

struct PgType {
	//! The DuckDB type
	LogicalTypeId id = LogicalTypeId::VARCHAR;
	//! The DuckDB type as SQL, which Factory::ParseType reads
	std::string sql = "VARCHAR";
	PgTypeAnnotation info = PgTypeAnnotation::STANDARD;
	//! The OID of the Postgres type, 0 when it is not known
	uint32_t oid = 0;
	//! DECIMAL
	uint8_t width = 0;
	uint8_t scale = 0;
	//! ENUM: the values, and the index of each
	std::vector<std::string> enum_values;
	std::unordered_map<std::string, uint32_t> enum_index;
	//! STRUCT: the field names; LIST and STRUCT: the children
	std::vector<std::string> child_names;
	std::vector<PgType> children;

	//! The physical type DuckDB stores a DECIMAL or ENUM in
	LogicalTypeId InternalType() const;
	bool ContainsCastToVarchar() const;
	LogicalType ToLogicalType(Factory &factory) const;

	static PgType Simple(LogicalTypeId id, std::string sql, PgTypeAnnotation info = PgTypeAnnotation::STANDARD);
	static PgType List(PgType child);
	static PgType Struct(std::vector<std::string> names, std::vector<PgType> children);
	static PgType Enum(std::vector<std::string> values);
	static PgType Decimal(uint8_t width, uint8_t scale);
};

struct PgTypeConfig {
	bool array_as_varchar = false;
	bool numeric_as_varchar = false;
	bool numeric_nan_as_null = false;

	static PgTypeConfig FromContext(Context &context);
};

//! What describes a column type in the Postgres catalog
struct PgTypeData {
	std::string type_name;
	std::string type_schema;
	int64_t type_modifier = -1;
	int64_t array_dimensions = 0;
	bool redshift = false;
};

//! The type of a table column within Postgres (pg_attribute), as it was when the table was loaded into the catalog
struct PgColumnType {
	//! 0 if not known: the table was loaded from the information_schema, or it is a Redshift late-binding view
	uint32_t oid = 0;
	int64_t type_modifier = -1;
};

//! Finds a custom type (enum or composite) of a schema, nothing if there is none
using PgCustomTypeLookup = std::function<const PgType *(const std::string &schema, const std::string &name)>;

PgType PostgresTypeToDuckDB(const PgTypeConfig &config, const PgTypeData &type_info, const PgCustomTypeLookup &lookup);
//! The type of a column of a query result, from its OID
PgType PostgresOidToDuckDB(const PgTypeConfig &config, uint32_t oid, int typmod);

//! Whether the values of a column that Postgres describes as "described" are read correctly by a scan that was bound
//! with the type of the column when the table was loaded ("expected"), and the type it was mapped to
bool ColumnTypeMatches(bool redshift, const PgTypeConfig &config, const PgColumnType &described,
                       const PgColumnType &expected, const PgType &expected_type);

//! The Postgres type of a DuckDB type for CREATE TABLE and casts, e.g. "BIGINT" or "VARCHAR[]"
std::string DuckDBTypeToPostgres(const LogicalType &type);
//! The DuckDB type values of a DuckDB type are written to Postgres in, e.g. TINYINT is written as SMALLINT
LogicalType PostgresWriteType(Factory &factory, const LogicalType &type);
//! The DuckDB type of a value written as the text of its Postgres type, for types the binary writer does not know
bool BinaryCopySupported(const LogicalType &type);
//! The OID of the element type of an array, for the binary COPY
uint32_t PostgresOidOf(LogicalTypeId id);
//! Whether a type has an alias (e.g. JSON or a named ENUM)
bool HasAlias(const LogicalType &type);
//! The EPSG SRID of a GEOMETRY type, 0 without one
int32_t GeometrySRID(const LogicalType &type);

std::string DataTypeToTypeName(const std::string &data_type);

} // namespace postgres_scanner
