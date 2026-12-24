#include "pg_catalog.hpp"
#include "pg_column_check.hpp"
#include "pg_common.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <set>

namespace postgres_scanner {

using QueryPushdownInput = VirtualDatabase::QueryPushdownInput;

//===--------------------------------------------------------------------===//
// JSON
//===--------------------------------------------------------------------===//
struct JSONValue {
	enum class Kind : uint8_t { NUL, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

	Kind kind = Kind::NUL;
	bool boolean = false;
	//! The text of a string, or of a number as written
	std::string text;
	std::vector<JSONValue> items;
	std::vector<std::pair<std::string, JSONValue>> members;

	//! The member of an object, null when there is none
	const JSONValue *Get(std::string_view key) const;
	//! The text of a string member, empty when there is none
	std::string GetString(std::string_view key) const;
	//! The items of an array member, empty when there is none
	const std::vector<JSONValue> &GetItems(std::string_view key) const;

	static JSONValue Parse(std::string_view json);
};

namespace {

class JSONParser {
public:
	explicit JSONParser(std::string_view json) : json(json) {
	}

	JSONValue ParseDocument() {
		auto result = ParseValue(0);
		SkipWhitespace();
		if (pos != json.size()) {
			Fail();
		}
		return result;
	}

private:
	[[noreturn]] void Fail() const {
		ThrowError(ErrorCode::INTERNAL, "Malformed JSON at offset " + std::to_string(pos));
	}

	void SkipWhitespace() {
		while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' || json[pos] == '\t')) {
			pos++;
		}
	}

	bool Consume(char c) {
		SkipWhitespace();
		if (pos < json.size() && json[pos] == c) {
			pos++;
			return true;
		}
		return false;
	}

	void Expect(char c) {
		if (!Consume(c)) {
			Fail();
		}
	}

	bool ConsumeWord(const char *word) {
		auto length = std::strlen(word);
		if (json.substr(pos, length) == word) {
			pos += length;
			return true;
		}
		return false;
	}

	static void AppendUTF8(std::string &result, uint32_t code) {
		if (code < 0x80) {
			result += static_cast<char>(code);
		} else if (code < 0x800) {
			result += static_cast<char>(0xC0 | (code >> 6));
			result += static_cast<char>(0x80 | (code & 0x3F));
		} else if (code < 0x10000) {
			result += static_cast<char>(0xE0 | (code >> 12));
			result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
			result += static_cast<char>(0x80 | (code & 0x3F));
		} else {
			result += static_cast<char>(0xF0 | (code >> 18));
			result += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
			result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
			result += static_cast<char>(0x80 | (code & 0x3F));
		}
	}

	uint32_t ParseHex4() {
		if (pos + 4 > json.size()) {
			Fail();
		}
		uint32_t code = 0;
		for (idx_t i = 0; i < 4; i++) {
			auto c = json[pos++];
			code <<= 4;
			if (c >= '0' && c <= '9') {
				code |= static_cast<uint32_t>(c - '0');
			} else if (c >= 'a' && c <= 'f') {
				code |= static_cast<uint32_t>(c - 'a' + 10);
			} else if (c >= 'A' && c <= 'F') {
				code |= static_cast<uint32_t>(c - 'A' + 10);
			} else {
				Fail();
			}
		}
		return code;
	}

	std::string ParseString() {
		Expect('"');
		std::string result;
		while (true) {
			if (pos >= json.size()) {
				Fail();
			}
			auto c = json[pos++];
			if (c == '"') {
				return result;
			}
			if (c != '\\') {
				result += c;
				continue;
			}
			if (pos >= json.size()) {
				Fail();
			}
			c = json[pos++];
			switch (c) {
			case '"':
			case '\\':
			case '/':
				result += c;
				break;
			case 'b':
				result += '\b';
				break;
			case 'f':
				result += '\f';
				break;
			case 'n':
				result += '\n';
				break;
			case 'r':
				result += '\r';
				break;
			case 't':
				result += '\t';
				break;
			case 'u': {
				auto code = ParseHex4();
				if (code >= 0xD800 && code < 0xDC00 && json.substr(pos, 2) == "\\u") {
					pos += 2;
					auto low = ParseHex4();
					code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
				}
				AppendUTF8(result, code);
				break;
			}
			default:
				Fail();
			}
		}
	}

	JSONValue ParseValue(idx_t depth) {
		if (depth > 1000) {
			ThrowError(ErrorCode::INVALID_INPUT, "The query is nested too deeply to push it down");
		}
		SkipWhitespace();
		if (pos >= json.size()) {
			Fail();
		}
		JSONValue result;
		auto c = json[pos];
		if (c == '{') {
			pos++;
			result.kind = JSONValue::Kind::OBJECT;
			if (Consume('}')) {
				return result;
			}
			do {
				SkipWhitespace();
				auto key = ParseString();
				Expect(':');
				result.members.emplace_back(std::move(key), ParseValue(depth + 1));
			} while (Consume(','));
			Expect('}');
		} else if (c == '[') {
			pos++;
			result.kind = JSONValue::Kind::ARRAY;
			if (Consume(']')) {
				return result;
			}
			do {
				result.items.push_back(ParseValue(depth + 1));
			} while (Consume(','));
			Expect(']');
		} else if (c == '"') {
			result.kind = JSONValue::Kind::STRING;
			result.text = ParseString();
		} else if (ConsumeWord("true")) {
			result.kind = JSONValue::Kind::BOOLEAN;
			result.boolean = true;
		} else if (ConsumeWord("false")) {
			result.kind = JSONValue::Kind::BOOLEAN;
		} else if (ConsumeWord("null")) {
			result.kind = JSONValue::Kind::NUL;
		} else {
			auto start = pos;
			while (pos < json.size() &&
			       (std::isdigit(static_cast<unsigned char>(json[pos])) || json[pos] == '-' || json[pos] == '+' ||
			        json[pos] == '.' || json[pos] == 'e' || json[pos] == 'E')) {
				pos++;
			}
			if (start == pos) {
				Fail();
			}
			result.kind = JSONValue::Kind::NUMBER;
			result.text = std::string(json.substr(start, pos - start));
		}
		return result;
	}

private:
	std::string_view json;
	idx_t pos = 0;
};

const std::vector<JSONValue> &EmptyItems() {
	static const std::vector<JSONValue> empty;
	return empty;
}

} // namespace

const JSONValue *JSONValue::Get(std::string_view key) const {
	for (auto &member : members) {
		if (member.first == key) {
			return &member.second;
		}
	}
	return nullptr;
}

std::string JSONValue::GetString(std::string_view key) const {
	auto value = Get(key);
	return value && value->kind == Kind::STRING ? value->text : std::string();
}

const std::vector<JSONValue> &JSONValue::GetItems(std::string_view key) const {
	auto value = Get(key);
	return value && value->kind == Kind::ARRAY ? value->items : EmptyItems();
}

JSONValue JSONValue::Parse(std::string_view json) {
	return JSONParser(json).ParseDocument();
}

//===--------------------------------------------------------------------===//
// Writer
//===--------------------------------------------------------------------===//
namespace {

//! Thrown for a construct that cannot be translated faithfully: the query is executed by DuckDB
struct NotPushable {
	std::string reason;
};

[[noreturn]] void Decline(const std::string &reason) {
	throw NotPushable {reason};
}

bool CIEquals(const std::string &a, const std::string &b) {
	return pgutil::Lower(a) == pgutil::Lower(b);
}

//! What the writer knows of the type DuckDB binds an expression to: INVALID when it is not known
struct PType {
	LogicalTypeId id = LogicalTypeId::INVALID;
	uint8_t width = 0;
	uint8_t scale = 0;
	//! LIST: the element type
	std::vector<PType> children;

