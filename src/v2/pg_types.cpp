#include "pg_types.hpp"

#include "pg_type_oids.hpp"

namespace postgres_scanner {

//===--------------------------------------------------------------------===//
// PgType
//===--------------------------------------------------------------------===//
PgType PgType::Simple(LogicalTypeId id, std::string sql, PgTypeAnnotation info) {
	PgType result;
	result.id = id;
	result.sql = std::move(sql);
	result.info = info;
	return result;
}

PgType PgType::List(PgType child) {
	PgType result;
	result.id = LogicalTypeId::LIST;
	result.sql = child.sql + "[]";
	result.children.push_back(std::move(child));
	return result;
}

PgType PgType::Struct(std::vector<std::string> names, std::vector<PgType> children) {
	PgType result;
	result.id = LogicalTypeId::STRUCT;
	result.sql = "STRUCT(";
	for (idx_t i = 0; i < names.size(); i++) {
		result.sql += (i == 0 ? "" : ", ") + RenderQuotedIdentifier(names[i]) + " " + children[i].sql;
	}
	result.sql += ")";
	result.child_names = std::move(names);
	result.children = std::move(children);
	return result;
}

PgType PgType::Enum(std::vector<std::string> values) {
	PgType result;
	result.id = LogicalTypeId::ENUM;
	result.sql = "ENUM(";
	for (idx_t i = 0; i < values.size(); i++) {
		result.sql += (i == 0 ? "" : ", ") + pgutil::DuckLiteral(values[i]);
		result.enum_index[values[i]] = static_cast<uint32_t>(i);
	}
	result.sql += ")";
	result.enum_values = std::move(values);
	return result;
}

PgType PgType::Decimal(uint8_t width, uint8_t scale) {
	PgType result;
	result.id = LogicalTypeId::DECIMAL;
	result.width = width;
	result.scale = scale;
	result.sql = "DECIMAL(" + std::to_string(width) + "," + std::to_string(scale) + ")";
	return result;
}

LogicalTypeId PgType::InternalType() const {
	if (id == LogicalTypeId::DECIMAL) {
		if (width <= 4) {
			return LogicalTypeId::SMALLINT;
		}
		if (width <= 9) {
			return LogicalTypeId::INTEGER;
		}
		if (width <= 18) {
			return LogicalTypeId::BIGINT;
		}
		return LogicalTypeId::HUGEINT;
	}
	if (id == LogicalTypeId::ENUM) {
		if (enum_values.size() <= 255) {
			return LogicalTypeId::UTINYINT;
		}
		if (enum_values.size() <= 65535) {
			return LogicalTypeId::USMALLINT;
		}
		return LogicalTypeId::UINTEGER;
	}
	return id;
}

bool PgType::ContainsCastToVarchar() const {
	if (info == PgTypeAnnotation::CAST_TO_VARCHAR) {
		return true;
	}
	for (auto &child : children) {
		if (child.ContainsCastToVarchar()) {
			return true;
		}
	}
	return false;
}

LogicalType PgType::ToLogicalType(Factory &factory) const {
	return factory.ParseType(sql);
}

PgTypeConfig PgTypeConfig::FromContext(Context &context) {
	PgTypeConfig result;
	result.array_as_varchar = BooleanSetting(context, "pg_array_as_varchar", false);
	result.numeric_as_varchar = BooleanSetting(context, "pg_numeric_as_varchar", false);
	result.numeric_nan_as_null = BooleanSetting(context, "pg_numeric_nan_as_null", false);
	return result;
}

//===--------------------------------------------------------------------===//
// Postgres -> DuckDB
//===--------------------------------------------------------------------===//
std::string DataTypeToTypeName(const std::string &data_type) {
	auto type_name = pgutil::Lower(data_type);
	static const std::pair<const char *, const char *> NAMES[] = {
	    {"boolean", "bool"},
	    {"smallint", "int2"},
	    {"integer", "int4"},
	    {"bigint", "int8"},
	    {"real", "float4"},
	    {"double precision", "float8"},
	    {"character varying", "varchar"},
	    {"character", "bpchar"},
	    {"\"char\"", "char"},
	    {"time without time zone", "time"},
	    {"time with time zone", "timetz"},
	    {"timestamp without time zone", "timestamp"},
	    {"timestamp with time zone", "timestamptz"},
	    {"bit varying", "varbit"},
	    {"binary varying", "varbyte"},
	    {"interval year to month", "intervaly2m"},
	    {"interval day to second", "intervald2s"},
	};
	for (auto &entry : NAMES) {
		if (type_name == entry.first) {
			return entry.second;
		}
	}
	return data_type;
}

static uint32_t TypeNameToPostgresOid(const std::string &type_name) {
	static const std::pair<const char *, uint32_t> OIDS[] = {
	    {"bool", BOOLOID},
	    {"int2", INT2OID},
	    {"int4", INT4OID},
	    {"int8", INT8OID},
	    {"float4", FLOAT4OID},
	    {"float8", FLOAT8OID},
	    {"varchar", VARCHAROID},
	    {"text", TEXTOID},
	    {"bytea", BYTEAOID},
	    {"date", DATEOID},
	    {"time", TIMEOID},
	    {"timestamp", TIMESTAMPOID},
	    {"timestamptz", TIMESTAMPTZOID},
	    {"interval", INTERVALOID},
	    {"timetz", TIMETZOID},
	    {"bit", BITOID},
	    {"uuid", UUIDOID},
	};
	for (auto &entry : OIDS) {
		if (type_name == entry.first) {
			return entry.second;
		}
	}
	return 0;
}

static bool TryRedshiftType(const PgTypeData &type_info, PgType &result) {
	auto &name = type_info.type_name;
	if (name == "geometry") {
		result = PgType::Simple(LogicalTypeId::GEOMETRY, "GEOMETRY");
	} else if (name == "geography") {
		result = PgType::Simple(LogicalTypeId::GEOMETRY, "GEOMETRY('EPSG:4326')");
	} else if (name == "intervaly2m") {
		result = PgType::Simple(LogicalTypeId::INTERVAL, "INTERVAL", PgTypeAnnotation::INTERVAL_YEAR_TO_MONTH);
	} else if (name == "intervald2s") {
		result = PgType::Simple(LogicalTypeId::INTERVAL, "INTERVAL", PgTypeAnnotation::INTERVAL_DAY_TO_SECOND);
	} else if (name == "varbyte") {
		result = PgType::Simple(LogicalTypeId::BLOB, "BLOB", PgTypeAnnotation::HEX_BLOB);
	} else if (name == "super") {
		result = PgType::Simple(LogicalTypeId::VARCHAR, "JSON");
	} else if (name == "hllsketch") {
		result = PgType::Simple(LogicalTypeId::VARCHAR, "JSON", PgTypeAnnotation::TEXT_PROTOCOL_ONLY);
	} else {
		return false;
	}
	return true;
}

PgType PostgresTypeToDuckDB(const PgTypeConfig &config, const PgTypeData &type_info, const PgCustomTypeLookup &lookup) {
	auto &name = type_info.type_name;
	if (type_info.redshift) {
		PgType result;
		if (TryRedshiftType(type_info, result)) {
			return result;
		}
	}
	if (pgutil::StartsWith(name, "_")) {
		if (config.array_as_varchar) {
			return PgType::Simple(LogicalTypeId::VARCHAR, "VARCHAR", PgTypeAnnotation::CAST_TO_VARCHAR);
		}
		idx_t dimensions = type_info.array_dimensions <= 0 ? 1 : static_cast<idx_t>(type_info.array_dimensions);
		PgTypeData child_info;
		child_info.type_name = name.substr(1);
		child_info.type_modifier = type_info.type_modifier;
		child_info.type_schema = type_info.type_schema;
		child_info.redshift = type_info.redshift;
		auto child = PostgresTypeToDuckDB(config, child_info, lookup);
		if (child.id == LogicalTypeId::GEOMETRY) {
			// the arrays of PostGIS types are read as their text
			return PgType::Simple(LogicalTypeId::VARCHAR, "VARCHAR", PgTypeAnnotation::CAST_TO_VARCHAR);
		}
		if (child.oid == 0) {
			child.oid = TypeNameToPostgresOid(child_info.type_name);
		}
		for (idx_t i = 1; i < dimensions; i++) {
			child = PgType::List(std::move(child));
		}
		return PgType::List(std::move(child));
	}
	if (name == "bool") {
		return PgType::Simple(LogicalTypeId::BOOLEAN, "BOOLEAN");
	} else if (name == "int2") {
		return PgType::Simple(LogicalTypeId::SMALLINT, "SMALLINT");
	} else if (name == "int4") {
		return PgType::Simple(LogicalTypeId::INTEGER, "INTEGER");
	} else if (name == "int8") {
		return PgType::Simple(LogicalTypeId::BIGINT, "BIGINT");
	} else if (name == "oid") {
		return PgType::Simple(LogicalTypeId::UINTEGER, "UINTEGER");
	} else if (name == "float4") {
		return PgType::Simple(LogicalTypeId::FLOAT, "FLOAT");
	} else if (name == "float8") {
		return PgType::Simple(LogicalTypeId::DOUBLE, "DOUBLE");
	} else if (name == "numeric") {
		auto modifier = type_info.type_modifier - 4;
		int64_t width = (modifier >> 16) & 0xffff;
		int64_t scale = ((modifier & 0x7ff) ^ 1024) - 1024;
		if (type_info.type_modifier == -1 || width < 0 || scale < 0 || width > 38 || width == 0 || scale > width) {
			if (config.numeric_as_varchar) {
				return PgType::Simple(LogicalTypeId::VARCHAR, "VARCHAR", PgTypeAnnotation::CAST_TO_VARCHAR);
			}
			return PgType::Simple(LogicalTypeId::DOUBLE, "DOUBLE", PgTypeAnnotation::NUMERIC_AS_DOUBLE);
		}
		return PgType::Decimal(static_cast<uint8_t>(width), static_cast<uint8_t>(scale));
	} else if (name == "char" || name == "bpchar") {
		return PgType::Simple(LogicalTypeId::VARCHAR, "VARCHAR", PgTypeAnnotation::FIXED_LENGTH_CHAR);
	} else if (name == "varchar" || name == "text" || name == "json") {
		return PgType::Simple(LogicalTypeId::VARCHAR, "VARCHAR");
	} else if (name == "jsonb") {
		return PgType::Simple(LogicalTypeId::VARCHAR, "VARCHAR", PgTypeAnnotation::JSONB);
	} else if (name == "geometry") {
		if (type_info.type_modifier > 0) {
			auto srid = static_cast<int32_t>((static_cast<uint32_t>(type_info.type_modifier) & 0x0FFFFF00u) >> 8);
			if (srid > 0) {
				return PgType::Simple(LogicalTypeId::GEOMETRY, "GEOMETRY('EPSG:" + std::to_string(srid) + "')");
			}
		}
		return PgType::Simple(LogicalTypeId::GEOMETRY, "GEOMETRY");
	} else if (name == "date") {
		return PgType::Simple(LogicalTypeId::DATE, "DATE");
	} else if (name == "bytea") {
		return PgType::Simple(LogicalTypeId::BLOB, "BLOB");
	} else if (name == "time") {
		return PgType::Simple(LogicalTypeId::TIME, "TIME");
	} else if (name == "timetz") {
		return PgType::Simple(LogicalTypeId::TIME_TZ, "TIME WITH TIME ZONE");
	} else if (name == "timestamp") {
		return PgType::Simple(LogicalTypeId::TIMESTAMP, "TIMESTAMP");
	} else if (name == "timestamptz") {
		return PgType::Simple(LogicalTypeId::TIMESTAMP_TZ, "TIMESTAMP WITH TIME ZONE");
	} else if (name == "interval") {
		return PgType::Simple(LogicalTypeId::INTERVAL, "INTERVAL");
	} else if (name == "uuid") {
		return PgType::Simple(LogicalTypeId::UUID, "UUID");
	} else if (name == "point") {
		auto result = PgType::Struct({"x", "y"}, {PgType::Simple(LogicalTypeId::DOUBLE, "DOUBLE"),
		                                          PgType::Simple(LogicalTypeId::DOUBLE, "DOUBLE")});
		result.info = PgTypeAnnotation::GEOM_POINT;
		return result;
	}
	static const std::pair<const char *, PgTypeAnnotation> GEOMETRIC[] = {
	    {"line", PgTypeAnnotation::GEOM_LINE},       {"lseg", PgTypeAnnotation::GEOM_LINE_SEGMENT},
	    {"box", PgTypeAnnotation::GEOM_BOX},         {"path", PgTypeAnnotation::GEOM_PATH},
	    {"polygon", PgTypeAnnotation::GEOM_POLYGON}, {"circle", PgTypeAnnotation::GEOM_CIRCLE},
	};
	for (auto &entry : GEOMETRIC) {
		if (name == entry.first) {
			auto result = PgType::List(PgType::Simple(LogicalTypeId::DOUBLE, "DOUBLE"));
			result.info = entry.second;
			return result;
		}
	}
	if (lookup && !type_info.type_schema.empty()) {
		auto custom = lookup(type_info.type_schema, name);
		if (custom) {
			return *custom;
		}
	}
	return PgType::Simple(LogicalTypeId::VARCHAR, "VARCHAR", PgTypeAnnotation::CAST_TO_VARCHAR);
}

static std::string PostgresOidToName(uint32_t oid) {
	switch (oid) {
	case BOOLOID:
		return "bool";
	case INT2OID:
		return "int2";
	case INT4OID:
		return "int4";
	case INT8OID:
		return "int8";
	case OIDOID:
		return "oid";
	case FLOAT4OID:
		return "float4";
	case FLOAT8OID:
		return "float8";
	case CHAROID:
	case BPCHAROID:
		return "char";
	case TEXTOID:
	case VARCHAROID:
	case NAMEOID:
		return "varchar";
	case JSONOID:
		return "json";
	case BYTEAOID:
		return "bytea";
	case DATEOID:
		return "date";
	case TIMEOID:
		return "time";
	case TIMESTAMPOID:
		return "timestamp";
	case INTERVALOID:
		return "interval";
	case TIMETZOID:
		return "timetz";
	case TIMESTAMPTZOID:
		return "timestamptz";
	case UUIDOID:
		return "uuid";
	case NUMERICOID:
		return "numeric";
	case JSONBOID:
		return "jsonb";
	case BOOLARRAYOID:
		return "_bool";
	case CHARARRAYOID:
	case BPCHARARRAYOID:
		return "_char";
	case INT8ARRAYOID:
		return "_int8";
	case INT2ARRAYOID:
		return "_int2";
	case INT4ARRAYOID:
		return "_int4";
	case FLOAT4ARRAYOID:
		return "_float4";
	case FLOAT8ARRAYOID:
		return "_float8";
	case TEXTARRAYOID:
	case VARCHARARRAYOID:
		return "_varchar";
	case JSONARRAYOID:
		return "_json";
	case JSONBARRAYOID:
		return "_jsonb";
	case NUMERICARRAYOID:
		return "_numeric";
	case UUIDARRAYOID:
		return "_uuid";
	case DATEARRAYOID:
		return "_date";
	case TIMEARRAYOID:
		return "_time";
	case TIMESTAMPARRAYOID:
		return "_timestamp";
	case TIMESTAMPTZARRAYOID:
		return "_timestamptz";
	case INTERVALARRAYOID:
		return "_interval";
	case TIMETZARRAYOID:
		return "_timetz";
	default:
		return "unsupported_type";
	}
}

PgType PostgresOidToDuckDB(const PgTypeConfig &config, uint32_t oid, int typmod) {
	PgTypeData info;
	info.type_name = PostgresOidToName(oid);
	info.type_modifier = typmod;
	auto result = PostgresTypeToDuckDB(config, info, nullptr);
	if (result.oid == 0) {
		result.oid = oid;
	}
	return result;
}

//! Redshift describes the GEOMETRY columns of a query with another OID than its catalog has
static uint32_t NormalizeRedshiftOid(uint32_t oid) {
	return oid == 3999 ? 3000 : oid;
}

bool ColumnTypeMatches(bool redshift, const PgTypeConfig &config, const PgColumnType &described,
                       const PgColumnType &expected, const PgType &expected_type) {
	if (expected_type.info == PgTypeAnnotation::CAST_TO_VARCHAR) {
		// Postgres casts the values to VARCHAR, whatever their type is
		return true;
	}
	bool same_oid = redshift ? NormalizeRedshiftOid(described.oid) == NormalizeRedshiftOid(expected.oid)
	                         : described.oid == expected.oid;
	if (same_oid && described.type_modifier == expected.type_modifier) {
		return true;
	}
	// another type is fine when it is read in the same way, e.g. VARCHAR(10) and TEXT
	PgTypeData type_data;
	type_data.type_name = PostgresOidToName(described.oid);
	type_data.type_modifier = described.type_modifier;
	type_data.redshift = redshift;
	auto type = PostgresTypeToDuckDB(config, type_data, nullptr);
	if (expected.oid == 0 && type.info == PgTypeAnnotation::CAST_TO_VARCHAR) {
		// neither type is known by its OID: a column of a user-defined type (or of an array of it)
		switch (expected_type.id) {
		case LogicalTypeId::ENUM:
		case LogicalTypeId::STRUCT:
		case LogicalTypeId::LIST:
		case LogicalTypeId::GEOMETRY:
			return true;
		default:
			return false;
		}
	}
	if (type.info != expected_type.info) {
		return false;
	}
	// the number of dimensions of an array is not a part of its type in Postgres: compare the types of the elements
	const PgType *element = &type;
	const PgType *expected_element = &expected_type;
	if (type.id == LogicalTypeId::LIST && expected_type.id == LogicalTypeId::LIST) {
		while (element->id == LogicalTypeId::LIST && !element->children.empty()) {
			element = &element->children[0];
		}
		while (expected_element->id == LogicalTypeId::LIST && !expected_element->children.empty()) {
			expected_element = &expected_element->children[0];
		}
	}
	if (element->info != expected_element->info) {
		return false;
	}
	if (element->id == LogicalTypeId::VARCHAR && expected_element->id == LogicalTypeId::VARCHAR) {
		// a column that was created by DuckDB can have an alias (JSON)
		return true;
	}
	return element->id == expected_element->id && element->sql == expected_element->sql;
}

//===--------------------------------------------------------------------===//
// DuckDB -> Postgres
//===--------------------------------------------------------------------===//
bool HasAlias(const LogicalType &type) {
	auto name = type.GetName();
	switch (type.GetTypeId()) {
	case LogicalTypeId::DECIMAL:
		return name != "DECIMAL";
	case LogicalTypeId::ENUM:
		return name != "ENUM";
	case LogicalTypeId::STRUCT:
		return name != "STRUCT";
	case LogicalTypeId::LIST:
		return name != "LIST";
	case LogicalTypeId::GEOMETRY:
		return name != "GEOMETRY";
	case LogicalTypeId::MAP:
		return name != "MAP";
	case LogicalTypeId::UNION:
		return name != "UNION";
	case LogicalTypeId::ARRAY:
		return name != "ARRAY";
	default:
		return name != type.ToText();
	}
}

int32_t GeometrySRID(const LogicalType &type) {
	auto text = type.ToText();
	auto pos = text.find("EPSG:");
	if (pos == std::string::npos) {
		return 0;
	}
	pos += 5;
	int64_t srid = 0;
	bool has_digit = false;
	while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
		srid = srid * 10 + (text[pos] - '0');
		has_digit = true;
		if (srid > 1000000000) {
			return 0;
		}
		pos++;
	}
	return has_digit ? static_cast<int32_t>(srid) : 0;
}