	PType() = default;
	PType(LogicalTypeId id) : id(id) { // NOLINT: implicit
	}
	static PType Decimal(uint8_t width, uint8_t scale) {
		PType result(LogicalTypeId::DECIMAL);
		result.width = width;
		result.scale = scale;
		return result;
	}
	static PType FromPg(const PgType &type) {
		PType result(type.id);
		result.width = type.width;
		result.scale = type.scale;
		for (auto &child : type.children) {
			result.children.push_back(FromPg(child));
		}
		return result;
	}
	bool Known() const {
		return id != LogicalTypeId::INVALID;
	}
	bool operator==(const PType &other) const {
		if (id != other.id || width != other.width || scale != other.scale ||
		    children.size() != other.children.size()) {
			return false;
		}
		for (idx_t i = 0; i < children.size(); i++) {
			if (!(children[i] == other.children[i])) {
				return false;
			}
		}
		return true;
	}
	bool operator!=(const PType &other) const {
		return !(*this == other);
	}
	//! The type as DuckDB's SQL
	std::string DuckDBName() const {
		switch (id) {
		case LogicalTypeId::BOOLEAN:
			return "BOOLEAN";
		case LogicalTypeId::TINYINT:
			return "TINYINT";
		case LogicalTypeId::SMALLINT:
			return "SMALLINT";
		case LogicalTypeId::INTEGER:
			return "INTEGER";
		case LogicalTypeId::BIGINT:
			return "BIGINT";
		case LogicalTypeId::HUGEINT:
			return "HUGEINT";
		case LogicalTypeId::FLOAT:
			return "FLOAT";
		case LogicalTypeId::DOUBLE:
			return "DOUBLE";
		case LogicalTypeId::DECIMAL:
			return "DECIMAL(" + std::to_string(width) + "," + std::to_string(scale) + ")";
		case LogicalTypeId::VARCHAR:
			return "VARCHAR";
		case LogicalTypeId::DATE:
			return "DATE";
		case LogicalTypeId::TIME:
			return "TIME";
		case LogicalTypeId::TIMESTAMP:
			return "TIMESTAMP";
		case LogicalTypeId::TIMESTAMP_TZ:
			return "TIMESTAMP WITH TIME ZONE";
		case LogicalTypeId::INTERVAL:
			return "INTERVAL";
		case LogicalTypeId::UUID:
			return "UUID";
		default:
			Decline("a value of an unsupported type");
		}
	}
};

PType FromLogicalType(const LogicalType &type) {
	auto id = type.GetTypeId();
	if (id == LogicalTypeId::DECIMAL) {
		return PType::Decimal(static_cast<uint8_t>(type.GetDecimalWidth()),
		                      static_cast<uint8_t>(type.GetDecimalScale()));
	}
	if (id == LogicalTypeId::LIST) {
		PType result(LogicalTypeId::LIST);
		result.children.push_back(FromLogicalType(type.GetListChildType()));
		return result;
	}
	return PType(id);
}

int IntegerRank(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TINYINT:
		return 1;
	case LogicalTypeId::SMALLINT:
		return 2;
	case LogicalTypeId::INTEGER:
		return 3;
	case LogicalTypeId::BIGINT:
		return 4;
	case LogicalTypeId::HUGEINT:
		return 5;
	default:
		return 0;
	}
}

bool IsIntegerType(const PType &type) {
	switch (type.id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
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

bool IsNumericType(const PType &type) {
	return IsIntegerType(type) || type.id == LogicalTypeId::DECIMAL || type.id == LogicalTypeId::FLOAT ||
	       type.id == LogicalTypeId::DOUBLE;
}

bool IsDateTimeType(const PType &type) {
	return type.id == LogicalTypeId::DATE || type.id == LogicalTypeId::TIME || type.id == LogicalTypeId::TIMESTAMP ||
	       type.id == LogicalTypeId::TIMESTAMP_TZ;
}

//! Whether Postgres formats values of the type as text exactly like DuckDB casts them to VARCHAR
bool HasIdenticalTextFormat(const PType &type, bool explicit_cast = false) {
	switch (type.id) {
	case LogicalTypeId::BOOLEAN:
		return explicit_cast;
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::UUID:
		return true;
	default:
		return IsIntegerType(type);
	}
}

//! The type of date / time arithmetic that Postgres computes like DuckDB, an unknown type for anything else
PType DateArithmeticType(const std::string &name, const PType &left, const PType &right) {
	if (name != "+" && name != "-") {
		return PType();
	}
	auto is_point = [](const PType &type) {
		return type.id == LogicalTypeId::DATE || type.id == LogicalTypeId::TIMESTAMP ||
		       type.id == LogicalTypeId::TIMESTAMP_TZ;
	};
	// Postgres only has date + integer, not date + bigint
	auto is_day_count = [](const PType &type) {
		return type.id == LogicalTypeId::TINYINT || type.id == LogicalTypeId::SMALLINT ||
		       type.id == LogicalTypeId::INTEGER;
	};
	auto shifted = [](const PType &type) {
		return type.id == LogicalTypeId::DATE ? PType(LogicalTypeId::TIMESTAMP) : type;
	};
	if (is_point(left) && right.id == LogicalTypeId::INTERVAL) {
		return shifted(left);
	}
	if (name == "+" && left.id == LogicalTypeId::INTERVAL && is_point(right)) {
		return shifted(right);
	}
	if (left.id == LogicalTypeId::INTERVAL && right.id == LogicalTypeId::INTERVAL) {
		return left;
	}
	if (left.id == LogicalTypeId::DATE && is_day_count(right)) {
		return left;
	}
	if (name == "+" && is_day_count(left) && right.id == LogicalTypeId::DATE) {
		return right;
	}
	if (name == "-" && left.id == LogicalTypeId::DATE && right.id == LogicalTypeId::DATE) {
		return PType(LogicalTypeId::BIGINT);
	}
	return PType();
}

bool SupportsArrayElement(const PType &type) {
	switch (type.id) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::UUID:
		return true;
	default:
		return false;
	}
}

enum class StringOrdering : uint8_t { NONE, COLLATABLE, NOT_COLLATABLE };

StringOrdering GetStringOrdering(const PType &type) {
	switch (type.id) {
	case LogicalTypeId::VARCHAR:
		return StringOrdering::COLLATABLE;
	case LogicalTypeId::LIST:
		return type.children.empty() ? StringOrdering::NOT_COLLATABLE : GetStringOrdering(type.children[0]);
	case LogicalTypeId::INVALID:
	case LogicalTypeId::ANY:
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::MAP:
	case LogicalTypeId::UNION:
	case LogicalTypeId::ARRAY:
		return StringOrdering::NOT_COLLATABLE;
	default:
		return StringOrdering::NONE;
	}
}

//! The NUMERIC type Postgres has to produce for a value DuckDB reads as HUGEINT or DECIMAL
std::string ExactNumericType(const PType &type) {
	switch (type.id) {
	case LogicalTypeId::HUGEINT:
		return "NUMERIC(38,0)";
	case LogicalTypeId::UHUGEINT:
		return "NUMERIC(39,0)";
	case LogicalTypeId::DECIMAL:
		return "NUMERIC(" + std::to_string(type.width) + "," + std::to_string(type.scale) + ")";
	case LogicalTypeId::LIST: {
		auto child = type.children.empty() ? std::string() : ExactNumericType(type.children[0]);
		return child.empty() ? child : child + "[]";
	}
	default:
		return std::string();
	}
}

std::string WriteType(const PType &type) {
	switch (type.id) {
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
		return "BIGINT";
	case LogicalTypeId::FLOAT:
		return "REAL";
	case LogicalTypeId::DOUBLE:
		return "DOUBLE PRECISION";
	case LogicalTypeId::DECIMAL:
		return "NUMERIC(" + std::to_string(type.width) + "," + std::to_string(type.scale) + ")";
	case LogicalTypeId::VARCHAR:
		return "TEXT";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIME:
		return "TIME";
	case LogicalTypeId::TIMESTAMP:
		return "TIMESTAMP";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "TIMESTAMPTZ";
	case LogicalTypeId::INTERVAL:
		return "INTERVAL";
	case LogicalTypeId::UUID:
		return "UUID";
	case LogicalTypeId::BLOB:
		return "BYTEA";
	default:
		Decline("a value of an unsupported type");
	}
}

//! A constant: its type, and its value as DuckDB writes it as text
struct Constant {
	PType type;
	bool is_null = false;
	std::string text;
};

//! Postgres truncates identifiers to 63 bytes: longer names are made unique instead
std::string ColumnAlias(const std::string &name, idx_t index) {
	static constexpr idx_t MAX_IDENTIFIER_LENGTH = 63;
	if (name.size() <= MAX_IDENTIFIER_LENGTH) {
		return name;
	}
	auto suffix = "_" + std::to_string(index);
	idx_t length = MAX_IDENTIFIER_LENGTH - suffix.size();
	while (length > 0 && (static_cast<uint8_t>(name[length]) & 0xC0) == 0x80) {
		length--;
	}
	return name.substr(0, length) + suffix;
}

//! A relation of a FROM clause: a table of the database, or a subquery whose columns may be known
struct Relation {
	//! The name the relation is referred to by
	std::string binding;
	const PgTableInfo *info = nullptr;
	//! The columns of a subquery (or of a table with column aliases), with their types
	std::vector<std::pair<std::string, PType>> columns;
	//! Whether the columns are known
	bool known = true;
};

struct SelectScope {
	std::vector<Relation> relations;
	//! The columns joined with USING or NATURAL: an unqualified reference is the column of the first relation
	std::vector<std::string> using_columns;
	//! The select list of the SELECT, for its aliases
	const std::vector<JSONValue> *select_list = nullptr;
};

//! Where a column reference is: decides whether it may refer to an alias of the select list
enum class Clause : uint8_t { OTHER, GROUP_BY, ORDER_BY };

class PgSQLWriter {
public:
	PgSQLWriter(Context &context, PgTransaction &transaction, QueryPushdownInput &input, bool binary_collation)
	    : context(context), factory(context.GetFactory()), transaction(transaction), input(input),
	      binary_collation(binary_collation) {
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			result_types.push_back(FromLogicalType(input.GetColumnType(i)));
			result_names.emplace_back(input.GetColumnName(i));
		}
	}

	bool requires_time_zone = false;
	//! Whether the query formats dates / times as text, which requires the ISO DateStyle
	bool requires_iso_date_style = false;

	std::string WriteQuery(const JSONValue &node) {
		CollectResultNodes(node);
		return WriteQueryNode(node);
	}

	//! The check of the types of the columns of the tables that the written query reads or writes
	std::shared_ptr<PgColumnCheck> BuildColumnCheck(PgDatabase &database) {
		auto check = std::make_shared<PgColumnCheck>();
		for (auto table : seen_tables) {
			auto entry = used_columns.find(table);
			if (entry == used_columns.end()) {
				continue;
			}
			std::vector<idx_t> columns(entry->second.begin(), entry->second.end());
			check->AddColumns(context, database, *table, columns);
		}
		return check;
	}

private:
	//===--------------------------------------------------------------------===//
	// Query nodes
	//===--------------------------------------------------------------------===//
	void CollectResultNodes(const JSONValue &node) {
		auto type = node.GetString("type");
		if (type == "SELECT_NODE") {
			result_nodes.insert(&node);
		} else if (type == "SET_OPERATION_NODE") {
			for (auto child : SetOperationChildren(node)) {
				CollectResultNodes(*child);
			}
		}
	}

	static std::vector<const JSONValue *> SetOperationChildren(const JSONValue &node) {
		std::vector<const JSONValue *> result;
		for (auto &child : node.GetItems("children")) {
			result.push_back(&child);
		}
		if (result.empty()) {
			auto left = node.Get("left");
			auto right = node.Get("right");
			if (left && right) {
				result.push_back(left);
				result.push_back(right);
			}
		}
		return result;
	}

	static const JSONValue *LeftmostSelect(const JSONValue &node) {
		auto type = node.GetString("type");
		if (type == "SELECT_NODE") {
			return &node;
		}
		if (type == "SET_OPERATION_NODE") {
			auto children = SetOperationChildren(node);
			return children.empty() ? nullptr : LeftmostSelect(*children[0]);
		}
		if (type == "RECURSIVE_CTE_NODE") {
			auto left = node.Get("left");
			return left ? LeftmostSelect(*left) : nullptr;
		}
		return nullptr;
	}

	//===--------------------------------------------------------------------===//
	// Common table expressions
	//===--------------------------------------------------------------------===//
	static const JSONValue *CTEQueryNode(const JSONValue &cte) {
		auto node = cte.Get("query_node");
		if (node && node->kind == JSONValue::Kind::OBJECT) {
			return node;
		}
		auto query = cte.Get("query");
		node = query ? query->Get("node") : nullptr;
		return node && node->kind == JSONValue::Kind::OBJECT ? node : nullptr;
	}

	//! The CTE a table name without schema refers to, nullptr when it refers to no visible CTE
	const Relation *FindCTE(const std::string &name) const {
		for (idx_t i = cte_scopes.size(); i > 0; i--) {
			auto &scope = cte_scopes[i - 1];
			for (idx_t k = scope.size(); k > 0; k--) {
				if (CIEquals(scope[k - 1].binding, name)) {
					return &scope[k - 1];
				}
			}
		}
		return nullptr;
	}

	//! The relation a query produces: its columns with their names and types, as far as they are known
	Relation QueryRelation(const JSONValue &node) {
		Relation relation;
		auto leftmost = LeftmostSelect(node);
		if (!leftmost) {
			relation.known = false;
			return relation;
		}
		auto entry = select_columns.find(leftmost);
		if (entry == select_columns.end() || !entry->second.second) {
			relation.known = false;
			return relation;
		}
		relation.columns = entry->second.first;
		if (leftmost != &node) {
			// the types of a set operation are the common types of its inputs
			for (auto &column : relation.columns) {
				column.second = PType();
			}
		}
		return relation;
	}

	static void ApplyAliases(const std::vector<JSONValue> &aliases, Relation &relation) {
		for (idx_t i = 0; i < aliases.size() && i < relation.columns.size(); i++) {
			relation.columns[i].first = aliases[i].text;
		}
	}

	//! Writes the WITH clause of a query node, and makes its CTEs visible: returns whether it did
	bool WriteCTEMap(const JSONValue &node, std::string &result) {
		auto cte_map = node.Get("cte_map");
		if (!cte_map || cte_map->GetItems("map").empty()) {
			return false;
		}
		if (!cte_map->GetItems("macros").empty()) {
			Decline("a CTE macro");
		}
		auto &entries = cte_map->GetItems("map");
		bool has_recursive = false;
		for (auto &entry : entries) {
			auto value = entry.Get("value");
			auto query = value ? CTEQueryNode(*value) : nullptr;
			if (!query) {
				Decline("a CTE without query");
			}
			has_recursive = has_recursive || query->GetString("type") == "RECURSIVE_CTE_NODE";
		}
		cte_scopes.emplace_back();
		result = has_recursive ? "WITH RECURSIVE " : "WITH ";
		for (idx_t i = 0; i < entries.size(); i++) {
			auto &entry = entries[i];
			auto name = entry.GetString("key");
			auto &value = *entry.Get("value");
			auto &query = *CTEQueryNode(value);
			if (name.empty()) {
				Decline("a CTE without name");
			}
			if (!value.GetItems("key_targets").empty() || !value.GetItems("payload_aggregates").empty() ||
			    !query.GetItems("key_targets").empty()) {
				Decline("a CTE with USING KEY");
			}
			auto materialized = value.GetString("materialized");
			std::string materialize;
			if (materialized == "CTE_MATERIALIZE_ALWAYS") {
				materialize = "MATERIALIZED ";
			} else if (materialized == "CTE_MATERIALIZE_NEVER") {
				materialize = "NOT MATERIALIZED ";
			} else if (!materialized.empty() && materialized != "CTE_MATERIALIZE_DEFAULT") {
				Decline("a CTE materialized as " + materialized);
			}
			auto &aliases = value.GetItems("aliases");
			std::string body;
			Relation relation;
			if (query.GetString("type") == "RECURSIVE_CTE_NODE") {
				body = WriteRecursiveCTENode(query, name, aliases, relation);
			} else {
				body = WriteQueryNode(query);
				relation = QueryRelation(query);
				ApplyAliases(aliases, relation);
				relation.binding = name;
				cte_scopes.back().push_back(relation);
			}
			result += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(name);
			if (!aliases.empty()) {
				result += " (";
				for (idx_t k = 0; k < aliases.size(); k++) {
					result += (k > 0 ? ", " : "") + pgutil::WriteIdentifier(aliases[k].text);
				}
				result += ")";
			}
			result += " AS " + materialize + "(" + body + ")";
		}
		result += " ";
		return true;
	}

	//! A recursive CTE: its name is visible in its recursive part, with the columns of its first part
	std::string WriteRecursiveCTENode(const JSONValue &node, const std::string &name,
	                                  const std::vector<JSONValue> &aliases, Relation &relation) {
		auto left = node.Get("left");
		auto right = node.Get("right");
		if (!left || !right) {
			Decline("a recursive CTE without two parts");
		}
		if (!node.GetItems("modifiers").empty()) {
			Decline("a recursive CTE with modifiers");
		}
		auto union_all = node.Get("union_all");
		auto result = "(" + WriteQueryNode(*left) + ")";
		relation = QueryRelation(*left);
		ApplyAliases(aliases, relation);
		ApplyAliases(node.GetItems("aliases"), relation);
		relation.binding = name;
		if (!relation.known) {
			Decline("a recursive CTE whose columns are not known");
		}
		cte_scopes.back().push_back(relation);
		result += union_all && union_all->boolean ? " UNION ALL " : " UNION ";
		MarkPositional(*right);
		result += "(" + WriteQueryNode(*right) + ")";
		return result;
	}

	//! The columns of a later input of a set operation take their names from the first input
	void MarkPositional(const JSONValue &node) {
		auto leftmost = LeftmostSelect(node);
		if (leftmost) {
			positional_nodes.insert(leftmost);
		}
	}

	std::string WriteQueryNode(const JSONValue &node) {
		std::string with;
		bool has_ctes = WriteCTEMap(node, with);
		auto type = node.GetString("type");
		std::string result;
		if (type == "SELECT_NODE") {
			result = WriteSelectNode(node);
		} else if (type == "SET_OPERATION_NODE") {
			result = WriteSetOperationNode(node);
		} else {
			Decline("a query node of type " + type);
		}
		if (has_ctes) {
			cte_scopes.pop_back();
		}
		return with + result;
	}

	std::string WriteSetOperationNode(const JSONValue &node) {
		auto setop_type = node.GetString("setop_type");
		auto all_value = node.Get("setop_all");
		bool all = !all_value || all_value->boolean;
		std::string op;
		if (setop_type == "UNION" || setop_type == "EXCEPT" || setop_type == "INTERSECT") {
			op = " " + setop_type + (all ? " ALL " : " ");
		} else {
			Decline("the set operation " + setop_type);
		}
		CheckResultModifiers(node, nullptr);
		auto children = SetOperationChildren(node);
		if (children.size() < 2) {
			Decline("a set operation without two inputs");
		}
		std::string result;
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				result += op;
			}
			if (i > 0) {
				MarkPositional(*children[i]);
			}
			result += "(" + WriteQueryNode(*children[i]) + ")";
		}
		result += WriteResultModifiers(node);
		return result;
	}

	static bool IsStar(const JSONValue &expr) {
		return expr.GetString("class") == "STAR";
	}

	std::string WriteSelectNode(const JSONValue &node) {
		static const char *KNOWN[] = {
		    "type",         "modifiers",         "cte_map",    "select_list",        "from_table",
		    "where_clause", "group_expressions", "group_sets", "aggregate_handling", "having"};
		for (auto &member : node.members) {
			bool known = false;
			for (auto key : KNOWN) {
				known = known || member.first == key;
			}
			if (!known && member.second.kind != JSONValue::Kind::NUL) {
				Decline("the clause " + member.first);
			}
		}
		auto aggregate_handling = node.GetString("aggregate_handling");
		if (!aggregate_handling.empty() && aggregate_handling != "STANDARD_HANDLING") {
			Decline("GROUP BY ALL");
		}
		auto &select_list = node.GetItems("select_list");
		CheckResultModifiers(node, &select_list);
		scopes.emplace_back();
		scopes.back().select_list = &select_list;
		std::string from;
		auto from_table = node.Get("from_table");
		auto from_type = from_table ? from_table->GetString("type") : std::string();
		if (from_table && from_type != "EMPTY_FROM" && from_type != "EMPTY") {
			from = WriteTableRef(*from_table, false, scopes.back().relations);
		}
		std::string result = "SELECT ";
		bool has_distinct = false;
		for (auto &modifier : node.GetItems("modifiers")) {
			if (modifier.GetString("type") != "DISTINCT_MODIFIER") {
				continue;
			}
			has_distinct = true;
			result += "DISTINCT ";
			auto &targets = modifier.GetItems("distinct_on_targets");
			if (!targets.empty()) {
				result += "ON (";
				for (idx_t i = 0; i < targets.size(); i++) {
					auto target = WriteOrderingKey(targets[i], Clause::ORDER_BY);
					if (!binary_collation) {
						target = WriteOrderedOperand(target, InferType(targets[i]));
					}
					result += (i > 0 ? ", " : "") + target;
				}
				result += ") ";
			}
			break;
		}
		bool allow_casts = true;
		if (has_distinct) {
			for (auto &modifier : node.GetItems("modifiers")) {
				if (modifier.GetString("type") != "ORDER_MODIFIER") {
					continue;
				}
				for (auto &order : modifier.GetItems("orders")) {
					auto expression = order.Get("expression");
					auto expression_class = expression ? expression->GetString("class") : std::string();
					if (expression_class != "CONSTANT" && expression_class != "COLUMN_REF") {
						allow_casts = false;
					}
				}
			}
		}
		bool is_result_node = result_nodes.count(&node) > 0;
		bool has_star = false;
		for (auto &expr : select_list) {
			has_star = has_star || IsStar(expr);
		}
		bool use_result_types = is_result_node && !has_star && select_list.size() == result_types.size();
		for (idx_t i = 0; i < select_list.size(); i++) {
			auto &expr = select_list[i];
			if (i > 0) {
				result += ", ";
			}
			auto expr_str = WriteExpression(expr);
			auto expression_class = expr.GetString("class");
			if (!allow_casts || expression_class == "STAR" || expression_class == "COLUMN_REF") {
				result += expr_str;
			} else if (use_result_types) {
				result += WriteResultCast(expr_str, result_types[i]);
			} else {
				auto type = InferType(expr);
				result += type.Known() ? WriteResultCast(expr_str, type) : expr_str;
			}
			auto alias = expr.GetString("alias");
			if (!alias.empty()) {
				result += " AS " + pgutil::WriteIdentifier(alias);
			} else if (expression_class != "STAR" && expression_class != "COLUMN_REF" &&
			           positional_nodes.count(&node) == 0) {
				// name the column the way DuckDB does
				auto column_name = use_result_types ? result_names[i] : ExpressionName(expr);
				result += " AS " + pgutil::WriteIdentifier(ColumnAlias(column_name, i));
			}
		}
		auto &item_types = select_types[&node];
		for (auto &expr : select_list) {
			item_types.push_back(IsStar(expr) ? PType() : InferType(expr));
		}
		CollectSelectColumns(node, select_list, item_types);
		if (!from.empty()) {
			result += " FROM " + from;
		}
		auto where = node.Get("where_clause");
		if (where && where->kind != JSONValue::Kind::NUL) {
			for (auto &expr : select_list) {
				auto alias = expr.GetString("alias");
				bool same_column = expr.GetString("class") == "COLUMN_REF" &&
				                   expr.GetItems("column_names").size() == 1 && CIEquals(ColumnName(expr), alias);
				if (!alias.empty() && !same_column && ReferencesName(*where, alias)) {
					// whether DuckDB binds the name to the alias or to a column is only known after binding
					Decline("a WHERE clause that references the alias " + alias);
				}
			}
			result += " WHERE " + WriteExpression(*where);
		}
		auto &groups = node.GetItems("group_expressions");
		auto &sets = node.GetItems("group_sets");
		if (!sets.empty()) {
			auto write_set = [&](const JSONValue &set) {
				std::string keys;
				for (auto &index_value : set.items) {
					auto index = static_cast<idx_t>(std::strtoull(index_value.text.c_str(), nullptr, 10));
					if (index >= groups.size()) {
						Decline("a grouping set out of range");
					}
					keys += (keys.empty() ? "" : ", ") + WriteOrderingKey(groups[index], Clause::GROUP_BY);
				}
				return keys;
			};
			result += " GROUP BY ";
			if (sets.size() == 1) {
				auto keys = write_set(sets[0]);
				result += keys.empty() ? "()" : keys;
			} else {
				result += "GROUPING SETS (";
				for (idx_t i = 0; i < sets.size(); i++) {
					result += (i > 0 ? ", (" : "(") + write_set(sets[i]) + ")";
				}
				result += ")";
			}
		} else if (!groups.empty()) {
			Decline("groups without grouping sets");
		}
		auto having = node.Get("having");
		if (having && having->kind != JSONValue::Kind::NUL) {
			result += " HAVING " + WriteExpression(*having);
		}
		result += WriteResultModifiers(node);
		scopes.pop_back();
		return result;
	}

	//! The columns of the relations a star expands to, by name - empty when they are not all known
	std::string WriteExpandedStar(const std::string &relation_name) {
		if (scopes.empty()) {
			return std::string();
		}
		auto column_names = [](const Relation &relation, std::vector<std::string> &names) {
			if (!relation.known || (relation.columns.empty() && !relation.info)) {
				return false;
			}
			if (!relation.columns.empty()) {
				for (auto &column : relation.columns) {
					names.push_back(column.first);
				}
				return true;
			}
			for (auto &column : relation.info->columns) {
				if (column.name != column.pg_name) {
					return false;
				}
				names.push_back(column.pg_name);
			}
			return true;
		};
		// a name no other relation of the scope has is written unqualified, as Postgres reports it in its errors
		std::map<std::string, idx_t> name_counts;
		bool all_known = true;
		for (auto &relation : scopes.back().relations) {
			std::vector<std::string> names;
			all_known = column_names(relation, names) && all_known;
			for (auto &name : names) {
				name_counts[pgutil::Lower(name)]++;
			}
		}
		std::string result;
		bool found = false;
		bool has_table = false;
		for (auto &relation : scopes.back().relations) {
			if (!relation_name.empty() && !CIEquals(relation.binding, relation_name)) {
				continue;
			}
			found = true;
			has_table = has_table || relation.info;
			std::vector<std::string> names;
			if (relation.binding.empty() || !column_names(relation, names) || names.empty()) {
				return std::string();
			}
			for (auto &name : names) {
				bool unique = all_known && name_counts[pgutil::Lower(name)] == 1;
				result += (result.empty() ? "" : ", ") +
				          (unique ? std::string() : pgutil::WriteIdentifier(relation.binding) + ".") +
				          pgutil::WriteIdentifier(name);
			}
		}
		// only the stars over tables: a star over a subquery or a CTE is the one Postgres expands the same way
		return found && has_table ? result : std::string();
	}

	//! The columns a star expands to, false when they are not known
	bool ExpandStar(const JSONValue &star, std::vector<std::pair<std::string, PType>> &columns) {
		auto relation_name = star.GetString("relation_name");
		for (auto &member : star.members) {
			bool empty = member.second.kind == JSONValue::Kind::NUL ||
			             (member.second.kind == JSONValue::Kind::ARRAY && member.second.items.empty()) ||
			             (member.second.kind == JSONValue::Kind::OBJECT && member.second.members.empty()) ||
			             (member.second.kind == JSONValue::Kind::BOOLEAN && !member.second.boolean);
			if (member.first != "class" && member.first != "type" && member.first != "relation_name" &&
			    member.first != "alias" && member.first != "query_location" &&
			    member.first != "query_location_length" && !empty) {
				return false;
			}
		}
		bool found = false;
		for (auto &relation : scopes.back().relations) {
			if (!relation_name.empty() && !CIEquals(relation.binding, relation_name)) {
				continue;
			}
			found = true;
			if (!relation.known) {
				return false;
			}
			if (!relation.columns.empty() || !relation.info) {
				for (auto &column : relation.columns) {
					columns.push_back(column);
				}
				continue;
			}
			for (auto &column : relation.info->columns) {
				if (column.name != column.pg_name) {
					return false;
				}
				// a column that is read with a cast has another type in Postgres
				bool same_type = ColumnReadType(column).empty();
				columns.emplace_back(column.name, same_type ? PType::FromPg(column.type) : PType());
			}
		}
		return found;
	}

	//! The names and types of the columns a SELECT produces, for the relations that refer to it
	void CollectSelectColumns(const JSONValue &node, const std::vector<JSONValue> &select_list,
	                          const std::vector<PType> &item_types) {
		std::vector<std::pair<std::string, PType>> columns;
		bool known = true;
		for (idx_t i = 0; i < select_list.size() && known; i++) {
			auto &item = select_list[i];
			if (IsStar(item)) {
				known = ExpandStar(item, columns);
				continue;
			}
			auto name = item.GetString("alias");
			if (name.empty() && item.GetString("class") == "COLUMN_REF") {
				name = ColumnName(item);
			} else if (name.empty()) {
				try {
					name = ExpressionName(item);
				} catch (NotPushable &) {
					name = std::string();
				}
			}
			columns.emplace_back(name, item_types[i]);
		}
		for (idx_t i = 0; i < columns.size() && known; i++) {
			for (idx_t k = 0; k < i; k++) {
				if (!columns[i].first.empty() && CIEquals(columns[i].first, columns[k].first)) {
					// DuckDB renames duplicate columns of a subquery
					known = false;
				}
			}
		}
		select_columns[&node] = std::make_pair(std::move(columns), known);
	}

	//! The name DuckDB gives the column of an expression without alias, for the simple expressions
	static std::string ExpressionName(const JSONValue &expr) {
		auto expression_class = expr.GetString("class");
		if (expression_class == "COLUMN_REF") {
			std::string result;
			for (auto &name : expr.GetItems("column_names")) {
				bool plain = !name.text.empty() && !std::isdigit(static_cast<unsigned char>(name.text[0]));
				for (auto c : name.text) {
					plain = plain && (std::isalnum(static_cast<unsigned char>(c)) || c == '_');
				}
				if (!plain) {
					Decline("a column of a subquery without alias");
				}
				result += (result.empty() ? "" : ".") + name.text;
			}
			return result;
		}
		if (expression_class == "CONSTANT") {
			auto literal = expr.Get("literal");
			if (literal && literal->GetString("kind") == "INTEGER") {
				return literal->GetString("text");
			}
		}
		if (expression_class == "FUNCTION") {
			auto is_operator = expr.Get("is_operator");
			auto filter = expr.Get("filter");
			auto order_bys = expr.Get("order_bys");
			if ((filter && filter->kind != JSONValue::Kind::NUL) ||
			    (order_bys && !order_bys->GetItems("orders").empty()) || !expr.GetString("schema").empty()) {
				Decline("a column of a subquery without alias");
			}
			auto name = expr.GetString("function_name");
			std::vector<const JSONValue *> arguments;
			for (auto &argument : expr.GetItems("arguments")) {
				auto expression = argument.Get("expression");
				if (!expression) {
					Decline("a column of a subquery without alias");
				}
				arguments.push_back(expression);
			}
			if (arguments.empty()) {
				for (auto &child : expr.GetItems("children")) {
					arguments.push_back(&child);
				}
			}
			if (is_operator && is_operator->boolean) {
				// as FunctionExpression::ToString writes an operator
				bool symbolic = !name.empty() && name.find_first_not_of("+-*/%|<>=!~^&#@") == std::string::npos;
				if (!symbolic || arguments.empty() || arguments.size() > 2) {
					Decline("a column of a subquery without alias");
				}
				if (arguments.size() == 1) {
					return "(" + name + "(" + ExpressionName(*arguments[0]) + "))";
				}
				return "(" + ExpressionName(*arguments[0]) + " " + name + " " + ExpressionName(*arguments[1]) + ")";
			}
			for (auto c : name) {
				if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
					Decline("a column of a subquery without alias");
				}
			}
			auto distinct = expr.Get("distinct");
			std::string result = name + "(" + (distinct && distinct->boolean ? "DISTINCT " : "");
			for (idx_t i = 0; i < arguments.size(); i++) {
				result += (i > 0 ? ", " : "") + ExpressionName(*arguments[i]);
			}
			return result + ")";
		}
		Decline("a column of a subquery without alias");
	}

	//! Whether two expressions are the same, ignoring their aliases and locations
	static bool SameExpression(const JSONValue &a, const JSONValue &b) {
		if (a.kind != b.kind || a.text != b.text || a.boolean != b.boolean || a.items.size() != b.items.size()) {
			return false;
		}
		for (idx_t i = 0; i < a.items.size(); i++) {
			if (!SameExpression(a.items[i], b.items[i])) {
				return false;
			}
		}
		auto ignored = [](const std::string &key) {
			return key == "alias" || key == "query_location" || key == "query_location_length";
		};
		for (auto &member : a.members) {
			if (ignored(member.first)) {
				continue;
			}
			auto other = b.Get(member.first);
			if (!other || !SameExpression(member.second, *other)) {
				return false;
			}
		}
		for (auto &member : b.members) {
			if (!ignored(member.first) && !a.Get(member.first)) {
				return false;
			}
		}
		return true;
	}

	static bool IsNonNegativeIntegerLiteral(const JSONValue &expr) {
		auto literal = expr.Get("literal");
		if (expr.GetString("class") != "CONSTANT" || !literal || literal->GetString("kind") != "INTEGER") {
			return false;
		}
		auto text = literal->GetString("text");
		return !text.empty() && text[0] != '-';
	}

	//! The result modifiers Postgres runs as DuckDB does
	void CheckResultModifiers(const JSONValue &node, const std::vector<JSONValue> *select_list) {
		bool has_order = false;
		bool has_distinct = false;
		bool has_distinct_on = false;
		for (auto &modifier : node.GetItems("modifiers")) {
			auto type = modifier.GetString("type");
			if (type == "ORDER_MODIFIER") {
				has_order = true;
				for (auto &order : modifier.GetItems("orders")) {
					auto expr = order.Get("expression");
					if (expr && expr->GetString("class") == "CONSTANT" && !IsNonNegativeIntegerLiteral(*expr)) {
						Decline("ORDER BY a constant that is not a position");
					}
				}
			} else if (type == "LIMIT_MODIFIER") {
				auto limit_type = modifier.GetString("limit_type");
				if (!limit_type.empty() && limit_type != "ROW_COUNT") {
					Decline("a LIMIT of type " + limit_type);
				}
				for (auto key : {"limit", "offset"}) {
					auto value = modifier.Get(key);
					if (value && value->kind != JSONValue::Kind::NUL && !IsNonNegativeIntegerLiteral(*value)) {
						Decline("a LIMIT or OFFSET that is not a row count");
					}
				}
			} else if (type == "DISTINCT_MODIFIER") {
				if (!select_list) {
					Decline("DISTINCT of a set operation");
				}
				if (!modifier.GetItems("distinct_on_targets").empty()) {
					has_distinct_on = true;
				} else {
					has_distinct = true;
				}
			} else {
				Decline("the modifier " + type);
			}
		}
		if (has_order && has_distinct_on) {
			// Postgres requires the DISTINCT ON expressions to match the leading ORDER BY expressions
			Decline("DISTINCT ON with ORDER BY");
		}
		if (!has_order || !has_distinct || !select_list) {
			return;
		}
		// Postgres requires the ORDER BY expressions of a SELECT DISTINCT to appear in the select list
		for (auto &modifier : node.GetItems("modifiers")) {
			if (modifier.GetString("type") != "ORDER_MODIFIER") {
				continue;
			}
			for (auto &order : modifier.GetItems("orders")) {
				auto expr = order.Get("expression");
				if (!expr || IsNonNegativeIntegerLiteral(*expr) || IsStar(*expr)) {
					continue;
				}
				bool in_select_list = false;
				for (auto &item : *select_list) {
					auto &names = expr->GetItems("column_names");
					if (SameExpression(item, *expr) || (expr->GetString("class") == "COLUMN_REF" && names.size() == 1 &&
					                                    item.GetString("alias") == names[0].text)) {
						in_select_list = true;
					}
				}
				if (!in_select_list) {
					Decline("an ORDER BY of a SELECT DISTINCT that is not in the select list");
				}
			}
		}
	}

	std::string WriteResultCast(const std::string &expr, const PType &type) {
		auto exact_type = ExactNumericType(type);
		return exact_type.empty() ? expr : "CAST(" + expr + " AS " + exact_type + ")";
	}

	//===--------------------------------------------------------------------===//
	// Result modifiers
	//===--------------------------------------------------------------------===//
	std::string WriteResultModifiers(const JSONValue &node) {
		std::string result;
		for (auto &modifier : node.GetItems("modifiers")) {
			auto type = modifier.GetString("type");
			if (type == "ORDER_MODIFIER") {
				result += " ORDER BY " + WriteOrderList(modifier.GetItems("orders"), &node);
			} else if (type == "LIMIT_MODIFIER") {
				auto limit_type = modifier.GetString("limit_type");
				if (!limit_type.empty() && limit_type != "ROW_COUNT") {
					Decline("a LIMIT of type " + limit_type);
				}
				auto limit = modifier.Get("limit");
				auto offset = modifier.Get("offset");
				if (limit && limit->kind != JSONValue::Kind::NUL) {
					result += " LIMIT " + WriteExpression(*limit);
				}
				if (offset && offset->kind != JSONValue::Kind::NUL) {
					result += " OFFSET " + WriteExpression(*offset);
				}
			} else if (type != "DISTINCT_MODIFIER") {
				Decline("the modifier " + type);
			}
		}
		return result;
	}

	//! Integer literals in ORDER BY / GROUP BY / DISTINCT ON are positions: other constants are typed literals
	std::string WriteOrderingKey(const JSONValue &expr, Clause clause) {
		Constant constant;
		if (expr.GetString("class") != "CONSTANT" && TryGetConstant(expr, constant)) {
			return "CAST(" + WriteConstant(constant) + " AS " + WriteType(constant.type) + ")";
		}
		return WriteExpression(expr, clause);
	}

	std::string SettingText(const char *name) {
		auto setting = StringSetting(context, name);
		return setting ? pgutil::Lower(*setting) : std::string();
	}

	bool ResolveDescending(const std::string &type) {
		if (type == "ASCENDING") {
			return false;
		}
		if (type == "DESCENDING") {
			return true;
		}
		if (type == "ORDER_DEFAULT" || type.empty()) {
			auto setting = SettingText("default_order");
			if (setting.empty() || setting == "asc" || setting == "ascending") {
				return false;
			}
			if (setting == "desc" || setting == "descending") {
				return true;
			}
		}
		Decline("the order " + type);
	}

	bool ResolveNullsFirst(const std::string &null_order, bool descending) {
		if (null_order == "NULLS_FIRST" || null_order == "NULLS FIRST") {
			return true;
		}
		if (null_order == "NULLS_LAST" || null_order == "NULLS LAST") {
			return false;
		}
		if (null_order == "ORDER_DEFAULT" || null_order.empty()) {
			auto setting = SettingText("default_null_order");
			if (setting.empty() || setting == "nulls_last" || setting == "nulls last") {
				return false;
			}
			if (setting == "nulls_first" || setting == "nulls first") {
				return true;
			}
			if (setting == "nulls_first_on_asc_last_on_desc" || setting == "sqlite" || setting == "mysql") {
				return !descending;
			}
			if (setting == "nulls_last_on_asc_first_on_desc" || setting == "postgres") {
				return descending;
			}
		}
		Decline("the null order " + null_order);
	}

	struct OrderedColumn {
		const JSONValue *entry = nullptr;
		//! The 1-based position in the result, 0 when a star precedes the entry
		idx_t position = 0;
	};

	static idx_t FirstStar(const std::vector<JSONValue> &select_list) {
		for (idx_t i = 0; i < select_list.size(); i++) {
			if (IsStar(select_list[i])) {
				return i;
			}
		}
		return select_list.size();
	}

	//! Whether an expression has an unqualified column reference of the name
	static bool ReferencesName(const JSONValue &expr, const std::string &name) {
		if (expr.GetString("class") == "COLUMN_REF") {
			auto &names = expr.GetItems("column_names");
			return names.size() == 1 && CIEquals(names[0].text, name);
		}
		for (auto &item : expr.items) {
			if (ReferencesName(item, name)) {
				return true;
			}
		}
		for (auto &member : expr.members) {
			if (ReferencesName(member.second, name)) {
				return true;
			}
		}
		return false;
	}

	static std::string ColumnName(const JSONValue &column_ref) {
		auto &names = column_ref.GetItems("column_names");
		return names.empty() ? std::string() : names.back().text;
	}

	bool TryGetOrderedColumn(const JSONValue &key, const std::vector<JSONValue> &select_list, OrderedColumn &column) {
		auto first_star = FirstStar(select_list);
		auto key_class = key.GetString("class");
		if (key_class == "CONSTANT") {
			Constant constant;
			if (!TryGetConstant(key, constant) || !IsIntegerType(constant.type) || constant.is_null) {
				return false;
			}
			auto position = std::strtoll(constant.text.c_str(), nullptr, 10);
			if (position < 1 ||
			    (first_star == select_list.size() && position > static_cast<int64_t>(select_list.size()))) {
				Decline("ORDER BY position out of range");
			}
			column.position = static_cast<idx_t>(position);
			if (column.position <= first_star) {
				column.entry = &select_list[column.position - 1];
			}
			return true;
		}
		if (key_class != "COLUMN_REF" || key.GetItems("column_names").size() != 1) {
			return false;
		}
		auto name = ColumnName(key);
		idx_t index = select_list.size();
		for (idx_t i = 0; i < select_list.size() && index == select_list.size(); i++) {
			auto alias = select_list[i].GetString("alias");
			if (!alias.empty() && alias == name) {
				index = i;
			}
		}
		for (idx_t i = 0; i < select_list.size() && index == select_list.size(); i++) {
			auto &entry = select_list[i];
			if (entry.GetString("alias").empty() && entry.GetString("class") == "COLUMN_REF" &&
			    ColumnName(entry) == name) {
				index = i;
			}
		}
		if (index == select_list.size()) {
			return false;
		}
		column.entry = &select_list[index];
		if (index < first_star) {
			column.position = index + 1;
		}
		return true;
	}

	std::string WriteOrderList(const std::vector<JSONValue> &orders, const JSONValue *node) {
		const std::vector<JSONValue> *select_list = nullptr;
		bool is_select = node && node->GetString("type") == "SELECT_NODE";
		bool has_distinct = false;
		bool is_result = false;
		if (node) {
			auto leftmost = LeftmostSelect(*node);
			if (leftmost) {
				select_list = &leftmost->GetItems("select_list");
			}
			for (auto &modifier : node->GetItems("modifiers")) {
				has_distinct = has_distinct || modifier.GetString("type") == "DISTINCT_MODIFIER";
			}
			is_result = node == root;
		}
		auto column_type = [&](const OrderedColumn &column) -> PType {
			if (column.position > 0 && is_result && column.position <= result_types.size()) {
				return result_types[column.position - 1];
			}
			return column.entry && is_select ? InferType(*column.entry) : PType();
		};
		auto write_column = [&](const std::string &key, const OrderedColumn &column) -> std::string {
			if (binary_collation && column.entry) {
				return key;
			}
			auto type = column_type(column);
			if (!column.entry && !type.Known()) {
				// a position a star expands to
				std::vector<std::pair<std::string, PType>> columns;
				bool known = is_select && select_list && !scopes.empty();
				for (idx_t i = 0; known && i < select_list->size(); i++) {
					auto &item = (*select_list)[i];
					if (IsStar(item)) {
						known = ExpandStar(item, columns);
					} else {
						columns.emplace_back(std::string(), InferType(item));
					}
				}
				if (!known || column.position == 0 || column.position > columns.size()) {
					Decline("ORDER BY position that cannot be resolved");
				}
				type = columns[column.position - 1].second;
				if (!binary_collation && !type.Known()) {
					Decline("ORDER BY position that cannot be resolved");
				}
			}
			if (binary_collation || GetStringOrdering(type) == StringOrdering::NONE) {
				return key;
			}
			if (!is_select || has_distinct || !column.entry) {
				Decline("the string ordering of the database differs from DuckDB's");
			}
			return WriteOrderedOperand(WriteExpression(*column.entry), type);
		};
		std::string result;
		for (auto &order : orders) {
			auto descending = ResolveDescending(order.GetString("type"));
			auto nulls_first = ResolveNullsFirst(order.GetString("null_order"), descending);
			auto expr = order.Get("expression");
			if (!expr) {
				Decline("an ORDER BY without expression");
			}
			std::vector<std::string> keys;
			OrderedColumn column;
			if (IsStar(*expr)) {
				if (!select_list || !is_select || FirstStar(*select_list) != select_list->size()) {
					Decline("ORDER BY ALL without a star-free select list");
				}
				for (idx_t i = 0; i < select_list->size(); i++) {
					OrderedColumn all_column;
					all_column.entry = &(*select_list)[i];
					all_column.position = i + 1;
					keys.push_back(write_column(std::to_string(i + 1), all_column));
				}
			} else if (select_list && TryGetOrderedColumn(*expr, *select_list, column)) {
				std::string key;
				if (!is_select && expr->GetString("class") == "COLUMN_REF") {
					// a result column of a set operation, by the name the leftmost SELECT gives it
					auto alias = column.entry->GetString("alias");
					key = pgutil::WriteIdentifier(alias.empty() ? ColumnName(*column.entry) : alias);
				} else {
					key = WriteOrderingKey(*expr, Clause::ORDER_BY);
				}
				keys.push_back(write_column(key, column));
			} else if (binary_collation) {
				keys.push_back(WriteOrderingKey(*expr, Clause::ORDER_BY));
			} else if (!node) {
				keys.push_back(WriteOrderedOperand(WriteOrderingKey(*expr, Clause::ORDER_BY), InferType(*expr)));
			} else {
				if (!is_select) {
					Decline("unsupported ORDER BY of a set operation");
				}
				auto type = InferType(*expr);
				if (GetStringOrdering(type) == StringOrdering::NONE) {
					keys.push_back(WriteOrderingKey(*expr, Clause::ORDER_BY));
				} else if (has_distinct) {
					Decline("the string ordering of the database differs from DuckDB's");
				} else {
					keys.push_back(WriteOrderedOperand(WriteOrderingKey(*expr, Clause::ORDER_BY), type));
				}
			}
			for (auto &key : keys) {
				if (!result.empty()) {
					result += ", ";
				}
				result += key;
				result += descending ? " DESC" : " ASC";
				result += nulls_first ? " NULLS FIRST" : " NULLS LAST";
			}
		}
		return result;
	}

	std::string WriteOrderedOperand(const std::string &expr, const PType &type) {
		if (binary_collation) {
			return expr;
		}
		switch (GetStringOrdering(type)) {
		case StringOrdering::NONE:
			return expr;
		case StringOrdering::COLLATABLE: {
			bool is_list = type.id == LogicalTypeId::LIST;
			return "CAST(" + expr + (is_list ? " AS TEXT[])" : " AS TEXT)") + " COLLATE \"C\"";
		}
		default:
			Decline("the string ordering of the database differs from DuckDB's");
		}
	}

	std::string WriteOrderedExpression(const JSONValue &expr) {
		auto expr_str = WriteExpression(expr);
		if (binary_collation) {
			return expr_str;
		}
		return WriteOrderedOperand(expr_str, InferType(expr));
	}

	//===--------------------------------------------------------------------===//
	// Table references
	//===--------------------------------------------------------------------===//
	const PgTableInfo &FindTable(const JSONValue &ref) {
		auto catalog = ref.GetString("catalog_name");
		auto &database = transaction.GetDatabase();
		if (!catalog.empty() && !CIEquals(catalog, database.GetName())) {
			Decline("a table of another catalog");
		}
		auto qualified = ref.Get("qualified_name");
		if (qualified && qualified->GetItems("path").size() > 3) {
			Decline("a table of a nested schema");
		}
		auto schema_name = ref.GetString("schema_name");
		auto table_name = ref.GetString("table_name");
		PgSchema *schema = nullptr;
		if (!schema_name.empty()) {
			schema = transaction.GetSchema(context, schema_name);
		}
		if (!schema && (schema_name.empty() || schema_name == "main")) {
			schema = transaction.GetSchema(context, database.GetDefaultSchema());
		}
		if (!schema) {
			Decline("the unknown schema " + schema_name);
		}
		auto entry = transaction.GetTable(context, *schema, table_name);
		auto table = entry ? dynamic_cast<PgTable *>(entry) : nullptr;
		if (!table) {
			Decline("the unknown table " + table_name);
		}
		auto &info = table->GetInfo();
		if (std::find(seen_tables.begin(), seen_tables.end(), &info) == seen_tables.end()) {
			seen_tables.push_back(&info);
		}
		return info;
	}

	//! A column of a table that the query reads or writes: its type is checked before the query is executed
	void UseColumn(const PgColumnInfo *column) {
		for (auto table : seen_tables) {
			auto &columns = table->columns;
			if (columns.empty()) {
				continue;
			}
			std::less<const PgColumnInfo *> less;
			if (!less(column, &columns.front()) && !less(&columns.back(), column)) {
				used_columns[table].insert(static_cast<idx_t>(column - &columns.front()));
				return;
			}
		}
	}

	//! All the columns of a table, e.g. of a * over it
	void UseAllColumns(const PgTableInfo &info) {
		for (auto &column : info.columns) {
			UseColumn(&column);
		}
	}

	std::string WriteTableAlias(const JSONValue &ref) {
		std::string result;
		auto alias = ref.GetString("alias");
		if (!alias.empty()) {
			result += " AS " + pgutil::WriteIdentifier(alias);
		}
		auto &column_aliases = ref.GetItems("column_name_alias");
		if (!column_aliases.empty()) {
			result += "(";
			for (idx_t i = 0; i < column_aliases.size(); i++) {
				result += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(column_aliases[i].text);
			}
			result += ")";
		}
		return result;
	}

	//! Renames the columns of a relation as its column aliases say
	static void ApplyColumnAliases(const JSONValue &ref, Relation &relation) {
		auto &column_aliases = ref.GetItems("column_name_alias");
		for (idx_t i = 0; i < column_aliases.size() && i < relation.columns.size(); i++) {
			relation.columns[i].first = column_aliases[i].text;
		}
	}

	std::string WriteTableRef(const JSONValue &ref, bool lateral, std::vector<Relation> &relations) {
		auto type = ref.GetString("type");
		auto sample = ref.Get("sample");
		if (sample && sample->kind != JSONValue::Kind::NUL) {
			Decline("a sample");
		}
		if (type == "BASE_TABLE") {
			auto at_clause = ref.Get("at_clause");
			if (at_clause && at_clause->kind != JSONValue::Kind::NUL) {
				Decline("an AT clause");
			}
			auto qualified = ref.Get("qualified_name");
			bool is_qualified = !ref.GetString("schema_name").empty() || !ref.GetString("catalog_name").empty() ||
			                    (qualified && qualified->GetItems("path").size() > 1);
			auto cte = FindCTE(ref.GetString("table_name"));
			if (cte && is_qualified) {
				Decline("a table with the name of a CTE");
			}
			if (cte) {
				Relation relation = *cte;
				auto alias = ref.GetString("alias");
				if (!alias.empty()) {
					relation.binding = alias;
				}
				ApplyColumnAliases(ref, relation);
				relations.push_back(std::move(relation));
				return pgutil::WriteIdentifier(cte->binding) + WriteTableAlias(ref);
			}
			auto &info = FindTable(ref);
			Relation relation;
			auto alias = ref.GetString("alias");
			relation.binding = alias.empty() ? info.name : alias;
			relation.info = &info;
			if (!ref.GetItems("column_name_alias").empty()) {
				for (auto &column : info.columns) {
					relation.columns.emplace_back(column.name, PType::FromPg(column.type));
				}
				ApplyColumnAliases(ref, relation);
			}
			for (auto &column : info.columns) {
				if (column.type.id == LogicalTypeId::TIMESTAMP_TZ || column.type.id == LogicalTypeId::TIME_TZ) {
					requires_time_zone = true;
				}
			}
			relations.push_back(std::move(relation));
			auto result = pgutil::WriteIdentifier(info.schema) + "." + pgutil::WriteIdentifier(info.name);
			auto table_alias = WriteTableAlias(ref);
			if (alias.empty() && !ref.GetItems("column_name_alias").empty()) {
				table_alias = " AS " + pgutil::WriteIdentifier(info.name) + table_alias;
			}
			return result + table_alias;
		}
		if (type == "JOIN") {
			auto left = ref.Get("left");
			auto right = ref.Get("right");
			if (!left || !right) {
				Decline("a join without inputs");
			}
			auto join_type = ref.GetString("join_type");
			auto ref_type = ref.GetString("ref_type");
			if (!ref.GetString("alias").empty() || !ref.GetItems("column_name_alias").empty()) {
				Decline("a join with an alias");
			}
			if ((join_type == "SEMI" || join_type == "ANTI") && (ref_type == "REGULAR" || ref_type.empty())) {
				return WriteSemiJoin(ref, *left, *right, join_type == "SEMI", relations);
			}
			auto left_start = relations.size();
			std::string result = "(" + WriteTableRef(*left, false, relations) + " ";
			auto right_start = relations.size();
			bool lateral_right = false;
			bool natural = ref_type == "NATURAL";
			if (ref_type == "CROSS") {
				result += "CROSS JOIN ";
				lateral_right = true;
			} else if (ref_type == "REGULAR" || ref_type.empty() || natural) {
				if (natural) {
					result += "NATURAL ";
				}
				if (join_type == "INNER") {
					result += "INNER JOIN ";
					lateral_right = true;
				} else if (join_type == "LEFT") {
					result += "LEFT JOIN ";
					lateral_right = true;
				} else if (join_type == "RIGHT") {
					result += "RIGHT JOIN ";
				} else if (join_type == "OUTER" || join_type == "FULL") {
					result += "FULL OUTER JOIN ";
				} else {
					Decline("a join of type " + join_type);
				}
			} else {
				Decline("a join of type " + ref_type);
			}
			result += WriteTableRef(*right, lateral_right, relations);
			auto condition = ref.Get("condition");
			auto &using_columns = ref.GetItems("using_columns");
			if (natural) {
				if (condition && condition->kind != JSONValue::Kind::NUL) {
					Decline("a NATURAL join with a condition");
				}
				// the columns both sides have
				for (idx_t i = left_start; i < right_start; i++) {
					for (idx_t k = right_start; k < relations.size(); k++) {
						if (!relations[i].known || !relations[k].known) {
							Decline("a NATURAL join of relations whose columns are not known");
						}
					}
				}
				auto names = [&](idx_t start, idx_t end) {
					std::vector<std::string> result;
					for (idx_t i = start; i < end; i++) {
						if (!relations[i].columns.empty() || !relations[i].info) {
							for (auto &column : relations[i].columns) {
								result.push_back(column.first);
							}
						} else {
							for (auto &column : relations[i].info->columns) {
								result.push_back(column.name);
							}
						}
					}
					return result;
				};
				auto left_names = names(left_start, right_start);
				auto right_names = names(right_start, relations.size());
				for (auto &name : left_names) {
					for (auto &other : right_names) {
						if (CIEquals(name, other)) {
							scopes.back().using_columns.push_back(name);
						}
					}
				}
				return result + ")";
			}
			if (condition && condition->kind != JSONValue::Kind::NUL) {
				result += " ON " + WriteExpression(*condition);
			} else if (!using_columns.empty()) {
				if (join_type != "INNER" && join_type != "LEFT") {
					// the merged column of a RIGHT or FULL join is not the column of the left side
					Decline("a " + join_type + " join with USING");
				}
				result += " USING (";
				for (idx_t i = 0; i < using_columns.size(); i++) {
					result += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(using_columns[i].text);
					scopes.back().using_columns.push_back(using_columns[i].text);
				}
				result += ")";
			} else if (ref_type != "CROSS") {
				result += " ON TRUE";
			}
			return result + ")";
		}
		if (type == "SUBQUERY") {
			auto statement = ref.Get("subquery");
			auto node = statement ? statement->Get("node") : nullptr;
			if (!node) {
				Decline("a subquery without query");
			}
			auto alias = ref.GetString("alias");
			std::string result = lateral ? "LATERAL (" : "(";
			// a lateral subquery sees the relations before it
			auto saved_scopes_size = scopes.size();
			result += WriteQueryNode(*node) + ")";
			(void)saved_scopes_size;
			Relation relation = QueryRelation(*node);
			relation.binding = alias;
			ApplyColumnAliases(ref, relation);
			if (alias.empty()) {
				// older Postgres versions require an alias for every subquery
				std::string unnamed = "unnamed_subquery";
				if (unnamed_subquery_index > 0) {
					unnamed += std::to_string(unnamed_subquery_index);
				}
				unnamed_subquery_index++;
				result += " AS " + pgutil::WriteIdentifier(unnamed);
				relation.binding = unnamed;
			}
			relations.push_back(std::move(relation));
			return result + WriteTableAlias(ref);
		}
		if (type == "EXPRESSION_LIST") {
			return WriteValuesList(ref, relations);
		}
		if (type == "TABLE_FUNCTION") {
			return WriteTableFunction(ref, lateral, relations);
		}
		Decline("a table reference of type " + type);
	}

	//! A SEMI / ANTI join filters its left side, which keeps the name it is bound to
	std::string WriteSemiJoin(const JSONValue &ref, const JSONValue &left, const JSONValue &right, bool semi,
	                          std::vector<Relation> &relations) {
		auto condition = ref.Get("condition");
		if (!condition || condition->kind == JSONValue::Kind::NUL || !ref.GetItems("using_columns").empty()) {
			Decline("a SEMI / ANTI join without condition");
		}
		if (!left.GetItems("column_name_alias").empty()) {
			Decline("a SEMI / ANTI join with column aliases");
		}
		auto alias = left.GetString("alias");
		auto left_type = left.GetString("type");
		if (alias.empty() && left_type != "BASE_TABLE") {
			Decline("a SEMI / ANTI join of an unnamed relation");
		}
		auto left_start = relations.size();
		auto result = "(SELECT * FROM " + WriteTableRef(left, false, relations) + " WHERE ";
		if (relations.size() != left_start + 1) {
			Decline("a SEMI / ANTI join of a join");
		}
		auto binding = relations.back().binding;
		result += semi ? "EXISTS" : "NOT EXISTS";
		result += " (SELECT 1 FROM " + WriteTableRef(right, true, relations) + " WHERE " + WriteExpression(*condition) +
		          ")) AS " + pgutil::WriteIdentifier(binding);
		// the right side is visible in the condition only
		relations.resize(left_start + 1);
		return result + WriteTableAlias(ref);
	}

	std::string WriteValuesList(const JSONValue &ref, std::vector<Relation> &relations) {
		auto &rows = ref.GetItems("values");
		if (rows.empty() || rows[0].items.empty()) {
			Decline("an empty VALUES list");
		}
		auto column_count = rows[0].items.size();
		std::vector<PType> types(column_count, PType(LogicalTypeId::SQLNULL));
		std::string result = "(VALUES ";
		for (idx_t row = 0; row < rows.size(); row++) {
			auto &values = rows[row].items;
			if (values.size() != column_count) {
				Decline("VALUES rows of different lengths");
			}
			result += (row > 0 ? ", (" : "(") + WriteExpressionList(values) + ")";
			for (idx_t col = 0; col < column_count; col++) {
				auto type = InferType(values[col]);
				if (type.id == LogicalTypeId::SQLNULL) {
					continue;
				}
				if (types[col].id == LogicalTypeId::SQLNULL) {
					types[col] = type;
				} else if (types[col] != type) {
					types[col] = PType();
				}
			}
		}
		result += ")";
		for (auto &type : types) {
			if (!type.Known() || type.id == LogicalTypeId::SQLNULL) {
				// Postgres types the column from its values, which DuckDB may do differently
				Decline("a VALUES column whose type cannot be determined");
			}
		}
		// name the relation and its columns the way DuckDB does (Postgres names the columns column1, ...)
		auto alias = ref.GetString("alias");
		Relation relation;
		relation.binding = alias.empty() ? std::string("valueslist") : alias;
		auto &expected_names = ref.GetItems("expected_names");
		auto &column_aliases = ref.GetItems("column_name_alias");
		result += " AS " + pgutil::WriteIdentifier(relation.binding) + "(";
		for (idx_t col = 0; col < column_count; col++) {
			std::string name;
			if (col < column_aliases.size()) {
				name = column_aliases[col].text;
			} else if (col < expected_names.size()) {
				name = expected_names[col].text;
			} else {
				name = "col" + std::to_string(col);
			}
			result += (col > 0 ? ", " : "") + pgutil::WriteIdentifier(name);
			relation.columns.emplace_back(name, types[col]);
		}
		relations.push_back(std::move(relation));
		return result + ")";
	}

	std::string WriteTableFunction(const JSONValue &ref, bool lateral, std::vector<Relation> &relations) {
		auto function = ref.Get("function");
		if (!function || function->GetString("class") != "FUNCTION") {
			Decline("a table function that is not a function call");
		}
		auto qualified = function->Get("qualified_name");
		if (!function->GetString("schema").empty() || !function->GetString("catalog").empty() ||
		    (qualified && qualified->GetItems("path").size() > 1)) {
			Decline("a qualified table function");
		}
		auto name = FunctionName(*function);
		auto arguments = Arguments(*function);
		std::vector<PType> types;
		bool integers = !arguments.empty();
		for (auto argument : arguments) {
			types.push_back(InferType(*argument));
			integers = integers && IsIntegerType(types.back()) && types.back().id != LogicalTypeId::HUGEINT;
		}
		auto bigint = [&](idx_t i) {
			return "CAST(" + WriteExpression(*arguments[i]) + " AS BIGINT)";
		};
		std::string result = lateral ? "LATERAL " : "";
		PType column_type(LogicalTypeId::BIGINT);
		if (name == "range" && integers && arguments.size() <= 3) {
			// DuckDB's range excludes the upper bound
			int64_t step = 1;
			if (arguments.size() == 3) {
				Constant constant;
				if (!TryGetConstant(*arguments[2], constant) || constant.is_null) {
					Decline("a range with a step that is not a constant");
				}
				step = std::strtoll(constant.text.c_str(), nullptr, 10);
				if (step == 0) {
					Decline("a range with a zero step");
				}
			}
			auto start = arguments.size() == 1 ? std::string("CAST(0 AS BIGINT)") : bigint(0);
			auto end = arguments.size() == 1 ? bigint(0) : bigint(1);
			result += "generate_series(" + start + ", " + end + (step > 0 ? " - 1" : " + 1");
			result += arguments.size() == 3 ? ", " + bigint(2) + ")" : ")";
		} else if (name == "generate_series" && integers && (arguments.size() == 2 || arguments.size() == 3)) {
			if (arguments.size() == 3) {
				Constant constant;
				if (!TryGetConstant(*arguments[2], constant) || constant.is_null ||
				    std::strtoll(constant.text.c_str(), nullptr, 10) == 0) {
					Decline("a generate_series with a step that is not a non-zero constant");
				}
			}
			result += "generate_series(" + bigint(0) + ", " + bigint(1) +
			          (arguments.size() == 3 ? ", " + bigint(2) : "") + ")";
		} else if (name == "generate_series" && arguments.size() == 3 && types[0].id == LogicalTypeId::TIMESTAMP &&
		           types[1].id == LogicalTypeId::TIMESTAMP && types[2].id == LogicalTypeId::INTERVAL) {
			result += "generate_series(" + WriteArgumentList(arguments) + ")";
			column_type = PType(LogicalTypeId::TIMESTAMP);
		} else {
			Decline("the table function " + name);
		}
		auto ordinality = ref.GetString("with_ordinality");
		bool with_ordinality = ordinality == "WITH_ORDINALITY";
		if (with_ordinality) {
			result += " WITH ORDINALITY";
		} else if (!ordinality.empty() && ordinality != "WITHOUT_ORDINALITY") {
			Decline("the ordinality " + ordinality);
		}
		// a single-column table function is named after the function by default
		auto alias = ref.GetString("alias");
		Relation relation;
		relation.binding = alias.empty() ? name : alias;
		// as in Postgres, the alias of a single-column function also names its column
		relation.columns.emplace_back(relation.binding, column_type);
		if (with_ordinality) {
			relation.columns.emplace_back("ordinality", PType(LogicalTypeId::BIGINT));
		}
		auto &column_aliases = ref.GetItems("column_name_alias");
		if (column_aliases.size() > relation.columns.size()) {
			Decline("more column aliases than columns");
		}
		ApplyColumnAliases(ref, relation);
		result += " AS " + pgutil::WriteIdentifier(relation.binding);
		if (!column_aliases.empty()) {
			result += "(";
			for (idx_t i = 0; i < column_aliases.size(); i++) {
				result += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(column_aliases[i].text);
			}
			result += ")";
		}
		relations.push_back(std::move(relation));
		return result;
	}

	//===--------------------------------------------------------------------===//
	// Column references
	//===--------------------------------------------------------------------===//
	struct ResolvedColumn {
		const Relation *relation = nullptr;
		const PgColumnInfo *column = nullptr;
		//! The index of the column of a relation with known columns
		idx_t index = 0;
		bool found = false;
	};

	static const PgColumnInfo *FindTableColumn(const PgTableInfo &info, const std::string &name) {
		const PgColumnInfo *result = nullptr;
		for (auto &column : info.columns) {
			if (column.name == name) {
				return &column;
			}
			if (CIEquals(column.name, name)) {
				if (result) {
					Decline("the ambiguous column " + name);
				}
				result = &column;
			}
		}
		return result;
	}

	//! Finds a column of a relation. Returns false if the relation does not have it
	static bool FindRelationColumn(const Relation &relation, const std::string &name, ResolvedColumn &result) {
		if (!relation.columns.empty() || !relation.info) {
			for (idx_t i = 0; i < relation.columns.size(); i++) {
				if (CIEquals(relation.columns[i].first, name)) {
					result.relation = &relation;
					result.index = i;
					result.found = true;
					if (relation.info && relation.columns.size() == relation.info->columns.size()) {
						result.column = &relation.info->columns[i];
					}
					return true;
				}
			}
			return false;
		}
		auto column = FindTableColumn(*relation.info, name);
		if (!column) {
			return false;
		}
		result.relation = &relation;
		result.column = column;
		result.found = true;
		return true;
	}

	//! Resolves an unqualified name in a scope: false when it is not a column of the scope. Declines when it is
	//! unknown whether it is one.
	static bool ResolveInScope(const SelectScope &scope, const std::string &name, ResolvedColumn &result) {
		idx_t matches = 0;
		bool unknown = false;
		bool is_using_column = false;
		for (auto &column : scope.using_columns) {
			is_using_column = is_using_column || CIEquals(column, name);
		}
		for (auto &relation : scope.relations) {
			if (!relation.known) {
				unknown = true;
				continue;
			}
			ResolvedColumn candidate;
			if (FindRelationColumn(relation, name, candidate)) {
				matches++;
				if (matches == 1 || !is_using_column) {
					result = candidate;
				}
			}
		}
		if (matches > 1 && is_using_column) {
			matches = 1;
		}
		if (matches > 1) {
			Decline("the ambiguous column " + name);
		}
		if (unknown) {
			Decline("a column of a relation whose columns are not known");
		}
		return matches == 1;
	}

	//! The type DuckDB reads a column as, as Postgres has to produce it
	static std::string ColumnReadType(const PgColumnInfo &column) {
		if (column.type.info == PgTypeAnnotation::NUMERIC_AS_DOUBLE) {
			return "DOUBLE PRECISION";
		}
		if (column.type.id == LogicalTypeId::VARCHAR) {
			auto pg_type = pgutil::Lower(column.pg_type_sql);
			bool text = pg_type == "text" || pg_type.rfind("character varying", 0) == 0 ||
			            pg_type.rfind("character", 0) == 0 || pg_type.rfind("varchar", 0) == 0 || pg_type == "name" ||
			            pg_type.rfind("bpchar", 0) == 0;
			bool standard = column.type.info == PgTypeAnnotation::STANDARD ||
			                column.type.info == PgTypeAnnotation::FIXED_LENGTH_CHAR;
			if (!text || !standard) {
				return "TEXT";
			}
		}
		return std::string();
	}

	static bool SupportsColumnType(const PgType &type, bool in_list = false) {
		switch (type.id) {
		case LogicalTypeId::BOOLEAN:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE:
		case LogicalTypeId::DECIMAL:
		case LogicalTypeId::VARCHAR:
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIME:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_TZ:
		case LogicalTypeId::INTERVAL:
		case LogicalTypeId::UUID:
		case LogicalTypeId::BLOB:
			break;
		case LogicalTypeId::LIST:
			// one-dimensional arrays
			if (in_list || type.children.size() != 1 || !SupportsColumnType(type.children[0], true)) {
				return false;
			}
			break;
		default:
			return false;
		}
		if (in_list) {
			// the elements are read as they are: no cast to the type DuckDB reads them as
			return type.info == PgTypeAnnotation::STANDARD;
		}
		switch (type.info) {
		case PgTypeAnnotation::STANDARD:
		case PgTypeAnnotation::FIXED_LENGTH_CHAR:
		case PgTypeAnnotation::NUMERIC_AS_DOUBLE:
		case PgTypeAnnotation::CAST_TO_VARCHAR:
		case PgTypeAnnotation::JSONB:
			return true;
		default:
			return false;
		}
	}

	static void CheckColumnType(const PgColumnInfo &column) {
		if (!SupportsColumnType(column.type)) {
			Decline("the column " + column.name + " of an unsupported type");
		}
		if (column.type.id == LogicalTypeId::LIST && column.type.children[0].id == LogicalTypeId::VARCHAR) {
			// arrays of types DuckDB reads as text (e.g. inet[]) compare differently
			auto pg_type = pgutil::Lower(column.pg_type_sql);
			bool text = pg_type == "text[]" || pg_type.rfind("character varying", 0) == 0 ||
			            pg_type.rfind("varchar", 0) == 0 || pg_type == "name[]";
			if (!text) {
				Decline("the column " + column.name + " of an unsupported type");
			}
		}
	}

	std::string WriteResolvedColumn(const ResolvedColumn &resolved, const std::string &qualifier) {
		std::string name;
		if (resolved.column) {
			CheckColumnType(*resolved.column);
			UseColumn(resolved.column);
			name = resolved.relation->columns.empty() ? resolved.column->pg_name
			                                          : resolved.relation->columns[resolved.index].first;
		} else {
			name = resolved.relation->columns[resolved.index].first;
		}
		auto result = qualifier.empty() ? pgutil::WriteIdentifier(name)
		                                : pgutil::WriteIdentifier(qualifier) + "." + pgutil::WriteIdentifier(name);
		if (resolved.column && resolved.relation->columns.empty()) {
			auto read_type = ColumnReadType(*resolved.column);
			if (!read_type.empty()) {
				result = "CAST(" + result + " AS " + read_type + ")";
			}
		}
		return result;
	}

	//! The alias of the select list of the innermost SELECT a name refers to, empty when there is none
	std::string FindSelectAlias(const std::string &name) {
		if (scopes.empty() || !scopes.back().select_list) {
			return std::string();
		}
		for (auto &item : *scopes.back().select_list) {
			auto alias = item.GetString("alias");
			if (!alias.empty() && CIEquals(alias, name)) {
				return alias;
			}
		}
		return std::string();
	}

	std::string WriteColumnRef(const JSONValue &expr, Clause clause) {
		auto &names = expr.GetItems("column_names");
		if (names.empty()) {
			Decline("a column reference without name");
		}
		if (names.size() == 1) {
			auto &name = names[0].text;
			for (idx_t i = scopes.size(); i > 0; i--) {
				auto alias = i == scopes.size() && clause != Clause::OTHER ? FindSelectAlias(name) : std::string();
				if (!alias.empty()) {
					// GROUP BY and ORDER BY refer to the columns of the result in DuckDB first
					ResolvedColumn shadowed;
					if (clause == Clause::GROUP_BY && ResolveInScope(scopes[i - 1], name, shadowed)) {
						Decline("a GROUP BY alias that is also the name of a column");
					}
					return pgutil::WriteIdentifier(alias);
				}
				ResolvedColumn resolved;
				if (on_conflict_target && i == on_conflict_scope &&
				    FindRelationColumn(*on_conflict_target, name, resolved)) {
					// unqualified columns of ON CONFLICT DO UPDATE are the existing row in DuckDB, in Postgres they
					// could also be the excluded one
					return WriteResolvedColumn(resolved, on_conflict_target->binding);
				}
				if (ResolveInScope(scopes[i - 1], name, resolved)) {
					return WriteResolvedColumn(resolved, std::string());
				}
			}
			auto lower = pgutil::Lower(name);
			if (lower == "current_date" || lower == "current_timestamp" || lower == "localtimestamp") {
				requires_time_zone = true;
				return pgutil::Upper(lower);
			}
			Decline("the column " + name);
		}
		if (names.size() == 2) {
			auto &binding = names[0].text;
			auto &name = names[1].text;
			for (idx_t i = scopes.size(); i > 0; i--) {
				for (auto &relation : scopes[i - 1].relations) {
					if (!CIEquals(relation.binding, binding)) {
						continue;
					}
					if (!relation.known) {
						return pgutil::WriteIdentifier(relation.binding) + "." + pgutil::WriteIdentifier(name);
					}
					ResolvedColumn resolved;
					if (!FindRelationColumn(relation, name, resolved)) {
						Decline("the column " + binding + "." + name);
					}
					return WriteResolvedColumn(resolved, relation.binding);
				}
			}
		}
		Decline("a qualified column reference");
	}

	PType ColumnRefType(const JSONValue &expr) {
		auto &names = expr.GetItems("column_names");
		if (names.size() == 1) {
			auto &name = names[0].text;
			for (idx_t i = scopes.size(); i > 0; i--) {
				ResolvedColumn resolved;
				try {
					bool on_conflict_column = on_conflict_target && i == on_conflict_scope &&
					                          FindRelationColumn(*on_conflict_target, name, resolved);
					if (!on_conflict_column && !ResolveInScope(scopes[i - 1], name, resolved)) {
						continue;
					}
				} catch (NotPushable &) {
					return PType();
				}
				if (resolved.column) {
					return PType::FromPg(resolved.column->type);
				}
				return resolved.relation->columns[resolved.index].second;
			}
			return PType();
		}
		if (names.size() == 2) {
			for (idx_t i = scopes.size(); i > 0; i--) {
				for (auto &relation : scopes[i - 1].relations) {
					if (!CIEquals(relation.binding, names[0].text) || !relation.known) {
						continue;
					}
					ResolvedColumn resolved;
					try {
						if (!FindRelationColumn(relation, names[1].text, resolved)) {
							return PType();
						}
					} catch (NotPushable &) {
						return PType();
					}
					if (resolved.column) {
						return PType::FromPg(resolved.column->type);
					}
					return relation.columns[resolved.index].second;
				}
			}
		}
		return PType();
	}

	//===--------------------------------------------------------------------===//
	// Constants
	//===--------------------------------------------------------------------===//
	static std::string StripSeparators(const std::string &text) {
		std::string result;
		for (auto c : text) {
			if (c != '_') {
				result += c;
			}
		}
		return result;
	}

	//! The constant a literal is, as DuckDB reads it
	static bool LiteralConstant(const JSONValue &literal, Constant &result) {
		auto kind = literal.GetString("kind");
		auto text = literal.GetString("text");
		if (kind == "NULL_LITERAL") {
			result.type = PType(LogicalTypeId::SQLNULL);
			result.is_null = true;
			return true;
		}
		if (kind == "BOOLEAN") {
			result.type = PType(LogicalTypeId::BOOLEAN);
			result.text = text == "true" ? "true" : "false";
			return true;
		}
		if (kind == "INTEGER") {
			auto digits = StripSeparators(text);
			bool negative = !digits.empty() && digits[0] == '-';
			auto magnitude = negative ? digits.substr(1) : digits;
			while (magnitude.size() > 1 && magnitude[0] == '0') {
				magnitude = magnitude.substr(1);
			}
			if (magnitude.empty() || magnitude.size() > 38) {
				return false;
			}
			errno = 0;
			char *end = nullptr;
			auto value = std::strtoll(digits.c_str(), &end, 10);
			if (errno == 0 && *end == '\0') {
				result.type = value >= INT32_MIN && value <= INT32_MAX ? PType(LogicalTypeId::INTEGER)
				                                                       : PType(LogicalTypeId::BIGINT);
				result.text = std::to_string(value);
			} else {
				result.type = PType(LogicalTypeId::HUGEINT);
				result.text = (negative ? "-" : "") + magnitude;
			}
			return true;
		}
		if (kind == "NUMERIC") {
			auto digits = StripSeparators(text);
			if (digits.find_first_of("eE") != std::string::npos) {
				// DuckDB reads a number with an exponent as a DOUBLE
				result.type = PType(LogicalTypeId::DOUBLE);
				errno = 0;
				char *end = nullptr;
				auto value = std::strtod(digits.c_str(), &end);
				if (!end || *end != '\0') {
					return false;
				}
				if (std::isinf(value)) {
					// e.g. -1e1000, as DuckDB writes an infinite DOUBLE
					result.text = value < 0 ? "-inf" : "inf";
				} else {
					result.text = digits;
				}
				return true;
			}
			bool negative = !digits.empty() && digits[0] == '-';
			if (negative) {
				digits = digits.substr(1);
			}
			auto dot = digits.find('.');
			auto integer_part = dot == std::string::npos ? digits : digits.substr(0, dot);
			auto fraction = dot == std::string::npos ? std::string() : digits.substr(dot + 1);
			while (!integer_part.empty() && integer_part[0] == '0') {
				integer_part = integer_part.substr(1);
			}
			auto width = integer_part.size() + fraction.size();
			if (width == 0 || width > 38 || fraction.empty()) {
				return false;
			}
			result.type = PType::Decimal(static_cast<uint8_t>(width), static_cast<uint8_t>(fraction.size()));
			result.text =
			    std::string(negative ? "-" : "") + (integer_part.empty() ? "0" : integer_part) + "." + fraction;
			return true;
		}
		if (kind == "STRING") {
			result.type = PType(LogicalTypeId::VARCHAR);
			result.text = text;
			return true;
		}
		if (kind == "HEX") {
			// a BLOB constant, e.g. a folded cast: its bytes as hexadecimal digits, kept in DuckDB's \xHH text
			if (text.size() % 2 != 0 || text.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
				return false;
			}
			result.type = PType(LogicalTypeId::BLOB);
			result.text.clear();
			for (idx_t i = 0; i < text.size(); i += 2) {
				result.text += "\\x" + text.substr(i, 2);
			}
			return true;
		}
		return false;
	}

	//! Casts a constant as DuckDB does
	bool CastConstant(const Constant &constant, const PType &target, Constant &result) {
		if (constant.is_null) {
			result.type = target;
			result.is_null = true;
			return true;
		}
		if (constant.type == target) {
			result = constant;
			return true;
		}
		try {
			auto source = Value::Create(factory, varchar_t(constant.text))
			                  .Cast(factory, factory.ParseType(constant.type.DuckDBName()));
			auto cast = source.Cast(factory, factory.ParseType(target.DuckDBName()));
			if (cast.IsNull()) {
				return false;
			}
			result.type = target;
			result.is_null = false;
			result.text = cast.ToText();
			return true;
		} catch (NotPushable &) {
			return false;
		} catch (std::exception &) {
			return false;
		}
	}

	//! The type a cast casts to, invalid when it is not a type the writer knows
	static PType CastTargetType(const JSONValue &expr) {
		auto type_expr = expr.Get("type_expr");
		if (!type_expr || type_expr->kind != JSONValue::Kind::OBJECT) {
			return PType();
		}
		if (!type_expr->GetString("catalog").empty() || !type_expr->GetString("schema").empty()) {
			return PType();
		}
		auto name = pgutil::Lower(type_expr->GetString("type_name"));
		auto &children = type_expr->GetItems("children");
		std::vector<int64_t> modifiers;
		for (auto &child : children) {
			Constant constant;
			auto literal = child.Get("literal");
			if (child.GetString("class") != "CONSTANT" || !literal || !LiteralConstant(*literal, constant) ||
			    !IsIntegerType(constant.type)) {
				return PType();
			}
			modifiers.push_back(std::strtoll(constant.text.c_str(), nullptr, 10));
		}
		static const std::map<std::string, LogicalTypeId> SIMPLE = {
		    {"boolean", LogicalTypeId::BOOLEAN},
		    {"bool", LogicalTypeId::BOOLEAN},
		    {"logical", LogicalTypeId::BOOLEAN},
		    {"smallint", LogicalTypeId::SMALLINT},
		    {"int2", LogicalTypeId::SMALLINT},
		    {"short", LogicalTypeId::SMALLINT},
		    {"integer", LogicalTypeId::INTEGER},
		    {"int", LogicalTypeId::INTEGER},
		    {"int4", LogicalTypeId::INTEGER},
		    {"signed", LogicalTypeId::INTEGER},
		    {"bigint", LogicalTypeId::BIGINT},
		    {"int8", LogicalTypeId::BIGINT},
		    {"long", LogicalTypeId::BIGINT},
		    {"hugeint", LogicalTypeId::HUGEINT},
		    {"int128", LogicalTypeId::HUGEINT},
		    {"real", LogicalTypeId::FLOAT},
		    {"float4", LogicalTypeId::FLOAT},
		    {"float", LogicalTypeId::FLOAT},
		    {"double", LogicalTypeId::DOUBLE},
		    {"float8", LogicalTypeId::DOUBLE},
		    {"varchar", LogicalTypeId::VARCHAR},
		    {"text", LogicalTypeId::VARCHAR},
		    {"string", LogicalTypeId::VARCHAR},
		    {"char", LogicalTypeId::VARCHAR},
		    {"bpchar", LogicalTypeId::VARCHAR},
		    {"date", LogicalTypeId::DATE},
		    {"time", LogicalTypeId::TIME},
		    {"timestamp", LogicalTypeId::TIMESTAMP},
		    // the name DuckDB writes for TIMESTAMP when it folds a constant
		    {"timestamp_us", LogicalTypeId::TIMESTAMP},
		    {"datetime", LogicalTypeId::TIMESTAMP},
		    {"timestamptz", LogicalTypeId::TIMESTAMP_TZ},
		    {"interval", LogicalTypeId::INTERVAL},
		    {"uuid", LogicalTypeId::UUID},
		    {"blob", LogicalTypeId::BLOB},
		    {"bytea", LogicalTypeId::BLOB},
		    {"binary", LogicalTypeId::BLOB},
		    {"varbinary", LogicalTypeId::BLOB},
		    {"timestamp with time zone", LogicalTypeId::TIMESTAMP_TZ}};
		if (name == "decimal" || name == "numeric" || name == "dec") {
			if (modifiers.empty()) {
				return PType::Decimal(18, 3);
			}
			auto width = modifiers[0];
			auto scale = modifiers.size() > 1 ? modifiers[1] : 0;
			if (modifiers.size() > 2 || width < 1 || width > 38 || scale < 0 || scale > width) {
				return PType();
			}
			return PType::Decimal(static_cast<uint8_t>(width), static_cast<uint8_t>(scale));
		}
		auto entry = SIMPLE.find(name);
		if (entry == SIMPLE.end()) {
			return PType();
		}
		if (!modifiers.empty() && entry->second != LogicalTypeId::VARCHAR) {
			return PType();
		}
		return PType(entry->second);
	}

	//! The value of a constant expression: a literal, or a cast of one
	bool TryGetConstant(const JSONValue &expr, Constant &result) {
		auto expression_class = expr.GetString("class");
		if (expression_class == "CONSTANT") {
			auto literal = expr.Get("literal");
			return literal && LiteralConstant(*literal, result);
		}
		if (expression_class == "CAST") {
			auto try_cast = expr.Get("try_cast");
			auto child = expr.Get("child");
			if ((try_cast && try_cast->boolean) || !child || child->GetString("class") != "CONSTANT") {
				return false;
			}
			auto target = CastTargetType(expr);
			Constant value;
			auto literal = child->Get("literal");
			if (!target.Known() || !literal || !LiteralConstant(*literal, value)) {
				return false;
			}
			return CastConstant(value, target, result);
		}
		if (expression_class == "FUNCTION") {
			return TryGetIntervalConstant(expr, result);
		}
		return false;
	}

	//! An interval literal such as INTERVAL 2 DAY, which the parser writes as to_days(2)
	bool TryGetIntervalConstant(const JSONValue &expr, Constant &result) {
		static const std::map<std::string, std::string> UNITS = {{"to_years", "years"},
		                                                         {"to_months", "months"},
		                                                         {"to_weeks", "weeks"},
		                                                         {"to_days", "days"},
		                                                         {"to_hours", "hours"},
		                                                         {"to_minutes", "minutes"},
		                                                         {"to_seconds", "seconds"},
		                                                         {"to_milliseconds", "milliseconds"},
		                                                         {"to_microseconds", "microseconds"}};
		// a folded interval constant is written as system.main.add(add(to_months(m), to_days(d)), to_microseconds(u))
		auto qualified = expr.Get("qualified_name");
		bool system_function = false;
		if (qualified) {
			auto &path = qualified->GetItems("path");
			system_function =
			    path.size() == 3 && pgutil::Lower(path[0].text) == "system" && pgutil::Lower(path[1].text) == "main";
		}
		bool qualified_function =
		    !expr.GetString("schema").empty() || (qualified && qualified->GetItems("path").size() > 1);
		if (qualified_function && !system_function) {
			return false;
		}
		if (FunctionName(expr) == "add") {
			auto &arguments = expr.GetItems("arguments");
			if (!system_function || arguments.size() != 2) {
				return false;
			}
			Constant left;
			Constant right;
			auto left_expr = arguments[0].Get("expression");
			auto right_expr = arguments[1].Get("expression");
			if (!left_expr || !right_expr || !TryGetIntervalConstant(*left_expr, left) ||
			    !TryGetIntervalConstant(*right_expr, right)) {
				return false;
			}
			result.type = PType(LogicalTypeId::INTERVAL);
			result.text = left.text + " " + right.text;
			return true;
		}
		auto unit = UNITS.find(FunctionName(expr));
		if (unit == UNITS.end()) {
			return false;
		}
		auto child_of = [](const JSONValue &node, const std::string &class_name) -> const JSONValue * {
			if (node.GetString("class") != class_name) {
				return nullptr;
			}
			if (class_name == "CAST") {
				return node.Get("child");
			}
			auto &arguments = node.GetItems("arguments");
			return arguments.size() == 1 ? arguments[0].Get("expression") : nullptr;
		};
		auto argument = child_of(expr, "FUNCTION");
		if (!argument) {
			return false;
		}
		// integer units take CAST(trunc(CAST(n AS DOUBLE)) AS INTEGER)
		auto trunc = child_of(*argument, "CAST");
		if (trunc && FunctionName(*trunc) == "trunc") {
			auto inner = child_of(*trunc, "FUNCTION");
			auto literal = inner ? child_of(*inner, "CAST") : nullptr;
			if (!literal) {
				return false;
			}
			argument = literal;
		}
		Constant value;
		if (!TryGetConstant(*argument, value) || value.is_null || !IsIntegerType(value.type)) {
			return false;
		}
		result.type = PType(LogicalTypeId::INTERVAL);
		result.text = value.text + " " + unit->second;
		return true;
	}

	//! The bytes of a BLOB as DuckDB writes it, where \xHH escapes a byte, as hexadecimal digits
	static std::string BlobTextToHex(const std::string &text) {
		static const char *DIGITS = "0123456789abcdef";
		auto hex_value = [](char c) -> int {
			if (c >= '0' && c <= '9') {
				return c - '0';
			}
			if (c >= 'a' && c <= 'f') {
				return c - 'a' + 10;
			}
			if (c >= 'A' && c <= 'F') {
				return c - 'A' + 10;
			}
			return -1;
		};
		std::string result;
		for (idx_t i = 0; i < text.size(); i++) {
			auto byte = static_cast<unsigned char>(text[i]);
			if (text[i] == '\\' && i + 3 < text.size() && (text[i + 1] == 'x' || text[i + 1] == 'X') &&
			    hex_value(text[i + 2]) >= 0 && hex_value(text[i + 3]) >= 0) {
				byte = static_cast<unsigned char>(hex_value(text[i + 2]) * 16 + hex_value(text[i + 3]));
				i += 3;
			}
			result += DIGITS[byte >> 4];
			result += DIGITS[byte & 0xF];
		}
		return result;
	}

	//! As the original, a date or timestamp constant is pushed only with a year from 1 to 9999
	void CheckConstantYear(const std::string &text) {
		if (text == "infinity" || text == "-infinity") {
			return;
		}
		auto digits = text.find_first_not_of("0123456789");
		if (digits == 0 || digits == std::string::npos || digits > 4 || text[digits] != '-' ||
		    text.find("(BC)") != std::string::npos || text.compare(0, digits, std::string(digits, '0')) == 0) {
			Decline("a date outside the years 1 to 9999");
		}
	}

	std::string WriteConstant(const Constant &constant) {
		if (constant.is_null) {
			if (constant.type.id == LogicalTypeId::SQLNULL) {
				return "NULL";
			}
			try {
				return "CAST(NULL AS " + WriteType(constant.type) + ")";
			} catch (NotPushable &) {
				return "NULL";
			}
		}
		auto &text = constant.text;
		switch (constant.type.id) {
		case LogicalTypeId::BOOLEAN:
			return text == "true" ? "TRUE" : "FALSE";
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::HUGEINT:
			return !text.empty() && text[0] == '-' ? "(" + text + ")" : text;
		case LogicalTypeId::DECIMAL:
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE:
			return "CAST(" + pgutil::WriteLiteral(text) + " AS " + WriteType(constant.type) + ")";
		case LogicalTypeId::VARCHAR:
			if (text.find('\0') != std::string::npos) {
				Decline("a string with a NUL byte");
			}
			if (text.find('\\') != std::string::npos) {
				std::string escaped;
				for (auto c : text) {
					escaped += c;
					if (c == '\\') {
						escaped += c;
					}
				}
				return "E" + pgutil::WriteLiteral(escaped);
			}
			return pgutil::WriteLiteral(text);
		case LogicalTypeId::DATE:
			CheckConstantYear(text);
			return "DATE " + pgutil::WriteLiteral(text);
		case LogicalTypeId::TIME:
			return "TIME " + pgutil::WriteLiteral(text);
		case LogicalTypeId::TIMESTAMP:
			CheckConstantYear(text);
			return "TIMESTAMP " + pgutil::WriteLiteral(text);
		case LogicalTypeId::TIMESTAMP_TZ:
			CheckConstantYear(text);
			requires_time_zone = true;
			return "TIMESTAMPTZ " + pgutil::WriteLiteral(text);
		case LogicalTypeId::INTERVAL:
			return "INTERVAL " + pgutil::WriteLiteral(text);
		case LogicalTypeId::UUID:
			return "UUID " + pgutil::WriteLiteral(text);
		case LogicalTypeId::BLOB:
			return "CAST(" + pgutil::WriteLiteral("\\x" + BlobTextToHex(text)) + " AS BYTEA)";
		default:
			Decline("a constant of an unsupported type");
		}
	}

	//===--------------------------------------------------------------------===//
	// Types of expressions
	//===--------------------------------------------------------------------===//
	//! The DECIMAL of DuckDB's DECIMAL addition or subtraction, when it fits 38 digits (any width limit allows that)
	static PType DecimalAddSubtractType(const PType &a, const PType &b) {
		if (a.id != LogicalTypeId::DECIMAL && b.id != LogicalTypeId::DECIMAL) {
			return PType();
		}
		uint32_t max_width = 0;
		uint32_t max_scale = 0;
		uint32_t max_width_over_scale = 0;
		for (auto type : {&a, &b}) {
			uint32_t width;
			uint32_t scale = 0;
			switch (type->id) {
			case LogicalTypeId::DECIMAL:
				width = type->width;
				scale = type->scale;
				break;
			case LogicalTypeId::TINYINT:
				width = 3;
				break;
			case LogicalTypeId::SMALLINT:
				width = 5;
				break;
			case LogicalTypeId::INTEGER:
				width = 10;
				break;
			case LogicalTypeId::BIGINT:
				width = 19;
				break;
			default:
				return PType();
			}
			if (width == 0 || scale > width) {
				return PType();
			}
			max_width = std::max(max_width, width);
			max_scale = std::max(max_scale, scale);
			max_width_over_scale = std::max(max_width_over_scale, width - scale);
		}
		auto width = std::max(max_scale + max_width_over_scale, max_width) + 1;
		if (width > 38) {
			return PType();
		}
		return PType::Decimal(uint8_t(width), uint8_t(max_scale));
	}

	//! The DECIMAL of DuckDB's DECIMAL multiplication: the widths and the scales add up. Unknown when DuckDB would
	//! clamp the width beyond 18 digits or the result does not fit 38
	static PType DecimalMultiplyType(const PType &a, const PType &b) {
		if (a.id != LogicalTypeId::DECIMAL && b.id != LogicalTypeId::DECIMAL) {
			return PType();
		}
		uint32_t width = 0;
		uint32_t scale = 0;
		uint32_t max_width = 0;
		for (auto type : {&a, &b}) {
			uint32_t type_width;
			uint32_t type_scale = 0;
			switch (type->id) {
			case LogicalTypeId::DECIMAL:
				type_width = type->width;
				type_scale = type->scale;
				break;
			case LogicalTypeId::TINYINT:
				type_width = 3;
				break;
			case LogicalTypeId::SMALLINT:
				type_width = 5;
				break;
			case LogicalTypeId::INTEGER:
				type_width = 10;
				break;
			case LogicalTypeId::BIGINT:
				type_width = 19;
				break;
			default:
				return PType();
			}
			if (type_width == 0 || type_scale > type_width) {
				return PType();
			}
			width += type_width;
			scale += type_scale;
			max_width = std::max(max_width, type_width);
		}
		if (width > 18 && max_width <= 18 && scale < 18) {
			// DuckDB keeps the result in 64 bits and checks it for overflow, as the cast to NUMERIC(18, s) does
			width = 18;
		}
		if (width > 38 || scale > width) {
			return PType();
		}
		return PType::Decimal(uint8_t(width), uint8_t(scale));
	}

	static PType CommonNumericType(const PType &a, const PType &b) {
		if (IsIntegerType(a) && IsIntegerType(b) && IntegerRank(a.id) > 0 && IntegerRank(b.id) > 0) {
			return IntegerRank(a.id) >= IntegerRank(b.id) ? a : b;
		}
		if ((a.id == LogicalTypeId::DOUBLE || a.id == LogicalTypeId::FLOAT || IsIntegerType(a)) &&
		    (b.id == LogicalTypeId::DOUBLE || b.id == LogicalTypeId::FLOAT || IsIntegerType(b))) {
			if (a.id == LogicalTypeId::FLOAT && b.id == LogicalTypeId::FLOAT) {
				return a;
			}
			return PType(LogicalTypeId::DOUBLE);
		}
		return PType();
	}

	std::vector<const JSONValue *> Arguments(const JSONValue &expr) {
		std::vector<const JSONValue *> result;
		for (auto &argument : expr.GetItems("arguments")) {
			auto expression = argument.Get("expression");
			auto name = argument.Get("name");
			if (!expression || (name && name->kind == JSONValue::Kind::STRING && !name->text.empty())) {
				Decline("a function with named arguments");
			}
			result.push_back(expression);
		}
		if (result.empty()) {
			for (auto &child : expr.GetItems("children")) {
				result.push_back(&child);
			}
		}
		return result;
	}

	static std::string FunctionName(const JSONValue &expr) {
		return pgutil::Lower(expr.GetString("function_name"));
	}

	PType InferType(const JSONValue &expr) {
		auto result = InferTypeInternal(expr);
		if (result.id == LogicalTypeId::TIMESTAMP_TZ || result.id == LogicalTypeId::TIME_TZ) {
			requires_time_zone = true;
		}
		return result;
	}

	PType InferTypeInternal(const JSONValue &expr) {
		auto expression_class = expr.GetString("class");
		auto type = expr.GetString("type");
		Constant constant;
		if (TryGetConstant(expr, constant)) {
			return constant.type;
		}
		if (expression_class == "COLUMN_REF") {
			return ColumnRefType(expr);
		}
		if (expression_class == "CAST") {
			return CastTargetType(expr);
		}
		if (expression_class == "COMPARISON" || expression_class == "CONJUNCTION" || expression_class == "BETWEEN") {
			return PType(LogicalTypeId::BOOLEAN);
		}
		if (expression_class == "SUBQUERY") {
			auto subquery_type = expr.GetString("subquery_type");
			if (subquery_type != "SCALAR") {
				return PType(LogicalTypeId::BOOLEAN);
			}
			return ScalarSubqueryType(expr);
		}
		if (expression_class == "OPERATOR") {
			if (type == "OPERATOR_IS_NULL" || type == "OPERATOR_IS_NOT_NULL" || type == "OPERATOR_NOT" ||
			    type == "COMPARE_IN" || type == "COMPARE_NOT_IN") {
				return PType(LogicalTypeId::BOOLEAN);
			}
			if (type == "GROUPING_FUNCTION") {
				return PType(LogicalTypeId::BIGINT);
			}
			if (type == "OPERATOR_COALESCE" || type == "OPERATOR_NULLIF") {
				PType result;
				for (auto &child : expr.GetItems("children")) {
					auto child_type = InferType(child);
					if (child_type.id == LogicalTypeId::SQLNULL) {
						continue;
					}
					if (!result.Known()) {
						result = child_type;
					} else if (result != child_type) {
						return PType();
					}
				}
				return result;
			}
			return PType();
		}
		if (expression_class == "CASE") {
			PType result;
			std::vector<const JSONValue *> values;
			for (auto &check : expr.GetItems("case_checks")) {
				values.push_back(check.Get("then_expr"));
			}
			values.push_back(expr.Get("else_expr"));
			for (auto value : values) {
				if (!value) {
					continue;
				}
				auto value_type = InferType(*value);
				if (value_type.id == LogicalTypeId::SQLNULL) {
					continue;
				}
				if (!result.Known()) {
					result = value_type;
				} else if (result != value_type) {
					return PType();
				}
			}
			return result;
		}
		if (expression_class == "WINDOW") {
			auto name = FunctionName(expr);
			if (name == "row_number" || name == "rank" || name == "dense_rank" || name == "rank_dense" ||
			    name == "ntile") {
				return PType(LogicalTypeId::BIGINT);
			}
			if (name == "percent_rank" || name == "cume_dist") {
				return PType(LogicalTypeId::DOUBLE);
			}
			if (name == "lead" || name == "lag" || name == "first_value" || name == "last_value" ||
			    name == "nth_value") {
				std::vector<const JSONValue *> arguments;
				try {
					arguments = WindowArguments(expr);
				} catch (NotPushable &) {
					return PType();
				}
				if (arguments.empty()) {
					return PType();
				}
				// DuckDB casts the default of lead and lag to the type of the value
				return InferType(*arguments[0]);
			}
		}
		if (expression_class == "FUNCTION" || expression_class == "WINDOW") {
			auto name = FunctionName(expr);
			std::vector<const JSONValue *> arguments;
			try {
				arguments = expression_class == "WINDOW" ? WindowArguments(expr) : Arguments(expr);
			} catch (NotPushable &) {
				return PType();
			}
			auto arg_type = [&](idx_t i) {
				return i < arguments.size() ? InferType(*arguments[i]) : PType();
			};
			if (name == "count" || name == "count_star" || name == "count_if" || name == "countif" ||
			    name == "length" || name == "len" || name == "char_length" || name == "character_length" ||
			    name == "strlen" || name == "octet_length") {
				return PType(LogicalTypeId::BIGINT);
			}
			if (name == "~~" || name == "!~~" || name == "bool_and" || name == "bool_or" || name == "starts_with" ||
			    name == "prefix" || name == "~~*" || name == "!~~*" || name == "contains" || name == "ends_with" ||
			    name == "suffix") {
				return PType(LogicalTypeId::BOOLEAN);
			}
			if (name == "||" || name == "concat" || name == "concat_ws" || name == "string_agg" ||
			    name == "group_concat" || name == "listagg") {
				return PType(LogicalTypeId::VARCHAR);
			}
			if (name == "min" || name == "max" || name == "abs" || name == "bit_and" || name == "bit_or" ||
			    name == "bit_xor") {
				return arguments.size() == 1 ? arg_type(0) : PType();
			}
			if (name == "sum") {
				auto arg = arg_type(0);
				if (IsIntegerType(arg)) {
					return PType(LogicalTypeId::HUGEINT);
				}
				if (arg.id == LogicalTypeId::DECIMAL) {
					return PType::Decimal(38, arg.scale);
				}
				if (arg.id == LogicalTypeId::FLOAT || arg.id == LogicalTypeId::DOUBLE) {
					return PType(LogicalTypeId::DOUBLE);
				}
				return arg.id == LogicalTypeId::INTERVAL ? arg : PType();
			}
			if (name == "avg" || name == "mean") {
				auto arg = arg_type(0);
				if (IsNumericType(arg)) {
					return PType(LogicalTypeId::DOUBLE);
				}
				return arg.id == LogicalTypeId::INTERVAL ? arg : PType();
			}
			if (name == "regr_count") {
				return PType(LogicalTypeId::BIGINT);
			}
			if (name == "stddev" || name == "variance" || name == "stddev_pop" || name == "stddev_samp" ||
			    name == "var_pop" || name == "var_samp" || name == "/" || IsStatisticalAggregate(name)) {
				return PType(LogicalTypeId::DOUBLE);
			}
			if ((name == "+" || name == "-" || name == "*" || name == "%") && arguments.size() == 2) {
				auto date_type = DateArithmeticType(name, arg_type(0), arg_type(1));
				if (date_type.Known()) {
					return date_type;
				}
				if (name == "+" || name == "-") {
					auto decimal_type = DecimalAddSubtractType(arg_type(0), arg_type(1));
					if (decimal_type.Known()) {
						return decimal_type;
					}
				}
				if (name == "*") {
					auto decimal_type = DecimalMultiplyType(arg_type(0), arg_type(1));
					if (decimal_type.Known()) {
						return decimal_type;
					}
				}
				return CommonNumericType(arg_type(0), arg_type(1));
			}
			if (name == "-" && arguments.size() == 1) {
				return arg_type(0);
			}
			if (name == "array_agg" || name == "list") {
				PType result(LogicalTypeId::LIST);
				result.children.push_back(arg_type(0));
				return result;
			}
			if (name == "lower" || name == "upper" || name == "lcase" || name == "ucase") {
				return PType(LogicalTypeId::VARCHAR);
			}
			return InferScalarFunctionType(name, arguments);
		}
		return PType();
	}

	//===--------------------------------------------------------------------===//
	// Expressions
	//===--------------------------------------------------------------------===//
	std::string WriteCast(const std::string &child, const PType &source, const PType &target) {
		if (source == target) {
			return child;
		}
		auto cast = [&](const std::string &expr) {
			return "CAST(" + expr + " AS " + WriteType(target) + ")";
		};
		auto source_id = source.id;
		if (source_id == LogicalTypeId::SQLNULL) {
			return cast(child);
		}
		switch (target.id) {
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
			if (source_id == LogicalTypeId::BOOLEAN) {
				return cast("CAST(" + child + " AS INTEGER)");
			}
			if (IsNumericType(source) || source_id == LogicalTypeId::VARCHAR) {
				return cast(child);
			}
			break;
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE:
		case LogicalTypeId::DECIMAL:
			if (IsNumericType(source) || source_id == LogicalTypeId::VARCHAR) {
				return cast(child);
			}
			break;
		case LogicalTypeId::BOOLEAN:
			if (IsIntegerType(source)) {
				return "(" + child + " <> 0)";
			}
			if (source_id == LogicalTypeId::VARCHAR) {
				return cast(child);
			}
			break;
		case LogicalTypeId::VARCHAR:
			if (HasIdenticalTextFormat(source, true)) {
				return cast(child);
			}
			if (IsDateTimeType(source)) {
				// DuckDB formats dates and times like Postgres' ISO DateStyle
				requires_iso_date_style = true;
				return cast(child);
			}
			break;
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_TZ:
			if (source_id == LogicalTypeId::DATE || source_id == LogicalTypeId::TIMESTAMP ||
			    source_id == LogicalTypeId::TIMESTAMP_TZ || source_id == LogicalTypeId::VARCHAR) {
				return cast(child);
			}
			break;
		case LogicalTypeId::TIME:
			if (source_id == LogicalTypeId::TIMESTAMP || source_id == LogicalTypeId::TIMESTAMP_TZ ||
			    source_id == LogicalTypeId::VARCHAR) {
				return cast(child);
			}
			break;
		case LogicalTypeId::UUID:
			if (source_id == LogicalTypeId::VARCHAR) {
				return cast(child);
			}
			break;
		default:
			break;
		}
		Decline("an unsupported cast");
	}

	//! The type DuckDB compares two values as, invalid when the writer does not know it
	static PType ComparisonType(const PType &a, const PType &b) {
		if (a == b) {
			return a;
		}
		if (a.id == LogicalTypeId::SQLNULL) {
			return b;
		}
		if (b.id == LogicalTypeId::SQLNULL) {
			return a;
		}
		// DuckDB compares a REAL with an integer or a DECIMAL as REAL, and a DOUBLE with a DECIMAL as DOUBLE
		auto exact = [](const PType &type) {
			return IsIntegerType(type) || type.id == LogicalTypeId::DECIMAL;
		};
		for (auto &pair : {std::make_pair(a, b), std::make_pair(b, a)}) {
			if (pair.first.id == LogicalTypeId::FLOAT && exact(pair.second)) {
				return pair.first;
			}
			if (pair.first.id == LogicalTypeId::DOUBLE && pair.second.id == LogicalTypeId::DECIMAL) {
				return pair.first;
			}
		}
		auto numeric = CommonNumericType(a, b);
		if (numeric.Known()) {
			return numeric;
		}
		if (a.id == LogicalTypeId::DECIMAL && IsIntegerType(b) && IntegerRank(b.id) > 0 && IntegerRank(b.id) <= 4) {
			return a;
		}
		if (b.id == LogicalTypeId::DECIMAL && IsIntegerType(a) && IntegerRank(a.id) > 0 && IntegerRank(a.id) <= 4) {
			return b;
		}
		if (a.id == LogicalTypeId::VARCHAR && b.id != LogicalTypeId::VARCHAR) {
			return b;
		}
		if (b.id == LogicalTypeId::VARCHAR && a.id != LogicalTypeId::VARCHAR) {
			return a;
		}
		if ((a.id == LogicalTypeId::DATE && b.id == LogicalTypeId::TIMESTAMP) ||
		    (a.id == LogicalTypeId::TIMESTAMP && b.id == LogicalTypeId::DATE)) {
			return PType(LogicalTypeId::TIMESTAMP);
		}
		return PType();
	}

	//! The operands of a comparison: constants compared with a value of another type are cast as DuckDB casts them
	std::vector<std::string> WriteComparisonOperands(const std::vector<const JSONValue *> &operands,
	                                                 bool ordering = false) {
		bool pin_collation = ordering && !binary_collation;
		std::vector<Constant> values(operands.size());
		std::vector<bool> is_constant(operands.size());
		bool any_constant = false;
		bool any_expression = false;
		for (idx_t i = 0; i < operands.size(); i++) {
			is_constant[i] = TryGetConstant(*operands[i], values[i]);
			any_constant = any_constant || is_constant[i];
			any_expression = any_expression || !is_constant[i];
		}
		std::vector<std::string> result;
		if ((!any_constant || !any_expression) && !pin_collation) {
			for (auto operand : operands) {
				result.push_back(WriteExpression(*operand));
			}
			return result;
		}
		std::vector<PType> types;
		for (idx_t i = 0; i < operands.size(); i++) {
			types.push_back(is_constant[i] ? values[i].type : InferType(*operands[i]));
			if (!types.back().Known()) {
				Decline("cannot determine the type of a comparison operand");
			}
		}
		auto target = types[0];
		for (idx_t i = 1; i < types.size(); i++) {
			target = ComparisonType(target, types[i]);
			if (!target.Known()) {
				Decline("operands cannot be compared");
			}
		}
		bool has_trailing_blanks = false;
		if (target.id == LogicalTypeId::VARCHAR) {
			for (idx_t i = 0; i < operands.size(); i++) {
				if (is_constant[i] && !values[i].is_null && values[i].type.id == LogicalTypeId::VARCHAR &&
				    !values[i].text.empty() && values[i].text.back() == ' ') {
					has_trailing_blanks = true;
				}
			}
		}
		for (idx_t i = 0; i < operands.size(); i++) {
			if (is_constant[i]) {
				if (values[i].type == target || values[i].is_null) {
					result.push_back(WriteExpression(*operands[i]));
					continue;
				}
				Constant cast_value;
				if (!CastConstant(values[i], target, cast_value)) {
					Decline("constant cannot be converted to the compared type");
				}
				result.push_back(WriteConstant(cast_value));
			} else {
				auto expr_str = WriteExpression(*operands[i]);
				if (types[i] != target) {
					expr_str = WriteCast(expr_str, types[i], target);
				} else if (has_trailing_blanks) {
					expr_str = "CAST(" + expr_str + " AS TEXT)";
				}
				result.push_back(std::move(expr_str));
			}
		}
		if (pin_collation) {
			result[0] = WriteOrderedOperand(result[0], target);
		}
		return result;
	}

	std::string WriteStringOperand(const JSONValue &expr) {
		auto type = InferType(expr);
		auto expr_str = WriteExpression(expr);
		if (type.id == LogicalTypeId::VARCHAR || type.id == LogicalTypeId::SQLNULL) {
			return expr_str;
		}
		if (!type.Known()) {
			Decline("cannot determine the type of a string operand");
		}
		return WriteCast(expr_str, type, PType(LogicalTypeId::VARCHAR));
	}

	std::string WriteExpressionList(const std::vector<JSONValue> &expressions, const std::string &separator = ", ") {
		std::string result;
		for (auto &expr : expressions) {
			if (!result.empty()) {
				result += separator;
			}
			result += WriteExpression(expr);
		}
		return result;
	}

	std::string WriteArgumentList(const std::vector<const JSONValue *> &arguments) {
		std::string result;
		for (auto argument : arguments) {
			result += (result.empty() ? "" : ", ") + WriteExpression(*argument);
		}
		return result;
	}

	static const char *ComparisonOperator(const std::string &type) {
		if (type == "COMPARE_EQUAL") {
			return "=";
		}
		if (type == "COMPARE_NOTEQUAL") {
			return "<>";
		}
		if (type == "COMPARE_LESSTHAN") {
			return "<";
		}
		if (type == "COMPARE_GREATERTHAN") {
			return ">";
		}
		if (type == "COMPARE_LESSTHANOREQUALTO") {
			return "<=";
		}
		if (type == "COMPARE_GREATERTHANOREQUALTO") {
			return ">=";
		}
		if (type == "COMPARE_DISTINCT_FROM") {
			return "IS DISTINCT FROM";
		}
		if (type == "COMPARE_NOT_DISTINCT_FROM") {
			return "IS NOT DISTINCT FROM";
		}
		return nullptr;
	}

	std::string WriteExpression(const JSONValue &expr, Clause clause = Clause::OTHER) {
		auto expression_class = expr.GetString("class");
		auto type = expr.GetString("type");
		if (expression_class == "CONSTANT") {
			Constant constant;
			if (!TryGetConstant(expr, constant)) {
				Decline("an unsupported constant");
			}
			return WriteConstant(constant);
		}
		if (expression_class == "COLUMN_REF") {
			return WriteColumnRef(expr, clause);
		}
		if (expression_class == "STAR") {
			for (auto &member : expr.members) {
				bool empty = member.second.kind == JSONValue::Kind::NUL ||
				             (member.second.kind == JSONValue::Kind::ARRAY && member.second.items.empty()) ||
				             (member.second.kind == JSONValue::Kind::OBJECT && member.second.members.empty()) ||
				             (member.second.kind == JSONValue::Kind::BOOLEAN && !member.second.boolean);
				if (member.first != "class" && member.first != "type" && member.first != "relation_name" &&
				    member.first != "alias" && member.first != "query_location" &&
				    member.first != "query_location_length" && !empty) {
					Decline("a * with " + member.first);
				}
			}
			auto relation_name = expr.GetString("relation_name");
			if (!scopes.empty()) {
				for (auto &relation : scopes.back().relations) {
					if (relation.info && (relation_name.empty() || CIEquals(relation.binding, relation_name))) {
						UseAllColumns(*relation.info);
					}
				}
			}
			if (scopes.empty() || scopes.back().using_columns.empty()) {
				// the columns the cached entries have: Postgres reports a column that does not exist any more
				auto expanded = WriteExpandedStar(relation_name);
				if (!expanded.empty()) {
					return expanded;
				}
			}
			if (!relation_name.empty()) {
				return pgutil::WriteIdentifier(relation_name) + ".*";
			}
			if (!scopes.empty() && !scopes.back().using_columns.empty()) {
				// the columns of a join with USING are ordered differently
				Decline("a * over a join with USING");
			}
			return "*";
		}
		if (expression_class == "FUNCTION") {
			// the binder folds interval constants into system.main functions
			Constant constant;
			if (TryGetIntervalConstant(expr, constant)) {
				return WriteConstant(constant);
			}
			return WriteFunction(expr);
		}
		if (expression_class == "COMPARISON") {
			auto op = ComparisonOperator(type);
			auto left = expr.Get("left");
			auto right = expr.Get("right");
			if (!op || !left || !right) {
				Decline("the comparison " + type);
			}
			bool ordering = type != "COMPARE_EQUAL" && type != "COMPARE_NOTEQUAL" && type != "COMPARE_DISTINCT_FROM" &&
			                type != "COMPARE_NOT_DISTINCT_FROM";
			auto written = WriteComparisonOperands({left, right}, ordering);
			return "(" + written[0] + " " + op + " " + written[1] + ")";
		}
		if (expression_class == "CONJUNCTION") {
			const char *op = type == "CONJUNCTION_AND" ? " AND " : type == "CONJUNCTION_OR" ? " OR " : nullptr;
			if (!op) {
				Decline("the conjunction " + type);
			}
			return "(" + WriteExpressionList(expr.GetItems("children"), op) + ")";
		}
		if (expression_class == "OPERATOR") {
			return WriteOperator(expr, type);
		}
		if (expression_class == "CASE") {
			if (expr.Get("case_operand") || !expr.GetItems("simple_checks").empty()) {
				Decline("a simple CASE");
			}
			std::string result = "CASE";
			for (auto &check : expr.GetItems("case_checks")) {
				auto when = check.Get("when_expr");
				auto then = check.Get("then_expr");
				if (!when || !then) {
					Decline("a CASE without WHEN or THEN");
				}
				result += " WHEN " + WriteExpression(*when);
				result += " THEN " + WriteExpression(*then);
			}
			auto else_expr = expr.Get("else_expr");
			if (!else_expr) {
				Decline("a CASE without ELSE");
			}
			result += " ELSE " + WriteExpression(*else_expr);
			return result + " END";
		}
		if (expression_class == "CAST") {
			auto try_cast = expr.Get("try_cast");
			auto child = expr.Get("child");
			if ((try_cast && try_cast->boolean) || !child) {
				Decline("a TRY_CAST");
			}
			auto target = CastTargetType(expr);
			if (!target.Known()) {
				Decline("a cast to an unsupported type");
			}
			if (child->GetString("class") == "CONSTANT") {
				Constant constant;
				if (!TryGetConstant(expr, constant)) {
					Decline("a cast of a constant that fails");
				}
				return WriteConstant(constant);
			}
			auto source = InferType(*child);
			if (!source.Known()) {
				Decline("cannot determine the source type of a cast");
			}
			return WriteCast(WriteExpression(*child), source, target);
		}
		if (expression_class == "BETWEEN") {
			auto input_expr = expr.Get("input");
			auto lower = expr.Get("lower");
			auto upper = expr.Get("upper");
			if (!input_expr || !lower || !upper) {
				Decline("a BETWEEN without bounds");
			}
			auto written = WriteComparisonOperands({input_expr, lower, upper}, true);
			return "(" + written[0] + " BETWEEN " + written[1] + " AND " + written[2] + ")";
		}
		if (expression_class == "SUBQUERY") {
			return WriteSubquery(expr);
		}
		if (expression_class == "WINDOW") {
			return WriteWindow(expr);
		}
		Decline("an expression of class " + expression_class);
	}

	//! The type of a scalar subquery: that of the single column of its SELECT
	PType ScalarSubqueryType(const JSONValue &expr) {
		auto statement = expr.Get("subquery");
		auto node = statement ? statement->Get("node") : nullptr;
		if (!node || node->GetString("type") != "SELECT_NODE" || node->GetItems("select_list").size() != 1) {
			return PType();
		}
		auto entry = select_types.find(node);
		if (entry == select_types.end()) {
			// write it once to learn the types of its scope, without changing what the query is written as
			auto saved_index = unnamed_subquery_index;
			auto saved_time_zone = requires_time_zone;
			auto saved_date_style = requires_iso_date_style;
			auto saved_scopes = scopes.size();
			auto saved_cte_scopes = cte_scopes.size();
			bool pushable = true;
			try {
				WriteQueryNode(*node);
			} catch (NotPushable &) {
				pushable = false;
			}
			scopes.resize(saved_scopes);
			cte_scopes.resize(saved_cte_scopes);
			unnamed_subquery_index = saved_index;
			requires_time_zone = saved_time_zone;
			requires_iso_date_style = saved_date_style;
			if (!pushable) {
				return PType();
			}
			entry = select_types.find(node);
		}
		return entry == select_types.end() || entry->second.size() != 1 ? PType() : entry->second[0];
	}

	std::string WriteSubquery(const JSONValue &expr) {
		auto statement = expr.Get("subquery");
		auto node = statement ? statement->Get("node") : nullptr;
		if (!node) {
			Decline("a subquery without query");
		}
		auto subquery_type = expr.GetString("subquery_type");
		if (subquery_type == "EXISTS") {
			return "EXISTS(" + WriteQueryNode(*node) + ")";
		}
		if (subquery_type == "NOT_EXISTS") {
			return "NOT EXISTS(" + WriteQueryNode(*node) + ")";
		}
		if (subquery_type == "SCALAR") {
			return "(" + WriteQueryNode(*node) + ")";
		}
		if (subquery_type == "ANY") {
			auto comparison_type = expr.GetString("comparison_type");
			auto op = ComparisonOperator(comparison_type);
			auto child = expr.Get("child");
			if (!op || !child) {
				Decline("a subquery comparison");
			}
			bool ordering = comparison_type != "COMPARE_EQUAL" && comparison_type != "COMPARE_NOTEQUAL";
			auto child_str = ordering ? WriteOrderedExpression(*child) : WriteExpression(*child);
			return "(" + child_str + " " + op + " ANY(" + WriteQueryNode(*node) + "))";
		}
		Decline("a subquery of type " + subquery_type);
	}

	//===--------------------------------------------------------------------===//
	// Window functions
	//===--------------------------------------------------------------------===//
	//! The arguments of a window function, also in the form where lead and lag keep offset and default apart
	std::vector<const JSONValue *> WindowArguments(const JSONValue &expr) {
		auto result = Arguments(expr);
		if (!expr.GetItems("arguments").empty()) {
			return result;
		}
		for (auto key : {"offset_expr", "default_expr"}) {
			auto value = expr.Get(key);
			if (value && value->kind == JSONValue::Kind::OBJECT) {
				result.push_back(value);
			}
		}
		return result;
	}

	static bool IsIntegerLiteralAtLeast(const JSONValue &expr, int64_t minimum) {
		auto literal = expr.Get("literal");
		if (expr.GetString("class") != "CONSTANT" || !literal || literal->GetString("kind") != "INTEGER") {
			return false;
		}
		auto text = StripSeparators(literal->GetString("text"));
		errno = 0;
		char *end = nullptr;
		auto value = std::strtoll(text.c_str(), &end, 10);
		return errno == 0 && end && *end == '\0' && value >= minimum;
	}

	static bool IsRowsBoundary(const std::string &boundary) {
		return boundary == "CURRENT_ROW_ROWS" || boundary == "EXPR_PRECEDING_ROWS" || boundary == "EXPR_FOLLOWING_ROWS";
	}

	static bool IsGroupsBoundary(const std::string &boundary) {
		return boundary == "CURRENT_ROW_GROUPS" || boundary == "EXPR_PRECEDING_GROUPS" ||
		       boundary == "EXPR_FOLLOWING_GROUPS";
	}

	static std::string WriteWindowBoundary(const std::string &boundary, const std::string &offset) {
		if (boundary == "UNBOUNDED_PRECEDING") {
			return "UNBOUNDED PRECEDING";
		}
		if (boundary == "UNBOUNDED_FOLLOWING") {
			return "UNBOUNDED FOLLOWING";
		}
		if (boundary == "CURRENT_ROW_ROWS" || boundary == "CURRENT_ROW_RANGE" || boundary == "CURRENT_ROW_GROUPS") {
			return "CURRENT ROW";
		}
		if (offset.empty()) {
			Decline("a window boundary without offset");
		}
		if (boundary == "EXPR_PRECEDING_ROWS" || boundary == "EXPR_PRECEDING_RANGE" ||
		    boundary == "EXPR_PRECEDING_GROUPS") {
			return offset + " PRECEDING";
		}
		if (boundary == "EXPR_FOLLOWING_ROWS" || boundary == "EXPR_FOLLOWING_RANGE" ||
		    boundary == "EXPR_FOLLOWING_GROUPS") {
			return offset + " FOLLOWING";
		}
		Decline("the window boundary " + boundary);
	}

	//! Postgres requires constant frame offsets, of the type of the ORDER BY key for RANGE frames
	std::string WriteFrameOffset(const JSONValue &expr, const JSONValue &offset, const std::string &mode) {
		Constant constant;
		if (!TryGetConstant(offset, constant) || constant.is_null) {
			Decline("a frame offset that is not a constant");
		}
		if (mode != "RANGE") {
			if (!IsIntegerType(constant.type)) {
				Decline("a frame offset that is not an integer");
			}
			return WriteConstant(constant);
		}
		auto &orders = expr.GetItems("orders");
		auto key = orders.size() == 1 ? orders[0].Get("expression") : nullptr;
		if (!key) {
			Decline("a RANGE frame offset without a single ORDER BY key");
		}
		auto key_type = InferType(*key);
		if (constant.type.id == LogicalTypeId::INTERVAL) {
			if (!IsDateTimeType(key_type) && key_type.id != LogicalTypeId::INTERVAL) {
				Decline("an unsupported RANGE frame offset");
			}
			return WriteConstant(constant);
		}
		Constant cast_value;
		if (!IsNumericType(key_type) || !CastConstant(constant, key_type, cast_value)) {
			Decline("an unsupported RANGE frame offset");
		}
		return WriteConstant(cast_value);
	}

	std::string WriteWindow(const JSONValue &expr) {
		auto qualified = expr.Get("qualified_name");
		if (!expr.GetString("schema").empty() || !expr.GetString("catalog").empty() ||
		    (qualified && qualified->GetItems("path").size() > 1)) {
			Decline("a qualified window function");
		}
		for (auto key : {"ignore_nulls", "distinct"}) {
			auto value = expr.Get(key);
			if (value && value->boolean) {
				Decline(std::string("a window function with ") + key);
			}
		}
		if (!expr.GetItems("arg_orders").empty()) {
			Decline("a window function with an argument ORDER BY");
		}
		auto name = FunctionName(expr);
		auto arguments = WindowArguments(expr);
		auto filter = expr.Get("filter_expr");
		bool has_filter = filter && filter->kind == JSONValue::Kind::OBJECT;
		static const std::set<std::string> WINDOW_AGGREGATES = {
		    "count",      "count_star",  "sum",          "avg",      "min",       "max",     "stddev",  "variance",
		    "stddev_pop", "stddev_samp", "var_pop",      "var_samp", "bool_and",  "bool_or", "bit_and", "bit_or",
		    "bit_xor",    "string_agg",  "group_concat", "listagg",  "array_agg", "list"};
		std::string result;
		if (name == "row_number" || name == "rank" || name == "dense_rank" || name == "rank_dense" ||
		    name == "percent_rank" || name == "cume_dist") {
			if (!arguments.empty()) {
				Decline("a ranking function with arguments");
			}
			result = (name == "rank_dense" ? std::string("dense_rank") : name) + "()";
		} else if (name == "lead" || name == "lag") {
			if (arguments.empty() || arguments.size() > 3 ||
			    (arguments.size() >= 2 && !IsIntegerLiteralAtLeast(*arguments[1], 0))) {
				Decline("an unsupported " + name);
			}
			if (arguments.size() == 3) {
				auto type = InferType(*arguments[0]);
				auto default_type = InferType(*arguments[2]);
				if (!type.Known() || (default_type != type && default_type.id != LogicalTypeId::SQLNULL)) {
					Constant constant;
					Constant cast_value;
					if (!type.Known() || !TryGetConstant(*arguments[2], constant) ||
					    !CastConstant(constant, type, cast_value)) {
						Decline("a default of " + name + " of another type");
					}
					result = name + "(" + WriteExpression(*arguments[0]) + ", " + WriteExpression(*arguments[1]) +
					         ", " + WriteConstant(cast_value) + ")";
				}
			}
			if (result.empty()) {
				result = name + "(" + WriteArgumentList(arguments) + ")";
			}
		} else if (name == "first_value" || name == "last_value") {
			if (arguments.size() != 1) {
				Decline("an unsupported " + name);
			}
			result = name + "(" + WriteArgumentList(arguments) + ")";
		} else if (name == "nth_value") {
			if (arguments.size() != 2 || !IsIntegerLiteralAtLeast(*arguments[1], 1)) {
				Decline("an unsupported nth_value");
			}
			result = name + "(" + WriteArgumentList(arguments) + ")";
		} else if (name == "ntile") {
			if (arguments.size() != 1 || !IsIntegerLiteralAtLeast(*arguments[0], 1)) {
				Decline("an unsupported ntile");
			}
			result = name + "(" + WriteArgumentList(arguments) + ")";
		} else if (WINDOW_AGGREGATES.count(name) > 0) {
			// min and max pin the collation of their argument, as aggregates do
			result = WriteAggregateCall(name, arguments, false, std::string());
		} else {
			Decline("the window function " + name);
		}
		if (has_filter) {
			if (WINDOW_AGGREGATES.count(name) == 0) {
				Decline("FILTER of a window function that is not an aggregate");
			}
			result += " FILTER (WHERE " + WriteExpression(*filter) + ")";
		}
		result += " OVER (";
		std::string separator;
		auto &partitions = expr.GetItems("partitions");
		if (!partitions.empty()) {
			result += "PARTITION BY " + WriteExpressionList(partitions);
			separator = " ";
		}
		auto &orders = expr.GetItems("orders");
		if (!orders.empty()) {
			result += separator + "ORDER BY " + WriteOrderList(orders, nullptr);
			separator = " ";
		}
		auto start = expr.GetString("start");
		auto end = expr.GetString("end");
		auto exclude = expr.GetString("exclude_clause");
		if (exclude.empty()) {
			exclude = "NO_OTHER";
		}
		if (start.empty() || end.empty()) {
			Decline("a window without frame");
		}
		if (!(start == "UNBOUNDED_PRECEDING" && end == "CURRENT_ROW_RANGE" && exclude == "NO_OTHER")) {
			bool extended = exclude != "NO_OTHER";
			for (auto &boundary : {start, end}) {
				extended = extended || IsGroupsBoundary(boundary) || boundary == "EXPR_PRECEDING_RANGE" ||
				           boundary == "EXPR_FOLLOWING_RANGE";
			}
			if (extended && !transaction.GetDatabase().GetVersion().AtLeast(11)) {
				Decline("a frame that requires Postgres 11");
			}
			std::string mode = "RANGE";
			if (IsRowsBoundary(start) || IsRowsBoundary(end)) {
				mode = "ROWS";
			} else if (IsGroupsBoundary(start) || IsGroupsBoundary(end)) {
				mode = "GROUPS";
			}
			auto offset = [&](const char *key) {
				auto value = expr.Get(key);
				return value && value->kind == JSONValue::Kind::OBJECT ? WriteFrameOffset(expr, *value, mode)
				                                                       : std::string();
			};
			auto start_offset = offset("start_expr");
			auto end_offset = offset("end_expr");
			result += separator + mode + " BETWEEN " + WriteWindowBoundary(start, start_offset) + " AND " +
			          WriteWindowBoundary(end, end_offset);
			if (exclude == "CURRENT_ROW") {
				result += " EXCLUDE CURRENT ROW";
			} else if (exclude == "GROUP") {
				result += " EXCLUDE GROUP";
			} else if (exclude == "TIES") {
				result += " EXCLUDE TIES";
			} else if (exclude != "NO_OTHER") {
				Decline("the frame exclusion " + exclude);
			}
		}
		return result + ")";
	}

	std::string WriteOperator(const JSONValue &expr, const std::string &type) {
		auto &children = expr.GetItems("children");
		if (children.empty()) {
			Decline("the operator " + type);
		}
		if (type == "OPERATOR_IS_NULL") {
			return "(" + WriteExpression(children[0]) + " IS NULL)";
		}
		if (type == "OPERATOR_IS_NOT_NULL") {
			return "(" + WriteExpression(children[0]) + " IS NOT NULL)";
		}
		if (type == "OPERATOR_NOT") {
			return "(NOT " + WriteExpressionList(children) + ")";
		}
		if (type == "OPERATOR_COALESCE") {
			return "COALESCE(" + WriteExpressionList(children) + ")";
		}
		if (type == "OPERATOR_NULLIF") {
			return "NULLIF(" + WriteExpressionList(children) + ")";
		}
		if (type == "GROUPING_FUNCTION") {
			return "GROUPING(" + WriteExpressionList(children) + ")";
		}
		if (type == "COMPARE_IN" || type == "COMPARE_NOT_IN") {
			std::vector<const JSONValue *> operands;
			for (auto &child : children) {
				operands.push_back(&child);
			}
			auto written = WriteComparisonOperands(operands);
			std::string result = "(" + written[0] + (type == "COMPARE_IN" ? " IN (" : " NOT IN (");
			for (idx_t i = 1; i < written.size(); i++) {
				result += (i > 1 ? ", " : "") + written[i];
			}
			return result + "))";
		}
		Decline("the operator " + type);
	}

	static bool IsAggregateName(const std::string &name) {
		static const std::set<std::string> AGGREGATES = {
		    "count",      "count_star",   "sum",         "avg",       "min",      "max",           "stddev",
		    "variance",   "stddev_pop",   "stddev_samp", "var_pop",   "var_samp", "bool_and",      "bool_or",
		    "string_agg", "group_concat", "listagg",     "array_agg", "list",     "bit_and",       "bit_or",
		    "bit_xor",    "count_if",     "countif",     "median",    "quantile", "quantile_cont", "quantile_disc",
		    "arg_min",    "arg_max",      "min_by",      "max_by"};
		return AGGREGATES.count(name) > 0 || IsStatisticalAggregate(name);
	}

	//! Aggregates of two numbers, which Postgres provides with the same meaning
	static bool IsStatisticalAggregate(const std::string &name) {
		static const std::set<std::string> STATISTICAL = {"corr",       "covar_pop",  "covar_samp",     "regr_avgx",
		                                                  "regr_avgy",  "regr_count", "regr_intercept", "regr_r2",
		                                                  "regr_slope", "regr_sxx",   "regr_sxy",       "regr_syy"};
		return STATISTICAL.count(name) > 0;
	}

	std::string WriteFunction(const JSONValue &expr) {
		auto qualified = expr.Get("qualified_name");
		if (!expr.GetString("schema").empty() || !expr.GetString("catalog").empty() ||
		    (qualified && qualified->GetItems("path").size() > 1)) {
			Decline("a qualified function");
		}
		auto export_state = expr.Get("export_state");
		if (export_state && export_state->boolean) {
			Decline("EXPORT_STATE");
		}
		auto name = FunctionName(expr);
		auto filter = expr.Get("filter");
		auto order_bys = expr.Get("order_bys");
		bool has_order = order_bys && !order_bys->GetItems("orders").empty();
		bool has_filter = filter && filter->kind != JSONValue::Kind::NUL;
		if (has_filter || has_order || IsAggregateName(name)) {
			if (!IsAggregateName(name)) {
				Decline("the aggregate " + name);
			}
			return WriteAggregate(expr, name);
		}
		auto arguments = Arguments(expr);
		if (name == "~~" || name == "!~~") {
			if (arguments.size() != 2) {
				Decline("LIKE with an ESCAPE");
			}
			return "(" + WriteStringOperand(*arguments[0]) + (name == "~~" ? " LIKE " : " NOT LIKE ") +
			       WriteStringOperand(*arguments[1]) + " ESCAPE '')";
		}
		if (name == "+" || name == "-" || name == "*" || name == "/" || name == "%" || name == "||") {
			if (arguments.size() == 1 && (name == "+" || name == "-")) {
				return "(" + name + WriteExpression(*arguments[0]) + ")";
			}
			if (arguments.size() != 2) {
				Decline("the operator " + name);
			}
			auto &left = *arguments[0];
			auto &right = *arguments[1];
			if (name == "+" || name == "-" || name == "*") {
				auto left_type = InferType(left);
				auto right_type = InferType(right);
				if (!IsNumericType(left_type) || !IsNumericType(right_type)) {
					auto date_type = DateArithmeticType(name, left_type, right_type);
					if (!date_type.Known()) {
						Decline("arithmetic on values that are not numbers");
					}
					if (left_type.id == LogicalTypeId::TIMESTAMP_TZ || right_type.id == LogicalTypeId::TIMESTAMP_TZ) {
						// days and months are added in the time zone
						requires_time_zone = true;
					}
					auto sql = "(" + WriteExpression(left) + " " + name + " " + WriteExpression(right) + ")";
					// the difference of two dates is an integer in Postgres
					return date_type.id == LogicalTypeId::BIGINT ? "CAST(" + sql + " AS BIGINT)" : sql;
				}
			}
			if (name == "/" || name == "%" || name == "||") {
				auto left_type = InferType(left);
				auto right_type = InferType(right);
				if (name == "/") {
					if (!IsNumericType(left_type) || !IsNumericType(right_type)) {
						Decline("unsupported division");
					}
					return WriteDivision(left, right);
				}
				if (name == "%") {
					if (!HasDefaultDivisionSemantics()) {
						Decline("non-default division semantics");
					}
					auto is_exact = [](const PType &t) {
						return IsIntegerType(t) || t.id == LogicalTypeId::DECIMAL;
					};
					if (!is_exact(left_type) || !is_exact(right_type)) {
						Decline("unsupported modulo");
					}
				}
				if (name == "||") {
					if (!HasIdenticalTextFormat(left_type) || !HasIdenticalTextFormat(right_type) ||
					    (left_type.id != LogicalTypeId::VARCHAR && right_type.id != LogicalTypeId::VARCHAR)) {
						Decline("unsupported concatenation");
					}
				}
			}
			return "(" + WriteExpression(left) + " " + name + " " + WriteExpression(right) + ")";
		}
		auto distinct = expr.Get("distinct");
		if (distinct && distinct->boolean) {
			Decline("DISTINCT of a scalar function");
		}
		return WriteScalarFunction(name, arguments);
	}

	bool HasDefaultDivisionSemantics() {
		if (!BooleanSetting(context, "ieee_floating_point_ops", true)) {
			return false;
		}
		return BooleanSetting(context, "error_on_division_by_zero", true);
	}

	static std::string Float8(const std::string &expr) {
		return "CAST(" + expr + " AS DOUBLE PRECISION)";
	}

	std::string WriteDivision(const JSONValue &left, const JSONValue &right) {
		if (!HasDefaultDivisionSemantics()) {
			Decline("non-default division semantics");
		}
		auto x = Float8(WriteExpression(left));
		auto y = WriteExpression(right);
		Constant constant;
		if (TryGetConstant(right, constant) && !constant.is_null) {
			Constant double_value;
			if (CastConstant(constant, PType(LogicalTypeId::DOUBLE), double_value) &&
			    std::strtod(double_value.text.c_str(), nullptr) != 0) {
				return "(" + x + " / " + y + ")";
			}
		}
		y = Float8(y);
		return "(CASE WHEN " + y + " = 0 THEN (CASE WHEN " + x + " = 'NaN' OR " + x +
		       " = 0 THEN CAST('NaN' AS DOUBLE PRECISION) WHEN " + x +
		       " > 0 THEN CAST('Infinity' AS DOUBLE PRECISION) WHEN " + x +
		       " < 0 THEN CAST('-Infinity' AS DOUBLE PRECISION) END) ELSE " + x + " / " + y + " END)";
	}

	std::string WriteScalarFunction(std::string name, const std::vector<const JSONValue *> &arguments) {
		if ((name == "length" || name == "len" || name == "char_length" || name == "character_length") &&
		    arguments.size() == 1) {
			auto type = InferType(*arguments[0]);
			if (type.id != LogicalTypeId::VARCHAR) {
				Decline("unsupported length function argument");
			}
			return "length(" + WriteExpression(*arguments[0]) + ")";
		}
		if ((name == "strlen" || name == "octet_length") && arguments.size() == 1) {
			auto type = InferType(*arguments[0]);
			if (type.id != LogicalTypeId::VARCHAR && type.id != LogicalTypeId::BLOB) {
				Decline("unsupported octet_length argument");
			}
			return "octet_length(" + WriteExpression(*arguments[0]) + ")";
		}
		if ((name == "concat" || name == "concat_ws") && !arguments.empty()) {
			for (auto argument : arguments) {
				if (!HasIdenticalTextFormat(InferType(*argument))) {
					Decline("unsupported concat argument");
				}
			}
			return name + "(" + WriteArgumentList(arguments) + ")";
		}
		if (name == "abs" && arguments.size() == 1 && IsNumericType(InferType(*arguments[0]))) {
			return "abs(" + WriteArgumentList(arguments) + ")";
		}
		if ((name == "starts_with" || name == "prefix") && arguments.size() == 2) {
			if (!transaction.GetDatabase().GetVersion().AtLeast(11)) {
				return "(strpos(" + WriteArgumentList(arguments) + ") = 1)";
			}
			return "starts_with(" + WriteArgumentList(arguments) + ")";
		}
		auto is_string = [&](idx_t i) {
			auto type = InferType(*arguments[i]);
			return type.id == LogicalTypeId::VARCHAR || type.id == LogicalTypeId::SQLNULL;
		};
		if ((name == "lower" || name == "lcase" || name == "~~*" || name == "!~~*") &&
		    arguments.size() == (name[0] == 'l' ? 1u : 2u)) {
			if (!transaction.GetDatabase().HasUnicodeCaseMapping(context)) {
				// the server maps only ASCII characters to lower case
				Decline("case mapping of a server that maps only ASCII characters");
			}
			for (idx_t i = 0; i < arguments.size(); i++) {
				if (!is_string(i)) {
					Decline("unsupported argument of " + name);
				}
			}
			if (name[0] == 'l') {
				return "lower(" + WriteExpression(*arguments[0]) + ")";
			}
			return "(" + WriteExpression(*arguments[0]) + (name == "~~*" ? " ILIKE " : " NOT ILIKE ") +
			       WriteExpression(*arguments[1]) + " ESCAPE '')";
		}
		if (name == "contains" && arguments.size() == 2 && is_string(0) && is_string(1)) {
			// DuckDB's contains also checks list and map membership
			return "(strpos(" + WriteExpression(*arguments[0]) + ", " + WriteExpression(*arguments[1]) + ") > 0)";
		}
		if ((name == "ends_with" || name == "suffix") && arguments.size() == 2 && is_string(0) && is_string(1)) {
			auto str = WriteExpression(*arguments[0]);
			auto suffix = WriteExpression(*arguments[1]);
			return "(right(" + str + ", length(" + suffix + ")) = " + suffix + ")";
		}
		if (name == "ifnull" && arguments.size() == 2) {
			return "coalesce(" + WriteArgumentList(arguments) + ")";
		}
		std::string special;
		if (TryWriteSpecialFunction(name, arguments, special)) {
			return special;
		}
		Decline("the function " + name);
	}

	//! The type of the result of the scalar functions TryWriteSpecialFunction writes, as DuckDB has it
	PType InferScalarFunctionType(const std::string &name, const std::vector<const JSONValue *> &arguments) {
		static const std::set<std::string> STRING_RESULT = {"trim",   "ltrim", "rtrim",     "replace", "left",
		                                                    "right",  "lpad",  "rpad",      "repeat",  "substring",
		                                                    "substr", "md5",   "translate", "chr",     "sha256"};
		static const std::set<std::string> DOUBLE_RESULT = {"sqrt",  "ln",   "log",   "log10",   "exp",     "pow",
		                                                    "power", "^",    "**",    "cbrt",    "sin",     "cos",
		                                                    "tan",   "atan", "atan2", "degrees", "radians", "pi"};
		static const std::set<std::string> BOOLEAN_RESULT = {"isnan", "isinf", "isfinite", "^@"};
		if (STRING_RESULT.count(name) > 0) {
			return PType(LogicalTypeId::VARCHAR);
		}
		if (DOUBLE_RESULT.count(name) > 0 || name == "epoch") {
			return PType(LogicalTypeId::DOUBLE);
		}
		if (BOOLEAN_RESULT.count(name) > 0) {
			return PType(LogicalTypeId::BOOLEAN);
		}
		if (name == "strpos" || name == "instr" || name == "position" || name == "bit_length" || name == "date_diff" ||
		    name == "datediff" || name == "epoch_ms") {
			return PType(LogicalTypeId::BIGINT);
		}
		if (name == "ascii" || name == "unicode") {
			return PType(LogicalTypeId::INTEGER);
		}
		if (name == "date_part" || name == "datepart") {
			Constant part;
			if (arguments.size() == 2 && TryGetConstant(*arguments[0], part) && !part.is_null) {
				auto normalized = NormalizeDatePart(part.text);
				if (normalized == "epoch" || normalized == "julian") {
					return PType(LogicalTypeId::DOUBLE);
				}
				return normalized.empty() ? PType() : PType(LogicalTypeId::BIGINT);
			}
			return PType();
		}
		if (PartFunctions().count(name) > 0) {
			return PType(LogicalTypeId::BIGINT);
		}
		if (name == "last_day" || name == "make_date") {
			return PType(LogicalTypeId::DATE);
		}
		auto same_type = [&]() {
			PType result;
			for (idx_t i = 0; i < arguments.size(); i++) {
				auto type = InferType(*arguments[i]);
				if (i > 0 && !(type == result)) {
					return PType();
				}
				result = type;
			}
			return result;
		};
		if (name == "trunc" || name == "round" || name == "round_even" || name == "roundbankers") {
			auto type = arguments.empty() ? PType() : InferType(*arguments[0]);
			return IsIntegerType(type) || type.id == LogicalTypeId::DOUBLE ? type : PType();
		}
		if (name == "ceil" || name == "ceiling" || name == "floor") {
			auto type = arguments.size() == 1 ? InferType(*arguments[0]) : PType();
			return IsIntegerType(type) || type.id == LogicalTypeId::DOUBLE || type.id == LogicalTypeId::FLOAT ? type
			                                                                                                  : PType();
		}
		if (name == "coalesce" || name == "ifnull" || name == "greatest" || name == "least" || name == "nullif" ||
		    name == "gcd" || name == "lcm" || name == "greatest_common_divisor" || name == "least_common_multiple" ||
		    name == "xor" || name == "&" || name == "|" || name == "~") {
			return same_type();
		}
		return PType();
	}

	//! A DuckDB date part name as Postgres names it, empty when it has none
	static std::string NormalizeDatePart(const std::string &part) {
		static const std::map<std::string, std::string> DATE_PARTS = {
		    {"year", "year"},
		    {"years", "year"},
		    {"month", "month"},
		    {"months", "month"},
		    {"day", "day"},
		    {"days", "day"},
		    {"hour", "hour"},
		    {"hours", "hour"},
		    {"minute", "minute"},
		    {"minutes", "minute"},
		    {"second", "second"},
		    {"seconds", "second"},
		    {"millisecond", "millisecond"},
		    {"milliseconds", "millisecond"},
		    {"microsecond", "microsecond"},
		    {"microseconds", "microsecond"},
		    {"quarter", "quarter"},
		    {"quarters", "quarter"},
		    {"week", "week"},
		    {"weeks", "week"},
		    {"weekofyear", "week"},
		    {"dow", "dow"},
		    {"dayofweek", "dow"},
		    {"isodow", "isodow"},
		    {"doy", "doy"},
		    {"dayofyear", "doy"},
		    {"isoyear", "isoyear"},
		    {"decade", "decade"},
		    {"decades", "decade"},
		    {"century", "century"},
		    {"centuries", "century"},
		    {"millennium", "millennium"},
		    {"millennia", "millennium"},
		    {"millenniums", "millennium"},
		    {"epoch", "epoch"},
		    {"julian", "julian"},
		};
		auto entry = DATE_PARTS.find(pgutil::Lower(part));
		return entry == DATE_PARTS.end() ? std::string() : entry->second;
	}

	//! The date part functions, e.g. year(x), and the parts they extract
	static const std::map<std::string, std::string> &PartFunctions() {
		static const std::map<std::string, std::string> PART_FUNCTIONS = {{"year", "year"},
		                                                                  {"month", "month"},
		                                                                  {"day", "day"},
		                                                                  {"dayofmonth", "day"},
		                                                                  {"hour", "hour"},
		                                                                  {"minute", "minute"},
		                                                                  {"second", "second"},
		                                                                  {"millisecond", "millisecond"},
		                                                                  {"microsecond", "microsecond"},
		                                                                  {"quarter", "quarter"},
		                                                                  {"dayofweek", "dow"},
		                                                                  {"isodow", "isodow"},
		                                                                  {"dayofyear", "doy"},
		                                                                  {"week", "week"},
		                                                                  {"weekofyear", "week"},
		                                                                  {"isoyear", "isoyear"},
		                                                                  {"decade", "decade"},
		                                                                  {"century", "century"},
		                                                                  {"millennium", "millennium"},
		                                                                  {"epoch", "epoch"}};
		return PART_FUNCTIONS;
	}

	static bool IsTimestampType(const PType &type) {
		return type.id == LogicalTypeId::DATE || type.id == LogicalTypeId::TIMESTAMP ||
		       type.id == LogicalTypeId::TIMESTAMP_TZ;
	}

	std::string WriteDatePart(const std::string &part, const JSONValue &arg) {
		auto type = InferType(arg);
		bool supported;
		switch (type.id) {
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_TZ:
			supported = true;
			break;
		case LogicalTypeId::TIME:
			supported = part == "hour" || part == "minute" || part == "second" || part == "millisecond" ||
			            part == "microsecond" || part == "epoch";
			break;
		case LogicalTypeId::INTERVAL:
			supported = part == "year" || part == "month" || part == "day" || part == "hour" || part == "minute" ||
			            part == "second" || part == "millisecond" || part == "microsecond" || part == "epoch";
			break;
		default:
			supported = false;
			break;
		}
		if (!supported) {
			Decline("an unsupported date part");
		}
		auto arg_str = WriteExpression(arg);
		if (part == "epoch" || part == "julian") {
			// DuckDB returns a DOUBLE
			return Float8("EXTRACT(" + pgutil::Upper(part) + " FROM " + arg_str + ")");
		}
		std::string field = part;
		if (part == "millisecond" || part == "microsecond") {
			field += "s";
		}
		std::string extract = "EXTRACT(" + pgutil::Upper(field) + " FROM " + arg_str + ")";
		if (part == "second" || part == "millisecond") {
			// Postgres includes the fractional part
			extract = "trunc(" + extract + ")";
		}
		if (part == "year" && type.id != LogicalTypeId::INTERVAL) {
			// DuckDB numbers years astronomically (0 is 1 BC), Postgres has negative years for BC
			extract = "(CASE WHEN " + extract + " < 0 THEN " + extract + " + 1 ELSE " + extract + " END)";
		}
		// DuckDB's date parts are BIGINTs, EXTRACT returns NUMERIC
		return "CAST(" + extract + " AS BIGINT)";
	}

	std::string WriteDateDiff(const std::string &part, const JSONValue &start, const JSONValue &end) {
		auto is_supported = [](const PType &type) {
			return type.id == LogicalTypeId::DATE || type.id == LogicalTypeId::TIMESTAMP;
		};
		if (!is_supported(InferType(start)) || !is_supported(InferType(end))) {
			// DuckDB computes differences of TIMESTAMP WITH TIME ZONE values with calendar arithmetic
			Decline("an unsupported date_diff argument");
		}
		auto start_str = WriteExpression(start);
		auto end_str = WriteExpression(end);
		auto extract = [](const std::string &field, const std::string &expr) {
			return "CAST(EXTRACT(" + field + " FROM " + expr + ") AS BIGINT)";
		};
		auto diff = [&](const std::string &field) {
			return "(" + extract(field, end_str) + " - " + extract(field, start_str) + ")";
		};
		auto months = [&](const std::string &expr) {
			return "(" + extract("YEAR", expr) + " * 12 + " + extract("MONTH", expr) + " - 1)";
		};
		// DuckDB counts the boundaries crossed: for units of time a floor division of the epoch
		auto epoch_units = [&](const std::string &units) {
			return "CAST(floor(EXTRACT(EPOCH FROM " + end_str + ") * " + units + ") - floor(EXTRACT(EPOCH FROM " +
			       start_str + ") * " + units + ") AS BIGINT)";
		};
		auto days = "(CAST(" + end_str + " AS DATE) - CAST(" + start_str + " AS DATE))";
		if (part == "year" || part == "isoyear") {
			return diff(pgutil::Upper(part));
		}
		if (part == "decade" || part == "century" || part == "millennium") {
			std::string divisor = part == "decade" ? "10" : part == "century" ? "100" : "1000";
			return "(" + extract("YEAR", end_str) + " / " + divisor + " - " + extract("YEAR", start_str) + " / " +
			       divisor + ")";
		}
		if (part == "month") {
			return "(" + months(end_str) + " - " + months(start_str) + ")";
		}
		if (part == "quarter") {
			return "(" + months(end_str) + " / 3 - " + months(start_str) + " / 3)";
		}
		if (part == "day") {
			return "CAST(" + days + " AS BIGINT)";
		}
		if (part == "week") {
			// weeks count the distance in days, not the Monday crossings
			return "CAST(" + days + " / 7 AS BIGINT)";
		}
		if (part == "hour") {
			return epoch_units("1 / 3600.0");
		}
		if (part == "minute") {
			return epoch_units("1 / 60.0");
		}
		if (part == "second") {
			return epoch_units("1");
		}
		if (part == "millisecond") {
			return epoch_units("1000");
		}
		if (part == "microsecond") {
			return epoch_units("1000000");
		}
		Decline("an unsupported date_diff part");
	}

	std::string WriteRound(const std::vector<const JSONValue *> &arguments, bool half_even) {
		auto &arg = *arguments[0];
		auto type = InferType(arg);
		int64_t precision = 0;
		if (arguments.size() == 2) {
			Constant constant;
			if (!TryGetConstant(*arguments[1], constant) || constant.is_null || !IsIntegerType(constant.type)) {
				Decline("a round precision that is not a constant");
			}
			errno = 0;
			precision = std::strtoll(constant.text.c_str(), nullptr, 10);
			if (errno != 0) {
				Decline("a round precision out of range");
			}
		} else if (arguments.size() != 1) {
			Decline("round with " + std::to_string(arguments.size()) + " arguments");
		}
		auto arg_str = WriteExpression(arg);
		if (IsIntegerType(type)) {
			if (precision >= 0) {
				return arg_str;
			}
			if (half_even) {
				Decline("an unsupported round_even argument");
			}
			// NUMERIC rounds half away from zero, as DuckDB does, and the result keeps the integer type
			return "CAST(round(" + arg_str + ", " + std::to_string(precision) + ") AS " + WriteType(type) + ")";
		}
		if (type.id == LogicalTypeId::DECIMAL && !half_even) {
			return "round(" + arg_str + ", " + std::to_string(precision) + ")";
		}
		if (type.id != LogicalTypeId::DOUBLE || precision > 22 || precision < -22) {
			Decline("an unsupported round argument");
		}
		// DuckDB rounds doubles as std::round(x * 10^p) / 10^p: Postgres' round(DOUBLE PRECISION) rounds half to
		// even (as DuckDB's round_even), half away from zero is emulated on the (exact) fractional part
		std::string modifier =
		    "CAST('1e" + std::to_string(precision < 0 ? -precision : precision) + "' AS DOUBLE PRECISION)";
		std::string scaled =
		    precision == 0 ? arg_str : "(" + arg_str + (precision > 0 ? " * " : " / ") + modifier + ")";
		std::string rounded;
		if (half_even) {
			rounded = "round(" + scaled + ")";
		} else {
			rounded = "(CASE WHEN abs(" + scaled + " - trunc(" + scaled + ")) >= 0.5 THEN trunc(" + scaled +
			          ") + sign(" + scaled + ") ELSE trunc(" + scaled + ") END)";
		}
		if (precision == 0) {
			return rounded;
		}
		return "(" + rounded + (precision > 0 ? " / " : " * ") + modifier + ")";
	}

	//! Functions Postgres has with the same name and meaning, for arguments of the kinds they take
	enum class ArgumentKind : uint8_t { STRING, NUMBER, ANY };

	static const std::map<std::string, ArgumentKind> &SameNameFunctions() {
		static const std::map<std::string, ArgumentKind> FUNCTIONS = {
		    {"trim", ArgumentKind::STRING},     {"ltrim", ArgumentKind::STRING},
		    {"rtrim", ArgumentKind::STRING},    {"replace", ArgumentKind::STRING},
		    {"strpos", ArgumentKind::STRING},   {"instr", ArgumentKind::STRING},
		    {"position", ArgumentKind::STRING}, {"md5", ArgumentKind::STRING},
		    {"ascii", ArgumentKind::STRING},    {"translate", ArgumentKind::STRING},
		    {"^@", ArgumentKind::STRING},       {"bit_length", ArgumentKind::STRING},
		    {"ceil", ArgumentKind::NUMBER},     {"ceiling", ArgumentKind::NUMBER},
		    {"floor", ArgumentKind::NUMBER},    {"trunc", ArgumentKind::NUMBER},
		    {"sign", ArgumentKind::NUMBER},     {"cbrt", ArgumentKind::NUMBER},
		    {"sin", ArgumentKind::NUMBER},      {"cos", ArgumentKind::NUMBER},
		    {"tan", ArgumentKind::NUMBER},      {"atan", ArgumentKind::NUMBER},
		    {"atan2", ArgumentKind::NUMBER},    {"degrees", ArgumentKind::NUMBER},
		    {"radians", ArgumentKind::NUMBER},  {"pi", ArgumentKind::NUMBER},
		    {"coalesce", ArgumentKind::ANY},    {"nullif", ArgumentKind::ANY},
		    {"greatest", ArgumentKind::ANY},    {"least", ArgumentKind::ANY}};
		return FUNCTIONS;
	}

	bool TryWriteSpecialFunction(const std::string &name, const std::vector<const JSONValue *> &arguments,
	                             std::string &result) {
		auto version = transaction.GetDatabase().GetVersion();
		auto arg = [&](idx_t i) -> const JSONValue & {
			if (i >= arguments.size()) {
				Decline("too few arguments for " + name);
			}
			return *arguments[i];
		};
		auto is_string = [](const PType &type) {
			return type.id == LogicalTypeId::VARCHAR || type.id == LogicalTypeId::SQLNULL;
		};
		auto is_number = [](const PType &type) {
			return IsNumericType(type) || type.id == LogicalTypeId::SQLNULL;
		};
		auto is_integer = [](const PType &type) {
			return IsIntegerType(type) || type.id == LogicalTypeId::SQLNULL;
		};
		auto require_types = [&](const std::function<bool(const PType &)> &check) {
			for (auto argument : arguments) {
				if (!check(InferType(*argument))) {
					Decline("unsupported argument type for " + name);
				}
			}
		};
		auto require_count = [&](idx_t minimum, idx_t maximum) {
			if (arguments.size() < minimum || arguments.size() > maximum) {
				Decline(name + " with " + std::to_string(arguments.size()) + " arguments");
			}
		};
		auto literal_string = [&](idx_t i) {
			Constant constant;
			if (!TryGetConstant(arg(i), constant) || constant.is_null || constant.type.id != LogicalTypeId::VARCHAR) {
				Decline("a date part that is not a string literal");
			}
			return constant.text;
		};
		static const std::map<std::string, std::vector<idx_t>> INTEGER_ARGUMENTS = {
		    {"left", {1}},   {"right", {1}},        {"lpad", {1}},     {"rpad", {1}},
		    {"repeat", {1}}, {"substring", {1, 2}}, {"substr", {1, 2}}};
		auto integer_arguments = INTEGER_ARGUMENTS.find(name);
		if ((name == "substring" || name == "substr") &&
		    (arguments.size() < 2 || !IsIntegerLiteralAtLeast(arg(1), 0) ||
		     (arguments.size() == 3 && !IsIntegerLiteralAtLeast(arg(2), 0)))) {
			// DuckDB counts negative offsets from the end of the string
			Decline("a substring that is not of literal non-negative offsets");
		}
		if (integer_arguments != INTEGER_ARGUMENTS.end()) {
			require_count(2, name == "lpad" || name == "rpad" || name == "substring" || name == "substr" ? 3 : 2);
			if (!is_string(InferType(arg(0)))) {
				Decline("unsupported argument type for " + name);
			}
			if ((name == "lpad" || name == "rpad")) {
				Constant fill;
				if (arguments.size() != 3 || !TryGetConstant(arg(2), fill) || fill.is_null ||
				    fill.type.id != LogicalTypeId::VARCHAR || fill.text.empty()) {
					// DuckDB raises an error for an empty fill string, Postgres returns the string
					Decline("unsupported padding");
				}
			}
			std::string args;
			for (idx_t i = 0; i < arguments.size(); i++) {
				auto written = WriteExpression(arg(i));
				bool is_integer_argument = false;
				for (auto index : integer_arguments->second) {
					is_integer_argument = is_integer_argument || index == i;
				}
				if (is_integer_argument) {
					// these functions only take INTEGER arguments in Postgres
					Constant constant;
					if (TryGetConstant(arg(i), constant) && !constant.is_null) {
						errno = 0;
						auto value = std::strtoll(constant.text.c_str(), nullptr, 10);
						if (!IsIntegerType(constant.type) || errno != 0 || value < INT32_MIN || value > INT32_MAX) {
							Decline("an argument out of range");
						}
						written = value < 0 ? "(" + std::to_string(value) + ")" : std::to_string(value);
					} else {
						auto type = InferType(arg(i));
						if (!IsIntegerType(type)) {
							Decline("unsupported argument type for " + name);
						}
						if (type.id != LogicalTypeId::INTEGER) {
							written = "CAST(" + written + " AS INTEGER)";
						}
					}
				} else if (i > 0 && !is_string(InferType(arg(i)))) {
					Decline("unsupported argument type for " + name);
				}
				args += (i > 0 ? ", " : "") + written;
			}
			result = (name == "substring" ? std::string("substr") : name) + "(" + args + ")";
			return true;
		}
		if (name == "unicode") {
			require_count(1, 1);
			require_types(is_string);
			// DuckDB returns -1 for an empty string, Postgres' ascii returns 0
			auto x = WriteExpression(arg(0));
			result = "(CASE WHEN " + x + " = '' THEN -1 ELSE ascii(" + x + ") END)";
			return true;
		}
		if (name == "trunc" && arguments.size() == 1 && IsIntegerType(InferType(arg(0)))) {
			// DuckDB returns the integer itself, Postgres would compute in DOUBLE PRECISION
			result = WriteExpression(arg(0));
			return true;
		}
		if (name == "chr") {
			require_count(1, 1);
			require_types(is_integer);
			result = "chr(CAST(" + WriteExpression(arg(0)) + " AS INTEGER))";
			return true;
		}
		if (name == "sha256") {
			require_count(1, 1);
			if (!version.AtLeast(11)) {
				Decline("sha256 before Postgres 11");
			}
			auto type = InferType(arg(0));
			auto arg_str = WriteExpression(arg(0));
			if (type.id == LogicalTypeId::VARCHAR) {
				arg_str = "convert_to(" + arg_str + ", 'UTF8')";
			} else if (type.id != LogicalTypeId::BLOB) {
				Decline("an unsupported sha256 argument");
			}
			result = "encode(sha256(" + arg_str + "), 'hex')";
			return true;
		}
		if (name == "sqrt") {
			require_count(1, 1);
			require_types(is_number);
			// Postgres raises an error where DuckDB yields NaN
			auto x = Float8(WriteExpression(arg(0)));
			result = "(CASE WHEN " + x + " < 0 THEN CAST('NaN' AS DOUBLE PRECISION) ELSE sqrt(" + x + ") END)";
			return true;
		}
		if (name == "ln" || ((name == "log" || name == "log10") && arguments.size() == 1)) {
			require_count(1, 1);
			require_types(is_number);
			// Postgres raises an error where DuckDB yields -inf or NaN
			auto x = Float8(WriteExpression(arg(0)));
			result = "(CASE WHEN " + x + " = 0 THEN CAST('-Infinity' AS DOUBLE PRECISION) WHEN " + x +
			         " < 0 THEN CAST('NaN' AS DOUBLE PRECISION) ELSE " + (name == "ln" ? "ln(" : "log(") + x + ") END)";
			return true;
		}
		if (name == "exp") {
			require_count(1, 1);
			require_types(is_number);
			// Postgres raises an error on underflow and overflow where DuckDB yields 0 or inf
			auto x = Float8(WriteExpression(arg(0)));
			result = "(CASE WHEN " + x + " < -745.2 THEN CAST(0 AS DOUBLE PRECISION) WHEN " + x + " > 709.79 AND " + x +
			         " <> 'NaN' THEN CAST('Infinity' AS DOUBLE PRECISION) ELSE exp(" + x + ") END)";
			return true;
		}
		if (name == "pow" || name == "power" || name == "^" || name == "**") {
			require_count(2, 2);
			require_types(is_number);
			auto x = Float8(WriteExpression(arg(0)));
			auto y = Float8(WriteExpression(arg(1)));
			// Postgres raises an error where DuckDB yields inf or NaN
			// (C's pow(-inf, y) is inf for a positive and 0 for a negative non-integer y)
			auto fractional = y + " <> trunc(" + y + ")";
			result = "(CASE WHEN " + x + " = 0 AND " + y + " < 0 THEN CAST('Infinity' AS DOUBLE PRECISION) WHEN " + x +
			         " = '-Infinity' AND " + fractional + " THEN (CASE WHEN " + y +
			         " > 0 THEN CAST('Infinity' AS DOUBLE PRECISION) ELSE CAST(0 AS DOUBLE PRECISION) END) WHEN " + x +
			         " < 0 AND " + fractional + " THEN CAST('NaN' AS DOUBLE PRECISION) ELSE power(" + x + ", " + y +
			         ") END)";
			return true;
		}
		if (name == "isnan" || name == "isinf" || name == "isfinite") {
			require_count(1, 1);
			auto type = InferType(arg(0));
			auto x = WriteExpression(arg(0));
			if (type.id == LogicalTypeId::FLOAT || type.id == LogicalTypeId::DOUBLE) {
				// Postgres considers NaN equal to itself
				auto is_nan = "(" + x + " = 'NaN')";
				auto is_inf = "(abs(" + x + ") = 'Infinity')";
				if (name == "isnan") {
					result = is_nan;
				} else if (name == "isinf") {
					result = is_inf;
				} else {
					result = "(NOT (" + is_nan + " OR " + is_inf + "))";
				}
				return true;
			}
			if (IsTimestampType(type) && name != "isnan") {
				result = name == "isfinite" ? "isfinite(" + x + ")" : "(NOT isfinite(" + x + "))";
				return true;
			}
			Decline("an unsupported argument for " + name);
		}
		if (name == "gcd" || name == "lcm" || name == "greatest_common_divisor" || name == "least_common_multiple") {
			require_count(2, 2);
			require_types(is_integer);
			if (!version.AtLeast(13)) {
				Decline(name + " before Postgres 13");
			}
			result = std::string(name == "gcd" || name == "greatest_common_divisor" ? "gcd(" : "lcm(") +
			         WriteArgumentList(arguments) + ")";
			return true;
		}
		if (name == "xor" || name == "&" || name == "|" || name == "~") {
			require_count(name == "~" ? 1 : 2, name == "~" ? 1 : 2);
			require_types(is_integer);
			if (arguments.size() == 1) {
				result = "(~" + WriteExpression(arg(0)) + ")";
			} else {
				auto op = name == "xor" ? std::string("#") : name;
				result = "(" + WriteExpression(arg(0)) + " " + op + " " + WriteExpression(arg(1)) + ")";
			}
			return true;
		}
		if (name == "round" || name == "round_even" || name == "roundbankers") {
			result = WriteRound(arguments, name != "round");
			return true;
		}
		bool extracts = name == "date_part" || name == "datepart" || name == "date_diff" || name == "datediff" ||
		                name == "epoch" || name == "epoch_ms";
		if (extracts && !version.AtLeast(14)) {
			// EXTRACT returns an exact NUMERIC from Postgres 14
			Decline(name + " before Postgres 14");
		}
		if (name == "date_part" || name == "datepart") {
			require_count(2, 2);
			auto part = NormalizeDatePart(literal_string(0));
			if (part.empty()) {
				Decline("an unsupported date part");
			}
			result = WriteDatePart(part, arg(1));
			return true;
		}
		auto part_entry = PartFunctions().find(name);
		if (part_entry != PartFunctions().end()) {
			require_count(1, 1);
			result = WriteDatePart(part_entry->second, arg(0));
			return true;
		}
		if (name == "epoch_ms") {
			require_count(1, 1);
			if (!IsTimestampType(InferType(arg(0)))) {
				// epoch_ms(BIGINT) converts milliseconds to a timestamp
				Decline("an unsupported epoch_ms argument");
			}
			result = "CAST(floor(EXTRACT(EPOCH FROM " + WriteExpression(arg(0)) + ") * 1000) AS BIGINT)";
			return true;
		}
		if (name == "date_diff" || name == "datediff") {
			require_count(3, 3);
			auto part = NormalizeDatePart(literal_string(0));
			result = WriteDateDiff(part, arg(1), arg(2));
			return true;
		}
		if (name == "date_trunc" || name == "datetrunc") {
			require_count(2, 2);
			auto part = NormalizeDatePart(literal_string(0));
			if (part == "millisecond" || part == "microsecond") {
				part += "s";
			}
			static const std::set<std::string> TRUNC_PARTS = {
			    "microseconds", "milliseconds", "second", "minute", "hour",    "day",       "week",
			    "month",        "quarter",      "year",   "decade", "century", "millennium"};
			auto type = InferType(arg(1));
			if (TRUNC_PARTS.count(part) == 0 || !IsTimestampType(type)) {
				Decline("an unsupported date_trunc");
			}
			auto x = WriteExpression(arg(1));
			if (type.id == LogicalTypeId::DATE) {
				// DuckDB truncates dates to a TIMESTAMP, Postgres would pick the TIMESTAMP WITH TIME ZONE overload
				x = "CAST(" + x + " AS TIMESTAMP)";
			}
			result = "date_trunc('" + part + "', " + x + ")";
			return true;
		}
		if (name == "last_day") {
			require_count(1, 1);
			auto type = InferType(arg(0));
			if (type.id != LogicalTypeId::DATE && type.id != LogicalTypeId::TIMESTAMP) {
				Decline("an unsupported last_day argument");
			}
			result = "CAST(date_trunc('month', CAST(" + WriteExpression(arg(0)) +
			         " AS TIMESTAMP)) + INTERVAL '1 month' - INTERVAL '1 day' AS DATE)";
			return true;
		}
		if (name == "make_date") {
			require_count(3, 3);
			require_types(is_integer);
			// DuckDB numbers years astronomically (0 is 1 BC), Postgres has negative years for BC (-1 is 1 BC)
			auto year = "CAST(" + WriteExpression(arg(0)) + " AS INTEGER)";
			result = "make_date((CASE WHEN " + year + " <= 0 THEN " + year + " - 1 ELSE " + year + " END), CAST(" +
			         WriteExpression(arg(1)) + " AS INTEGER), CAST(" + WriteExpression(arg(2)) + " AS INTEGER))";
			return true;
		}
		if (name == "to_timestamp") {
			require_count(1, 1);
			require_types(is_number);
			requires_time_zone = true;
			result = "to_timestamp(" + Float8(WriteExpression(arg(0))) + ")";
			return true;
		}
		auto same_name = SameNameFunctions().find(name);
		if (same_name == SameNameFunctions().end() || (name == "trunc" && arguments.size() != 1)) {
			return false;
		}
		switch (same_name->second) {
		case ArgumentKind::STRING:
			require_types(is_string);
			break;
		case ArgumentKind::NUMBER:
			require_types(is_number);
			break;
		case ArgumentKind::ANY: {
			if (arguments.empty()) {
				Decline(name + " without arguments");
			}
			for (auto argument : arguments) {
				if (!InferType(*argument).Known()) {
					Decline("an argument of unknown type for " + name);
				}
			}
			break;
		}
		}
		std::string function = name;
		if (name == "^@") {
			function = version.AtLeast(11) ? "starts_with" : "";
			if (function.empty()) {
				result = "(strpos(" + WriteArgumentList(arguments) + ") = 1)";
				return true;
			}
		} else if (name == "trim" && arguments.size() == 2) {
			// DuckDB's trim(string, characters) is btrim in Postgres
			function = "btrim";
		} else if (name == "instr" || name == "position") {
			function = "strpos";
		} else if (name == "ceiling") {
			function = "ceil";
		}
		result = function + "(";
		if ((name == "greatest" || name == "least") && !binary_collation) {
			// the result depends on the string ordering
			for (idx_t i = 0; i < arguments.size(); i++) {
				result += (i > 0 ? ", " : "") + WriteOrderedExpression(*arguments[i]);
			}
		} else {
			result += WriteArgumentList(arguments);
		}
		result += ")";
		return true;
	}

	std::string WriteAggregate(const JSONValue &expr, const std::string &name) {
		auto arguments = Arguments(expr);
		auto distinct_value = expr.Get("distinct");
		bool distinct = distinct_value && distinct_value->boolean;
		std::vector<std::string> filters;
		auto filter = expr.Get("filter");
		if (filter && filter->kind != JSONValue::Kind::NUL) {
			filters.push_back(WriteExpression(*filter));
		}
		std::string order_by;
		auto order_bys = expr.Get("order_bys");
		if (order_bys && !order_bys->GetItems("orders").empty()) {
			if (distinct && !binary_collation) {
				for (auto &order : order_bys->GetItems("orders")) {
					auto order_expr = order.Get("expression");
					if (!order_expr || GetStringOrdering(InferType(*order_expr)) != StringOrdering::NONE) {
						Decline("the string ordering of the database differs from DuckDB's");
					}
				}
			}
			order_by = " ORDER BY " + WriteOrderList(order_bys->GetItems("orders"), nullptr);
		}
		auto join = [](const std::vector<std::string> &parts, const std::string &separator) {
			std::string result;
			for (auto &part : parts) {
				result += (result.empty() ? "" : separator) + part;
			}
			return result;
		};
		std::string result;
		if (name == "count_if" || name == "countif") {
			if (arguments.size() != 1) {
				Decline("count_if with more than one argument");
			}
			result = "count(CASE WHEN " + WriteExpression(*arguments[0]) + " THEN 1 END)";
		} else if (name == "median" || name == "quantile" || name == "quantile_cont" || name == "quantile_disc") {
			if (arguments.empty() || (name != "median" && arguments.size() != 2)) {
				Decline("a quantile without a quantile");
			}
			auto &arg = *arguments[0];
			auto type = InferType(arg);
			bool interpolated_as_double = IsNumericType(type) && type.id != LogicalTypeId::DECIMAL;
			bool continuous = name == "quantile_cont" || name == "median";
			if (continuous && !interpolated_as_double && !(name == "median" && type.id == LogicalTypeId::VARCHAR)) {
				Decline("unsupported quantile argument");
			}
			if (!type.Known()) {
				Decline("unsupported quantile argument");
			}
			continuous = continuous && interpolated_as_double;
			auto quantile = name == "median" ? std::string("0.5") : WriteExpression(*arguments[1]);
			result = std::string(continuous ? "percentile_cont(" : "percentile_disc(") + quantile +
			         ") WITHIN GROUP (ORDER BY " + WriteOrderedOperand(WriteExpression(arg), type) + ")";
		} else if (name == "arg_min" || name == "arg_max" || name == "min_by" || name == "max_by") {
			if (arguments.size() != 2) {
				Decline("arg_min / arg_max with more than two arguments");
			}
			auto &arg = *arguments[0];
			auto &val = *arguments[1];
			if (!SupportsArrayElement(InferType(arg))) {
				Decline("unsupported arg_min / arg_max argument");
			}
			auto arg_str = WriteExpression(arg);
			auto val_str = WriteExpression(val);
			bool is_max = name == "arg_max" || name == "max_by";
			filters.push_back("(" + arg_str + " IS NOT NULL)");
			filters.push_back("(" + val_str + " IS NOT NULL)");
			result = "array_agg(" + arg_str + " ORDER BY " + WriteOrderedOperand(val_str, InferType(val)) +
			         (is_max ? " DESC" : " ASC") + ")";
			result += " FILTER (WHERE " + join(filters, " AND ") + ")";
			return "(" + result + ")[1]";
		} else {
			result = WriteAggregateCall(name, arguments, distinct, order_by);
		}
		if (!filters.empty()) {
			result += " FILTER (WHERE " + join(filters, " AND ") + ")";
		}
		return result;
	}

	std::string WriteAggregateCall(std::string name, const std::vector<const JSONValue *> &arguments, bool distinct,
	                               const std::string &order_by) {
		static const std::set<std::string> SINGLE_ARGUMENT = {
		    "sum",      "avg",      "min",     "max",     "stddev", "variance", "stddev_pop", "stddev_samp", "var_pop",
		    "var_samp", "bool_and", "bool_or", "bit_and", "bit_or", "bit_xor",  "array_agg",  "list"};
		if (SINGLE_ARGUMENT.count(name) > 0 && arguments.size() != 1) {
			Decline("the aggregate " + name + " with " + std::to_string(arguments.size()) + " arguments");
		}
		if ((name == "count_star" || name == "count") && arguments.empty()) {
			return "count(*)";
		}
		if (IsStatisticalAggregate(name)) {
			if (arguments.size() != 2) {
				Decline("the aggregate " + name + " with " + std::to_string(arguments.size()) + " arguments");
			}
			for (auto argument : arguments) {
				if (!IsNumericType(InferType(*argument))) {
					Decline("unsupported argument type for " + name);
				}
			}
		}
		if (name == "count" && arguments.size() != 1) {
			Decline("count with more than one argument");
		}
		if (name == "string_agg" || name == "group_concat" || name == "listagg") {
			if (arguments.empty() || arguments.size() > 2 || InferType(*arguments[0]).id != LogicalTypeId::VARCHAR) {
				Decline("unsupported string_agg argument");
			}
			std::string result =
			    "string_agg(" + std::string(distinct ? "DISTINCT " : "") + WriteExpression(*arguments[0]) + ", ";
			result += arguments.size() > 1 ? WriteExpression(*arguments[1]) : "','";
			return result + order_by + ")";
		}
		if (name == "array_agg" || name == "list") {
			if (!SupportsArrayElement(InferType(*arguments[0]))) {
				Decline("unsupported array_agg argument");
			}
			name = "array_agg";
		}
		static const std::set<std::string> TYPE_CHECKED = {"min",     "max",      "sum",        "avg",
		                                                   "stddev",  "variance", "stddev_pop", "stddev_samp",
		                                                   "var_pop", "var_samp", "bool_and",   "bool_or"};
		if (TYPE_CHECKED.count(name) > 0) {
			auto type = InferType(*arguments[0]);
			bool supported;
			if (name == "min" || name == "max") {
				switch (type.id) {
				case LogicalTypeId::VARCHAR:
				case LogicalTypeId::DATE:
				case LogicalTypeId::TIME:
				case LogicalTypeId::TIMESTAMP:
				case LogicalTypeId::TIMESTAMP_TZ:
				case LogicalTypeId::INTERVAL:
					supported = true;
					break;
				case LogicalTypeId::BOOLEAN:
					name = name == "min" ? "bool_and" : "bool_or";
					supported = true;
					break;
				default:
					supported = IsNumericType(type);
					break;
				}
			} else if (name == "sum" || name == "avg") {
				supported = IsNumericType(type) || type.id == LogicalTypeId::INTERVAL;
			} else if (name == "bool_and" || name == "bool_or") {
				supported = type.id == LogicalTypeId::BOOLEAN;
			} else {
				supported = IsNumericType(type);
			}
			if (!supported) {
				Decline("unsupported argument type for " + name);
			}
			if (name == "sum" && type.id == LogicalTypeId::FLOAT) {
				return "sum(" + std::string(distinct ? "DISTINCT " : "") + "CAST(" + WriteExpression(*arguments[0]) +
				       " AS DOUBLE PRECISION)" + order_by + ")";
			}
		}
		if (name == "bit_and" || name == "bit_or" || name == "bit_xor") {
			auto type = InferType(*arguments[0]);
			if (type.id != LogicalTypeId::SMALLINT && type.id != LogicalTypeId::INTEGER &&
			    type.id != LogicalTypeId::BIGINT) {
				Decline("unsupported bitwise aggregate argument");
			}
		}
		if (name == "count_star") {
			Decline("count_star with arguments");
		}
		std::string result = name + "(";
		if (distinct) {
			result += "DISTINCT ";
		}
		if ((name == "min" || name == "max") && !binary_collation) {
			for (idx_t i = 0; i < arguments.size(); i++) {
				result += (i > 0 ? ", " : "") + WriteOrderedExpression(*arguments[i]);
			}
		} else {
			result += WriteArgumentList(arguments);
		}
		result += order_by;
		return result + ")";
	}

	//===--------------------------------------------------------------------===//
	// Modifications
	//===--------------------------------------------------------------------===//
public:
	//! Writes an INSERT, UPDATE, DELETE or MERGE as one Postgres statement; `has_returning` tells whether it returns
	//! rows rather than the number of changed rows
	std::string WriteModification(const JSONValue &node, bool &has_returning) {
		if (Present(node.Get("modifiers"))) {
			Decline("a modification with ORDER BY or LIMIT");
		}
		has_returning = Present(node.Get("returning_list"));
		std::string with;
		bool has_ctes = WriteCTEMap(node, with);
		auto type = node.GetString("type");
		std::string result;
		if (type == "UPDATE_QUERY_NODE") {
			result = WriteUpdate(node);
		} else if (type == "DELETE_QUERY_NODE") {
			result = WriteDelete(node);
		} else if (type == "INSERT_QUERY_NODE") {
			result = WriteInsert(node);
		} else if (type == "MERGE_QUERY_NODE") {
			result = WriteMerge(node);
		} else {
			Decline("a modification of type " + type);
		}
		if (has_ctes) {
			cte_scopes.pop_back();
		}
		return with + result;
	}

private:
	//! Whether a member is there: not null, and not an empty string, list or object
	static bool Present(const JSONValue *value) {
		if (!value) {
			return false;
		}
		switch (value->kind) {
		case JSONValue::Kind::NUL:
			return false;
		case JSONValue::Kind::STRING:
			return !value->text.empty();
		case JSONValue::Kind::ARRAY:
			return !value->items.empty();
		case JSONValue::Kind::OBJECT:
			return !value->members.empty();
		case JSONValue::Kind::BOOLEAN:
			return value->boolean;
		default:
			return true;
		}
	}

	//! Declines a node with a clause the writer does not know
	static void CheckMembers(const JSONValue &node, std::initializer_list<const char *> known) {
		for (auto &member : node.members) {
			bool found = false;
			for (auto key : known) {
				found = found || member.first == key;
			}
			if (!found && Present(&member.second)) {
				Decline("the clause " + member.first);
			}
		}
	}

	static bool IsTrue(const JSONValue *value) {
		return value && value->kind == JSONValue::Kind::BOOLEAN && value->boolean;
	}

	//! Writes the table a modification writes into the innermost scope, which must be a table of the database
	const Relation &WriteTarget(const JSONValue *ref, std::string &sql) {
		if (!ref || ref->GetString("type") != "BASE_TABLE") {
			Decline("a modification of something else than a table");
		}
		if (FindCTE(ref->GetString("table_name"))) {
			Decline("a modification of a CTE");
		}
		if (Present(ref->Get("column_name_alias"))) {
			Decline("a modified table with column aliases");
		}
		auto &relations = scopes.back().relations;
		auto start = relations.size();
		sql = WriteTableRef(*ref, false, relations);
		if (relations.size() != start + 1 || !relations.back().info) {
			Decline("a modification of something else than a table");
		}
		// a modification of a view is sent too, as in the original: Postgres updates it or reports why it cannot
		return relations.back();
	}

	//! The Postgres type values assigned to the column must be converted to, when DuckDB reads the column with a type
	//! that does not correspond to it (e.g. json, enums). Empty for regular columns, "?" when it is not known.
	static std::string NativeColumnType(const PgColumnInfo &column) {
		bool native =
		    column.type.info != PgTypeAnnotation::STANDARD && column.type.info != PgTypeAnnotation::FIXED_LENGTH_CHAR;
		if (column.type.id == LogicalTypeId::VARCHAR && !ColumnReadType(column).empty()) {
			native = true;
		}
		if (column.type.id == LogicalTypeId::ENUM || column.type.id == LogicalTypeId::STRUCT ||
		    column.type.id == LogicalTypeId::LIST) {
			native = native || column.type.id != LogicalTypeId::LIST || !SupportsColumnType(column.type);
		}
		if (!native) {
			return std::string();
		}
		return column.pg_type_name.empty() ? std::string("?") : column.pg_type_name;
	}

	bool IsNullOrDefault(const JSONValue &expr) {
		if (expr.GetString("class") == "DEFAULT") {
			return true;
		}
		Constant constant;
		return TryGetConstant(expr, constant) && constant.is_null;
	}

	//! Converts an expression of the type `source` to the type of the column, as DuckDB does when it assigns it
	std::string WriteAssignmentCast(const std::string &expr, const PType &source, const PgColumnInfo &column) {
		auto native = NativeColumnType(column);
		if (!native.empty()) {
			if (native == "?" || column.type.id != LogicalTypeId::VARCHAR) {
				Decline("an assignment to the column " + column.name + " of a type DuckDB does not read natively");
			}
			// DuckDB converts the value to a string, which Postgres parses
			auto text = source.id == LogicalTypeId::VARCHAR ? expr : WriteCast(expr, source, LogicalTypeId::VARCHAR);
			return "CAST(" + text + " AS " + native + ")";
		}
		if (!SupportsColumnType(column.type)) {
			Decline("an assignment to the column " + column.name + " of an unsupported type");
		}
		return WriteCast(expr, source, PType::FromPg(column.type));
	}

	//! A value assigned to a column, by SET, VALUES or MERGE ... INSERT
	std::string WriteAssignment(const JSONValue &expr, const PgColumnInfo &column) {
		if (expr.GetString("class") == "DEFAULT") {
			return "DEFAULT";
		}
		Constant constant;
		bool is_constant = TryGetConstant(expr, constant);
		if (is_constant && constant.is_null) {
			return "NULL";
		}
		// a NULL can be written to a column of any type, a value is converted to the cached one
		UseColumn(&column);
		auto native = NativeColumnType(column);
		if (!native.empty()) {
			auto &names = expr.GetItems("column_names");
			if (expr.GetString("class") == "COLUMN_REF" && names.size() == 2 && CIEquals(names[0].text, "excluded") &&
			    CIEquals(names[1].text, column.name)) {
				// the value of the same column
				return "\"excluded\"." + pgutil::WriteIdentifier(column.pg_name);
			}
			if (is_constant && constant.type.id == LogicalTypeId::VARCHAR) {
				if (column.type.id == LogicalTypeId::ENUM && column.type.enum_index.count(constant.text) == 0) {
					// DuckDB reports the error
					Decline("an invalid value for the enum column " + column.name);
				}
				if (column.type.id != LogicalTypeId::VARCHAR && column.type.id != LogicalTypeId::ENUM) {
					Decline("an assignment to the column " + column.name + " of a type DuckDB does not read natively");
				}
				// an untyped literal, which Postgres converts to the column type
				return WriteConstant(constant);
			}
		} else if (is_constant) {
			// constants are cast with DuckDB's semantics
			Constant cast;
			if (!SupportsColumnType(column.type) || !CastConstant(constant, PType::FromPg(column.type), cast)) {
				Decline("a constant DuckDB cannot cast to the type of the column " + column.name);
			}
			return WriteConstant(cast);
		}
		auto source = InferType(expr);
		if (!source.Known()) {
			Decline("an assigned value of an unknown type");
		}
		return WriteAssignmentCast(WriteExpression(expr), source, column);
	}

	//! The SET list of an UPDATE, of ON CONFLICT DO UPDATE or of MERGE ... UPDATE
	std::string WriteSetClause(const JSONValue &set_info, const PgTableInfo &info) {
		auto &columns = set_info.GetItems("columns");
		auto &expressions = set_info.GetItems("expressions");
		if (columns.empty() || columns.size() != expressions.size()) {
			Decline("an UPDATE without assignments");
		}
		std::string result;
		std::vector<const PgColumnInfo *> assigned;
		for (idx_t i = 0; i < columns.size(); i++) {
			if (columns[i].kind != JSONValue::Kind::STRING) {
				Decline("the assignment of a nested column");
			}
			auto column = FindTableColumn(info, columns[i].text);
			if (!column || column->default_kind == 'g') {
				// DuckDB reports the error
				Decline("the assignment of the unknown or generated column " + columns[i].text);
			}
			for (auto previous : assigned) {
				if (previous == column) {
					Decline("two assignments of the column " + column->name);
				}
			}
			assigned.push_back(column);
			result += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(column->pg_name) + " = " +
			          WriteAssignment(expressions[i], *column);
		}
		return result;
	}

	//! The RETURNING clause: the columns are cast to the types DuckDB gives them, and named as DuckDB names them
	std::string WriteReturning(const JSONValue &node, const Relation &target) {
		auto returning = node.Get("returning_list");
		if (!Present(returning)) {
			return std::string();
		}
		std::string result;
		auto add = [&](const std::string &sql, const std::string &name, idx_t index) {
			result += (result.empty() ? " RETURNING " : ", ") + sql + " AS " +
			          pgutil::WriteIdentifier(ColumnAlias(name, index));
		};
		idx_t index = 0;
		for (auto &expr : returning->items) {
			auto expression_class = expr.GetString("class");
			if (expression_class == "STAR") {
				CheckMembers(expr, {"class", "type", "alias", "relation_name"});
				auto relation_name = expr.GetString("relation_name");
				if (!relation_name.empty() && !CIEquals(relation_name, target.binding)) {
					Decline("RETURNING of the columns of another table");
				}
				// the columns of the modified table, also with FROM or USING
				for (auto &column : target.info->columns) {
					ResolvedColumn resolved;
					resolved.relation = &target;
					resolved.column = &column;
					resolved.found = true;
					add(WriteResolvedColumn(resolved, target.binding), column.name, index++);
				}
				continue;
			}
			auto sql = WriteExpression(expr);
			auto alias = expr.GetString("alias");
			if (expression_class != "COLUMN_REF") {
				auto type = InferType(expr);
				if (!type.Known() || type.id == LogicalTypeId::SQLNULL) {
					Decline("a RETURNING expression of an unknown type");
				}
				sql = "CAST(" + sql + " AS " + WriteType(type) + ")";
			} else if (!ColumnRefType(expr).Known()) {
				Decline("a RETURNING column of an unknown type");
			}
			std::string name = alias;
			if (name.empty()) {
				auto &names = expr.GetItems("column_names");
				name = expression_class == "COLUMN_REF" && !names.empty() ? names.back().text : ExpressionName(expr);
			}
			add(sql, name, index++);
		}
		return result;
	}

	std::string WriteUpdate(const JSONValue &node) {
		CheckMembers(node, {"type", "modifiers", "cte_map", "table", "from_table", "returning_list", "set_info",
		                    "prioritize_table_when_binding"});
		if (IsTrue(node.Get("prioritize_table_when_binding"))) {
			Decline("an UPDATE that binds its table first");
		}
		auto set_info = node.Get("set_info");
		if (!set_info || set_info->kind != JSONValue::Kind::OBJECT) {
			Decline("an UPDATE without SET");
		}
		CheckMembers(*set_info, {"condition", "columns", "expressions"});
		scopes.emplace_back();
		std::string target_sql;
		auto target = WriteTarget(node.Get("table"), target_sql);
		auto &info = *target.info;
		std::string from_sql;
		auto from_table = node.Get("from_table");
		if (Present(from_table)) {
			from_sql = " FROM " + WriteTableRef(*from_table, false, scopes.back().relations);
		}
		std::string result = "UPDATE " + target_sql + " SET " + WriteSetClause(*set_info, info) + from_sql;
		auto condition = set_info->Get("condition");
		if (Present(condition)) {
			result += " WHERE " + WriteExpression(*condition);
		}
		result += WriteReturning(node, target);
		scopes.pop_back();
		return result;
	}

	std::string WriteDelete(const JSONValue &node) {
		CheckMembers(node, {"type", "modifiers", "cte_map", "condition", "table", "using_clauses", "returning_list"});
		scopes.emplace_back();
		std::string target_sql;
		auto target = WriteTarget(node.Get("table"), target_sql);
		std::string result = "DELETE FROM " + target_sql;
		auto &using_clauses = node.GetItems("using_clauses");
		for (idx_t i = 0; i < using_clauses.size(); i++) {
			result += (i == 0 ? " USING " : ", ") + WriteTableRef(using_clauses[i], false, scopes.back().relations);
		}
		auto condition = node.Get("condition");
		if (Present(condition)) {
			result += " WHERE " + WriteExpression(*condition);
		}
		result += WriteReturning(node, target);
		scopes.pop_back();
		return result;
	}

	//! The rows of an INSERT ... VALUES, null when the query is something else
	static const std::vector<JSONValue> *InsertedValues(const JSONValue &select) {
		auto cte_map = select.Get("cte_map");
		if (select.GetString("type") != "SELECT_NODE" || Present(select.Get("where_clause")) ||
		    Present(select.Get("modifiers")) || (cte_map && !cte_map->GetItems("map").empty()) ||
		    Present(select.Get("group_expressions")) || Present(select.Get("having"))) {
			return nullptr;
		}
		auto &select_list = select.GetItems("select_list");
		if (select_list.size() != 1 || select_list[0].GetString("class") != "STAR" ||
		    !select_list[0].GetString("relation_name").empty()) {
			return nullptr;
		}
		auto from_table = select.Get("from_table");
		if (!from_table || from_table->GetString("type") != "EXPRESSION_LIST") {
			return nullptr;
		}
		auto values = from_table->Get("values");
		return values ? &values->items : nullptr;
	}

	std::string WriteInsert(const JSONValue &node) {
		CheckMembers(node, {"type", "modifiers", "cte_map", "select_statement", "columns", "table", "schema", "catalog",
		                    "returning_list", "on_conflict_info", "table_ref", "default_values", "column_order",
		                    "qualified_name"});
		auto column_order = node.GetString("column_order");
		if (!column_order.empty() && column_order != "INSERT_BY_POSITION") {
			Decline("INSERT BY NAME");
		}
		scopes.emplace_back();
		std::string target_sql;
		auto table_ref = node.Get("table_ref");
		JSONValue synthesized;
		if (!table_ref || table_ref->kind != JSONValue::Kind::OBJECT) {
			synthesized.kind = JSONValue::Kind::OBJECT;
			auto string_member = [&](const char *key, const std::string &text) {
				JSONValue value;
				value.kind = JSONValue::Kind::STRING;
				value.text = text;
				synthesized.members.emplace_back(key, std::move(value));
			};
			string_member("type", "BASE_TABLE");
			string_member("catalog_name", node.GetString("catalog"));
			string_member("schema_name", node.GetString("schema"));
			string_member("table_name", node.GetString("table"));
			table_ref = &synthesized;
		}
		auto target = WriteTarget(table_ref, target_sql);
		auto &info = *target.info;
		// the inserted values do not see the table, ON CONFLICT and RETURNING do
		scopes.back().relations.clear();
		// the columns inserted into, in the order of the values
		std::vector<const PgColumnInfo *> columns;
		auto &column_names = node.GetItems("columns");
		if (column_names.empty()) {
			for (auto &column : info.columns) {
				columns.push_back(&column);
			}
		} else {
			for (auto &name : column_names) {
				auto column = FindTableColumn(info, name.text);
				if (!column) {
					Decline("an INSERT into the unknown column " + name.text);
				}
				for (auto previous : columns) {
					if (previous == column) {
						Decline("an INSERT into a column twice");
					}
				}
				columns.push_back(column);
			}
		}
		// values for generated columns must be NULL and are not sent, NULL values for columns with a Postgres-side
		// default are replaced with the default: as by the regular INSERT
		std::vector<const PgColumnInfo *> target_columns;
		for (auto column : columns) {
			if (column->default_kind != 'g') {
				target_columns.push_back(column);
			}
		}
		std::string result = "INSERT INTO " + target_sql;
		auto select_statement = node.Get("select_statement");
		auto select = select_statement ? select_statement->Get("node") : nullptr;
		bool default_values = IsTrue(node.Get("default_values"));
		const std::vector<JSONValue> *rows = nullptr;
		if (default_values) {
			result += " DEFAULT VALUES";
		} else {
			if (!select || select->kind != JSONValue::Kind::OBJECT) {
				Decline("an INSERT without values");
			}
			if (target_columns.empty()) {
				Decline("an INSERT into generated columns only");
			}
			result += " (";
			for (idx_t i = 0; i < target_columns.size(); i++) {
				result += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(target_columns[i]->pg_name);
			}
			result += ")";
			rows = InsertedValues(*select);
		}
		if (rows) {
			// every value is converted to the type of its column
			scopes.emplace_back();
			std::string values;
			for (auto &row : *rows) {
				if (row.items.size() != columns.size()) {
					Decline("an INSERT with a different number of values and columns");
				}
				std::string row_sql;
				for (idx_t col = 0; col < columns.size(); col++) {
					auto &value = row.items[col];
					std::string value_sql;
					if (columns[col]->default_kind == 'g') {
						if (!IsNullOrDefault(value)) {
							// DuckDB reports the error
							Decline("an INSERT into a generated column");
						}
						continue;
					}
					if (columns[col]->default_kind == 'd') {
						auto value_class = value.GetString("class");
						if (IsNullOrDefault(value)) {
							value_sql = "DEFAULT";
						} else if (value_class != "CONSTANT" && value_class != "CAST") {
							// the value could be NULL, which is replaced with the default
							Decline("an INSERT of a value that is not constant into a column with a default");
						} else {
							value_sql = WriteAssignment(value, *columns[col]);
						}
					} else {
						value_sql = WriteAssignment(value, *columns[col]);
					}
					row_sql += (row_sql.empty() ? "" : ", ") + value_sql;
				}
				values += (values.empty() ? "(" : ", (") + row_sql + ")";
			}
			scopes.pop_back();
			result += " VALUES " + values;
		} else if (!default_values) {
			for (auto column : target_columns) {
				UseColumn(column);
			}
			for (auto column : columns) {
				if (column->default_kind != 0) {
					// NULL values would have to be replaced with the Postgres-side default
					Decline("an INSERT ... SELECT into a column with a default");
				}
			}
			auto select_sql = WriteQueryNode(*select);
			auto entry = select_columns.find(select);
			if (select->GetString("type") != "SELECT_NODE" || entry == select_columns.end() || !entry->second.second ||
			    entry->second.first.size() != columns.size()) {
				Decline("an INSERT ... SELECT whose column types cannot be determined");
			}
			auto &source_columns = entry->second.first;
			bool requires_casts = false;
			for (idx_t i = 0; i < columns.size(); i++) {
				if (!source_columns[i].second.Known()) {
					Decline("an INSERT ... SELECT whose column types cannot be determined");
				}
				requires_casts = requires_casts || source_columns[i].second != PType::FromPg(columns[i]->type) ||
				                 !NativeColumnType(*columns[i]).empty();
			}
			if (!requires_casts) {
				result += " " + select_sql;
			} else {
				// DuckDB casts the inserted values to the column types, Postgres would apply assignment casts
				std::string select_list;
				std::string aliases;
				for (idx_t i = 0; i < columns.size(); i++) {
					auto name = pgutil::WriteIdentifier("c" + std::to_string(i));
					select_list +=
					    (i > 0 ? ", " : "") + WriteAssignmentCast(name, source_columns[i].second, *columns[i]);
					aliases += (i > 0 ? ", " : "") + name;
				}
				result += " SELECT " + select_list + " FROM (" + select_sql + ") AS " +
				          pgutil::WriteIdentifier("insert_values") + "(" + aliases + ")";
			}
		}
		scopes.back().relations.push_back(target);
		auto on_conflict = node.Get("on_conflict_info");
		if (Present(on_conflict)) {
			result += WriteOnConflict(*on_conflict, target, columns, target_columns, rows);
		}
		result += WriteReturning(node, target);
		scopes.pop_back();
		return result;
	}

	std::string WriteOnConflict(const JSONValue &on_conflict, const Relation &target,
	                            const std::vector<const PgColumnInfo *> &value_columns,
	                            const std::vector<const PgColumnInfo *> &target_columns,
	                            const std::vector<JSONValue> *rows) {
		CheckMembers(on_conflict, {"action_type", "indexed_columns", "set_info", "condition"});
		auto action = on_conflict.GetString("action_type");
		if (action.empty() || action == "THROW") {
			return std::string();
		}
		if (action != "NOTHING" && action != "UPDATE" && action != "REPLACE") {
			Decline("ON CONFLICT " + action);
		}
		if (Present(on_conflict.Get("condition"))) {
			Decline("an ON CONFLICT target with a condition");
		}
		auto &info = *target.info;
		// the conflict target: DuckDB defaults to the primary key, Postgres requires one for DO UPDATE
		std::vector<const PgColumnInfo *> conflict_columns;
		for (auto &name : on_conflict.GetItems("indexed_columns")) {
			auto column = FindTableColumn(info, name.text);
			if (!column) {
				Decline("an ON CONFLICT target of an unknown column");
			}
			conflict_columns.push_back(column);
		}
		if (!conflict_columns.empty()) {
			// DuckDB reports a conflict target that is not a primary key or unique constraint
			bool is_key = false;
			for (auto &key : info.unique_keys) {
				bool same = key.size() == conflict_columns.size();
				for (auto &name : key) {
					bool found = false;
					for (auto column : conflict_columns) {
						found = found || column->name == name;
					}
					same = same && found;
				}
				is_key = is_key || same;
			}
			if (!is_key) {
				Decline("an ON CONFLICT target that is not a unique key");
			}
		}
		if (info.unique_keys.empty()) {
			// DuckDB reports that ON CONFLICT has no key to conflict on
			Decline("ON CONFLICT on a table without unique keys");
		}
		if (conflict_columns.empty() && action != "NOTHING") {
			for (auto &name : info.primary_key) {
				auto column = FindTableColumn(info, name);
				if (!column) {
					Decline("an ON CONFLICT target of an unknown column");
				}
				conflict_columns.push_back(column);
			}
			if (conflict_columns.empty()) {
				Decline("ON CONFLICT DO UPDATE without a primary key");
			}
		}
		std::string result = " ON CONFLICT";
		if (!conflict_columns.empty()) {
			result += " (";
			for (idx_t i = 0; i < conflict_columns.size(); i++) {
				result += (i > 0 ? ", " : "") + pgutil::WriteIdentifier(conflict_columns[i]->pg_name);
			}
			result += ")";
		}
		if (action == "NOTHING") {
			return result + " DO NOTHING";
		}
		// Postgres fails when a statement updates a row twice, DuckDB does not: only VALUES lists whose conflict
		// target values are distinct constants are written
		if (!rows) {
			Decline("ON CONFLICT DO UPDATE with a query");
		}
		std::vector<idx_t> key_indexes;
		for (auto column : conflict_columns) {
			bool found = false;
			for (idx_t i = 0; i < value_columns.size(); i++) {
				if (value_columns[i] == column) {
					key_indexes.push_back(i);
					found = true;
				}
			}
			if (!found) {
				Decline("an ON CONFLICT target column that is not inserted");
			}
		}
		std::vector<std::vector<Constant>> keys;
		for (auto &row : *rows) {
			std::vector<Constant> key;
			for (auto index : key_indexes) {
				Constant value;
				Constant cast;
				auto &column = *value_columns[index];
				if (index >= row.items.size() || !TryGetConstant(row.items[index], value) ||
				    !SupportsColumnType(column.type) || !CastConstant(value, PType::FromPg(column.type), cast)) {
					Decline("ON CONFLICT DO UPDATE with keys that are not constant");
				}
				key.push_back(std::move(cast));
			}
			for (auto &other : keys) {
				bool equal = true;
				for (idx_t k = 0; k < key.size(); k++) {
					equal = equal && !key[k].is_null && !other[k].is_null && key[k].text == other[k].text;
				}
				if (equal) {
					Decline("ON CONFLICT DO UPDATE with duplicate keys");
				}
			}
			keys.push_back(std::move(key));
		}
		if (action == "REPLACE") {
			// INSERT OR REPLACE updates the inserted columns that are not part of the conflict target
			std::string set_clause;
			for (auto column : target_columns) {
				bool is_conflict_column = false;
				for (auto conflict_column : conflict_columns) {
					is_conflict_column = is_conflict_column || conflict_column == column;
				}
				if (is_conflict_column) {
					continue;
				}
				auto name = pgutil::WriteIdentifier(column->pg_name);
				set_clause += (set_clause.empty() ? "" : ", ") + name + " = \"excluded\"." + name;
			}
			if (set_clause.empty()) {
				return result + " DO NOTHING";
			}
			return result + " DO UPDATE SET " + set_clause;
		}
		auto set_info = on_conflict.Get("set_info");
		if (!set_info || set_info->kind != JSONValue::Kind::OBJECT) {
			Decline("ON CONFLICT DO UPDATE without SET");
		}
		CheckMembers(*set_info, {"condition", "columns", "expressions"});
		// the SET expressions see the existing row, under the name of the table, and the excluded row
		scopes.emplace_back();
		scopes.back().relations.push_back(target);
		Relation excluded;
		excluded.binding = "excluded";
		excluded.info = target.info;
		scopes.back().relations.push_back(excluded);
		on_conflict_target = &scopes.back().relations[0];
		on_conflict_scope = scopes.size();
		result += " DO UPDATE SET " + WriteSetClause(*set_info, info);
		auto condition = set_info->Get("condition");
		if (Present(condition)) {
			result += " WHERE " + WriteExpression(*condition);
		}
		on_conflict_target = nullptr;
		on_conflict_scope = 0;
		scopes.pop_back();
		return result;
	}

	std::string WriteMerge(const JSONValue &node) {
		CheckMembers(node, {"type", "modifiers", "cte_map", "target", "source", "join_condition", "using_columns",
		                    "actions", "returning_list"});
		auto &version = transaction.GetDatabase().GetVersion();
		if (!version.AtLeast(15)) {
			Decline("MERGE before Postgres 15");
		}
		auto source = node.Get("source");
		if (!source || source->kind != JSONValue::Kind::OBJECT) {
			Decline("MERGE without a source");
		}
		scopes.emplace_back();
		std::string target_sql;
		auto target = WriteTarget(node.Get("target"), target_sql);
		auto &info = *target.info;
		std::string result =
		    "MERGE INTO " + target_sql + " USING " + WriteTableRef(*source, false, scopes.back().relations) + " ON ";
		auto join_condition = node.Get("join_condition");
		auto &using_columns = node.GetItems("using_columns");
		if (Present(join_condition)) {
			result += WriteExpression(*join_condition);
		} else if (!using_columns.empty()) {
			// Postgres' MERGE has no USING clause
			auto source_alias = source->GetString("alias");
			if (source_alias.empty()) {
				Decline("MERGE USING with a source without alias");
			}
			for (idx_t i = 0; i < using_columns.size(); i++) {
				auto column = FindTableColumn(info, using_columns[i].text);
				if (!column) {
					Decline("MERGE USING an unknown column");
				}
				result += (i > 0 ? " AND " : "") + pgutil::WriteIdentifier(target.binding) + "." +
				          pgutil::WriteIdentifier(column->pg_name) + " = " + pgutil::WriteIdentifier(source_alias) +
				          "." + pgutil::WriteIdentifier(using_columns[i].text);
			}
		} else {
			result += "TRUE";
		}
		auto &actions = node.GetItems("actions");
		if (actions.empty()) {
			Decline("MERGE without actions");
		}
		for (auto &entry : actions) {
			auto condition_kind = entry.GetString("key");
			std::string when;
			if (condition_kind == "WHEN_MATCHED") {
				when = " WHEN MATCHED";
			} else if (condition_kind == "WHEN_NOT_MATCHED_BY_TARGET") {
				when = " WHEN NOT MATCHED";
			} else if (condition_kind == "WHEN_NOT_MATCHED_BY_SOURCE") {
				if (!version.AtLeast(17)) {
					Decline("WHEN NOT MATCHED BY SOURCE before Postgres 17");
				}
				when = " WHEN NOT MATCHED BY SOURCE";
			} else {
				Decline("the MERGE condition " + condition_kind);
			}
			auto value = entry.Get("value");
			if (!value || value->kind != JSONValue::Kind::ARRAY || value->items.empty()) {
				Decline("a MERGE condition without actions");
			}
			for (auto &action : value->items) {
				result += when + WriteMergeAction(action, info);
			}
		}
		scopes.pop_back();
		return result;
	}

	std::string WriteMergeAction(const JSONValue &action, const PgTableInfo &info) {
		CheckMembers(action, {"action_type", "condition", "update_info", "insert_columns", "expressions",
		                      "column_order", "default_values", "exclude_columns"});
		auto column_order = action.GetString("column_order");
		if (!column_order.empty() && column_order != "INSERT_BY_POSITION") {
			Decline("MERGE ... INSERT BY NAME");
		}
		std::string result;
		auto condition = action.Get("condition");
		if (Present(condition)) {
			result += " AND " + WriteExpression(*condition);
		}
		result += " THEN ";
		auto type = action.GetString("action_type");
		if (type == "MERGE_UPDATE") {
			auto update_info = action.Get("update_info");
			// UPDATE without SET updates all columns by name in DuckDB
			if (!update_info || update_info->GetItems("columns").empty()) {
				Decline("MERGE ... UPDATE without SET");
			}
			CheckMembers(*update_info, {"columns", "expressions"});
			return result + "UPDATE SET " + WriteSetClause(*update_info, info);
		}
		if (type == "MERGE_DELETE") {
			return result + "DELETE";
		}
		if (type == "MERGE_DO_NOTHING") {
			return result + "DO NOTHING";
		}
		if (type != "MERGE_INSERT") {
			Decline("the MERGE action " + type);
		}
		if (IsTrue(action.Get("default_values"))) {
			return result + "INSERT DEFAULT VALUES";
		}
		auto &expressions = action.GetItems("expressions");
		if (expressions.empty()) {
			// INSERT without values inserts all columns by name in DuckDB
			Decline("MERGE ... INSERT without values");
		}
		std::vector<const PgColumnInfo *> columns;
		auto &insert_columns = action.GetItems("insert_columns");
		if (insert_columns.empty()) {
			for (auto &column : info.columns) {
				columns.push_back(&column);
			}
		} else {
			for (auto &name : insert_columns) {
				auto column = FindTableColumn(info, name.text);
				if (!column) {
					Decline("MERGE ... INSERT into an unknown column");
				}
				columns.push_back(column);
			}
		}
		if (columns.size() != expressions.size()) {
			Decline("MERGE ... INSERT with a different number of values and columns");
		}
		std::string column_list;
		std::string value_list;
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &value = expressions[i];
			std::string value_sql;
			if (columns[i]->default_kind == 'g') {
				if (!IsNullOrDefault(value)) {
					Decline("MERGE ... INSERT into a generated column");
				}
				continue;
			}
			if (columns[i]->default_kind == 'd') {
				auto value_class = value.GetString("class");
				if (IsNullOrDefault(value)) {
					value_sql = "DEFAULT";
				} else if (value_class != "CONSTANT" && value_class != "CAST") {
					Decline("MERGE ... INSERT of a value that is not constant into a column with a default");
				} else {
					value_sql = WriteAssignment(value, *columns[i]);
				}
			} else {
				value_sql = WriteAssignment(value, *columns[i]);
			}
			column_list += (column_list.empty() ? "" : ", ") + pgutil::WriteIdentifier(columns[i]->pg_name);
			value_list += (value_list.empty() ? "" : ", ") + value_sql;
		}
		if (column_list.empty()) {
			return result + "INSERT DEFAULT VALUES";
		}
		return result + "INSERT (" + column_list + ") VALUES (" + value_list + ")";
	}