std::string DuckDBTypeToPostgres(const LogicalType &type) {
	auto id = type.GetTypeId();
	if (id == LogicalTypeId::GEOMETRY) {
		auto srid = GeometrySRID(type);
		if (srid > 0) {
			return "geometry(Geometry, " + std::to_string(srid) + ")";
		}
	}
	if (HasAlias(type)) {
		return std::string(type.GetName());
	}
	switch (id) {
	case LogicalTypeId::GEOMETRY:
		return "GEOMETRY";
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return "BIGINT";
	case LogicalTypeId::UBIGINT:
		return "DECIMAL(20,0)";
	case LogicalTypeId::FLOAT:
		return "REAL";
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::HUGEINT:
		return "FLOAT";
	case LogicalTypeId::DECIMAL:
		return "DECIMAL(" + std::to_string(type.GetDecimalWidth()) + "," + std::to_string(type.GetDecimalScale()) + ")";
	case LogicalTypeId::BLOB:
		return "BYTEA";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIME:
		return "TIME";
	case LogicalTypeId::TIME_TZ:
		return "TIME WITH TIME ZONE";
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
		return "TIMESTAMP";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "TIMESTAMP WITH TIME ZONE";
	case LogicalTypeId::INTERVAL:
		return "INTERVAL";
	case LogicalTypeId::UUID:
		return "UUID";
	case LogicalTypeId::VARCHAR:
		return "VARCHAR";
	case LogicalTypeId::LIST:
		return DuckDBTypeToPostgres(type.GetListChildType()) + "[]";
	case LogicalTypeId::ENUM:
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "Enums in Postgres must be named - unnamed enums are not supported. "
		                                       "Use CREATE TYPE to create a named enum.");
	case LogicalTypeId::STRUCT:
		ThrowError(ErrorCode::NOT_IMPLEMENTED,
		           "Composite types in Postgres must be named - unnamed composite types are not supported. Use CREATE "
		           "TYPE to create a named composite type.");
	case LogicalTypeId::MAP:
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "MAP type not supported in Postgres");
	case LogicalTypeId::UNION:
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "UNION type not supported in Postgres");
	default:
		return "VARCHAR";
	}
}