public:
	const JSONValue *root = nullptr;

private:
	Context &context;
	Factory &factory;
	PgTransaction &transaction;
	QueryPushdownInput &input;
	bool binary_collation;
	std::vector<PType> result_types;
	std::vector<std::string> result_names;
	std::set<const JSONValue *> result_nodes;
	std::set<const JSONValue *> positional_nodes;
	std::deque<SelectScope> scopes;
	//! The types of the select list entries of the SELECTs written
	std::map<const JSONValue *, std::vector<PType>> select_types;
	//! The columns the SELECTs written produce, and whether they are known
	std::map<const JSONValue *, std::pair<std::vector<std::pair<std::string, PType>>, bool>> select_columns;
	//! The CTEs visible where the writer is, innermost last
	std::deque<std::vector<Relation>> cte_scopes;
	idx_t unnamed_subquery_index = 0;
	//! ON CONFLICT DO UPDATE: the existing row, which unqualified columns of the scope (1-based) refer to
	const Relation *on_conflict_target = nullptr;
	idx_t on_conflict_scope = 0;
	//! The tables of the query, in the order they were found, and the columns of them it reads or writes
	std::vector<const PgTableInfo *> seen_tables;
	std::map<const PgTableInfo *, std::set<idx_t>> used_columns;
};