LogicalType PostgresWriteType(Factory &factory, const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::ENUM:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::DATE:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::INTERVAL:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::UUID:
	case LogicalTypeId::VARCHAR:
		return type.Copy();
	case LogicalTypeId::GEOMETRY:
		// written as WKB, with the SRID of the type added
		return factory.ParseType("BLOB");
	case LogicalTypeId::LIST: {
		auto child = PostgresWriteType(factory, type.GetListChildType());
		return factory.ParseType(child.ToText() + "[]");
	}
	case LogicalTypeId::STRUCT: {
		std::string sql = "STRUCT(";
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			sql += (i == 0 ? "" : ", ") + RenderQuotedIdentifier(type.GetStructChildName(i)) + " " +
			       PostgresWriteType(factory, type.GetStructChildType(i)).ToText();
		}
		return factory.ParseType(sql + ")");
	}
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
		return factory.ParseType("TIMESTAMP");
	case LogicalTypeId::TINYINT:
		return factory.ParseType("SMALLINT");
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return factory.ParseType("BIGINT");
	case LogicalTypeId::UBIGINT:
		return factory.ParseType("DECIMAL(20,0)");
	case LogicalTypeId::HUGEINT:
		return factory.ParseType("DOUBLE");
	default:
		return factory.ParseType("VARCHAR");
	}
}