//! Whether the query is a plain scan of one table, which the table scan runs with its projection and filters
bool IsSimpleFilter(const JSONValue &expr) {
	auto expression_class = expr.GetString("class");
	if (expression_class == "CONJUNCTION") {
		for (auto &child : expr.GetItems("children")) {
			if (!IsSimpleFilter(child)) {
				return false;
			}
		}
		return true;
	}
	if (expression_class == "COMPARISON") {
		auto left = expr.Get("left");
		auto right = expr.Get("right");
		if (!left || !right) {
			return false;
		}
		auto left_class = left->GetString("class");
		auto right_class = right->GetString("class");
		return (left_class == "COLUMN_REF" && right_class == "CONSTANT") ||
		       (left_class == "CONSTANT" && right_class == "COLUMN_REF");
	}
	if (expression_class == "OPERATOR") {
		auto type = expr.GetString("type");
		auto &children = expr.GetItems("children");
		if (children.empty()) {
			return false;
		}
		if (type == "OPERATOR_IS_NULL" || type == "OPERATOR_IS_NOT_NULL") {
			return children[0].GetString("class") == "COLUMN_REF";
		}
		if (type == "COMPARE_IN") {
			if (children[0].GetString("class") != "COLUMN_REF") {
				return false;
			}
			for (idx_t i = 1; i < children.size(); i++) {
				if (children[i].GetString("class") != "CONSTANT") {
					return false;
				}
			}
			return true;
		}
	}
	return false;
}

bool IsTrivialQuery(const JSONValue &node) {
	if (node.GetString("type") != "SELECT_NODE") {
		return false;
	}
	auto cte_map = node.Get("cte_map");
	if (cte_map && !cte_map->GetItems("map").empty()) {
		return false;
	}
	for (auto &modifier : node.GetItems("modifiers")) {
		auto offset = modifier.Get("offset");
		if (modifier.GetString("type") != "LIMIT_MODIFIER" || (offset && offset->kind != JSONValue::Kind::NUL)) {
			return false;
		}
	}
	auto from_table = node.Get("from_table");
	if (!from_table || from_table->GetString("type") != "BASE_TABLE") {
		return false;
	}
	auto sample = from_table->Get("sample");
	if (sample && sample->kind != JSONValue::Kind::NUL) {
		return false;
	}
	auto having = node.Get("having");
	auto qualify = node.Get("qualify");
	auto node_sample = node.Get("sample");
	auto aggregate_handling = node.GetString("aggregate_handling");
	if (!node.GetItems("group_expressions").empty() || !node.GetItems("group_sets").empty() ||
	    (having && having->kind != JSONValue::Kind::NUL) || (qualify && qualify->kind != JSONValue::Kind::NUL) ||
	    (node_sample && node_sample->kind != JSONValue::Kind::NUL) ||
	    (!aggregate_handling.empty() && aggregate_handling != "STANDARD_HANDLING")) {
		return false;
	}
	for (auto &expr : node.GetItems("select_list")) {
		auto expression_class = expr.GetString("class");
		if (expression_class != "COLUMN_REF" && expression_class != "STAR") {
			return false;
		}
	}
	auto where = node.Get("where_clause");
	return !where || where->kind == JSONValue::Kind::NUL || IsSimpleFilter(*where);
}