uint32_t PostgresOidOf(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::BOOLEAN:
		return BOOLOID;
	case LogicalTypeId::SMALLINT:
		return INT2OID;
	case LogicalTypeId::INTEGER:
		return INT4OID;
	case LogicalTypeId::BIGINT:
		return INT8OID;
	case LogicalTypeId::FLOAT:
		return FLOAT4OID;
	case LogicalTypeId::DOUBLE:
		return FLOAT8OID;
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::ENUM:
		return VARCHAROID;
	case LogicalTypeId::BLOB:
		return BYTEAOID;
	case LogicalTypeId::DATE:
		return DATEOID;
	case LogicalTypeId::TIME:
		return TIMEOID;
	case LogicalTypeId::TIMESTAMP:
		return TIMESTAMPOID;
	case LogicalTypeId::INTERVAL:
		return INTERVALOID;
	case LogicalTypeId::TIME_TZ:
		return TIMETZOID;
	case LogicalTypeId::TIMESTAMP_TZ:
		return TIMESTAMPTZOID;
	case LogicalTypeId::UUID:
		return UUIDOID;
	case LogicalTypeId::DECIMAL:
		return NUMERICOID;
	default:
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "Unsupported type for Postgres array copy");
	}
}

bool BinaryCopySupported(const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::LIST:
		return BinaryCopySupported(type.GetListChildType());
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			if (!BinaryCopySupported(type.GetStructChildType(i))) {
				return false;
			}
		}
		return true;
	default:
		return true;
	}
}

} // namespace postgres_scanner