//! Removes the positions in the query text, which do not change what a modification does
void RemoveQueryLocations(JSONValue &value) {
	auto &members = value.members;
	members.erase(std::remove_if(members.begin(), members.end(),
	                             [](const std::pair<std::string, JSONValue> &member) {
		                             return member.first == "query_location" || member.first == "query_location_length";
	                             }),
	              members.end());
	for (auto &member : members) {
		RemoveQueryLocations(member.second);
	}
	for (auto &item : value.items) {
		RemoveQueryLocations(item);
	}
}

} // namespace

void PgDatabase::CheckCollation(Context &context) {
	std::lock_guard<std::mutex> guard(collation_lock);
	if (collation_checked) {
		return;
	}
	collation_checked = true;
	auto connection = pool->Acquire();
	std::string provider_query = version.AtLeast(15) ? "datlocprovider::text" : "'c'";
	std::string locale_query = version.AtLeast(17) ? "datlocale" : "NULL";
	auto result = connection->TryQuery(&context, "SELECT datcollate, " + provider_query + ", datctype, " +
	                                                 locale_query + ", pg_encoding_to_char(encoding)" +
	                                                 " FROM pg_database WHERE datname = current_database()");
	if (!result || result->Count() == 0) {
		return;
	}
	auto collation = pgutil::Lower(result->GetString(0, 0));
	auto provider = result->GetString(0, 1);
	auto ctype = pgutil::Lower(result->GetString(0, 2));
	auto locale = result->IsNull(0, 3) ? std::string() : pgutil::Lower(result->GetString(0, 3));
	bool utf8 = pgutil::Lower(result->GetString(0, 4)) == "utf8";
	auto ascii_ctype = [](const std::string &name) {
		return name == "c" || name == "posix";
	};
	// string ordering matches DuckDB's (byte-wise) only with C-like collations, and case mapping matches DuckDB's
	// (Unicode) only when the character classification is not plain ASCII
	if (provider == "b") {
		binary_collation = true;
		unicode_case_mapping = utf8 && !ascii_ctype(locale);
	} else if (provider == "c") {
		binary_collation = collation == "c" || collation == "posix" || collation == "c.utf-8" || collation == "c.utf8";
		unicode_case_mapping = utf8 && !ascii_ctype(ctype);
	} else {
		// ICU
		unicode_case_mapping = utf8;
	}
}

bool PgDatabase::HasBinaryCollation(Context &context) {
	CheckCollation(context);
	return binary_collation;
}

bool PgDatabase::HasUnicodeCaseMapping(Context &context) {
	CheckCollation(context);
	return unicode_case_mapping;
}

void PgDatabase::PushdownRemoteQuery(QueryPushdownInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto json = input.GetQuery();
	if (json.empty()) {
		return;
	}
	auto debug = [&](const std::string &reason) {
		if (DebugPrintQueries()) {
			fprintf(stdout, "Remote pushdown: executing locally, %s\n", reason.c_str());
			fflush(stdout);
		}
	};
	auto collation = StringSetting(context, "default_collation");
	if (collation && !collation->empty()) {
		debug("default_collation is set");
		return;
	}
	auto node = JSONValue::Parse(json);
	auto type = node.GetString("type");
	bool modification = type == "INSERT_QUERY_NODE" || type == "UPDATE_QUERY_NODE" || type == "DELETE_QUERY_NODE" ||
	                    type == "MERGE_QUERY_NODE";
	if (type == "MERGE_QUERY_NODE" && !node.GetItems("returning_list").empty()) {
		// as the original's MERGE into a Postgres table
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "RETURNING is not implemented for Postgres yet");
	}
	if (modification) {
		if (read_only) {
			// DuckDB reports that the database is read-only
			return;
		}
		RemoveQueryLocations(node);
	} else {
		if (input.GetColumnCount() == 0) {
			// a query DuckDB cannot bind: it reports the error
			return;
		}
		if (type != "SELECT_NODE" && type != "SET_OPERATION_NODE") {
			return;
		}
		if (ParallelScansSupported() && IsTrivialQuery(node)) {
			return;
		}
	}
	auto &transaction = input.GetTransaction().Cast<PgTransaction>();
	auto query_id = context.GetQueryId();
	if (!modification && query_id && transaction.declined_modification_query == query_id) {
		debug("a query of a modification that runs in DuckDB");
		return;
	}
	std::string sql;
	bool requires_time_zone;
	bool requires_iso_date_style;
	bool has_returning = false;
	std::shared_ptr<PgColumnCheck> column_check;
	try {
		PgSQLWriter writer(context, transaction, input, HasBinaryCollation(context));
		writer.root = &node;
		sql = modification ? writer.WriteModification(node, has_returning) : writer.WriteQuery(node);
		requires_time_zone = writer.requires_time_zone;
		requires_iso_date_style = writer.requires_iso_date_style;
		if (CheckColumnTypes(context)) {
			column_check = writer.BuildColumnCheck(*this);
		}
	} catch (NotPushable &ex) {
		debug(ex.reason);
		if (modification) {
			transaction.declined_modification_query = query_id;
		}
		return;
	}
	std::vector<Value> preliminary_queries;
	if (requires_time_zone) {
		auto time_zone = StringSetting(context, "TimeZone");
		if (time_zone && !time_zone->empty()) {
			preliminary_queries.push_back(
			    Value::Create(factory, varchar_t("SET LOCAL TimeZone = " + pgutil::WriteLiteral(*time_zone))));
		}
	}
	if (requires_iso_date_style) {
		// reverted at the end of the transaction
		preliminary_queries.push_back(Value::Create(factory, varchar_t("SET LOCAL DateStyle = 'ISO'")));
	}
	// the bind of the postgres_query describes the columns together with the query
	auto check_key = sql;
	while (!check_key.empty() &&
	       (std::isspace(static_cast<unsigned char>(check_key.back())) || check_key.back() == ';')) {
		check_key.pop_back();
	}
	transaction.SetColumnCheck(check_key, std::move(column_check));
	input.SetFunctionName("postgres_query");
	input.AddArgument(Value::Create(factory, varchar_t(name)));
	input.AddArgument(Value::Create(factory, varchar_t(sql)));
	if (!preliminary_queries.empty()) {
		input.AddNamedArgument("preliminary_queries", Value::CreateList(factory, preliminary_queries));
	}
	input.AddNamedArgument("modifies_database", Value::Create(factory, modification));
	if (modification && !has_returning) {
		// the number of changed rows, as for DuckDB's own INSERT, UPDATE, DELETE and MERGE
		input.AddNamedArgument("return_changed_rows", Value::Create(factory, true));
	}
}

} // namespace postgres_scanner
