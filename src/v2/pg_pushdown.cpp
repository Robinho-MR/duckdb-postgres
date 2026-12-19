#include "pg_catalog.hpp"
#include "pg_common.hpp"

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

	std::string WriteQuery(const JSONValue &node) {
		CollectResultNodes(node);
		return WriteQueryNode(node);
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
		return nullptr;
	}

	std::string WriteQueryNode(const JSONValue &node) {
		auto cte_map = node.Get("cte_map");
		if (cte_map && !cte_map->GetItems("map").empty()) {
			Decline("common table expressions");
		}
		auto type = node.GetString("type");
		if (type == "SELECT_NODE") {
			return WriteSelectNode(node);
		}
		if (type == "SET_OPERATION_NODE") {
			return WriteSetOperationNode(node);
		}
		Decline("a query node of type " + type);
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
			} else if (expression_class != "STAR" && expression_class != "COLUMN_REF") {
				// name the column the way DuckDB does
				auto column_name = use_result_types ? result_names[i] : ExpressionName(expr);
				result += " AS " + pgutil::WriteIdentifier(ColumnAlias(column_name, i));
			}
		}
		auto &item_types = select_types[&node];
		for (auto &expr : select_list) {
			item_types.push_back(IsStar(expr) ? PType() : InferType(expr));
		}
		if (!from.empty()) {
			result += " FROM " + from;
		}
		auto where = node.Get("where_clause");
		if (where && where->kind != JSONValue::Kind::NUL) {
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
			if ((is_operator && is_operator->boolean) || (filter && filter->kind != JSONValue::Kind::NUL) ||
			    (order_bys && !order_bys->GetItems("orders").empty()) || !expr.GetString("schema").empty()) {
				Decline("a column of a subquery without alias");
			}
			auto name = expr.GetString("function_name");
			for (auto c : name) {
				if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
					Decline("a column of a subquery without alias");
				}
			}
			auto distinct = expr.Get("distinct");
			std::string result = name + "(" + (distinct && distinct->boolean ? "DISTINCT " : "");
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
				Decline("ORDER BY position that cannot be resolved");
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
		return table->GetInfo();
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
			std::string result = "(" + WriteTableRef(*left, false, relations) + " ";
			bool lateral_right = false;
			if (ref_type == "CROSS") {
				result += "CROSS JOIN ";
				lateral_right = true;
			} else if (ref_type == "REGULAR" || ref_type.empty()) {
				if (join_type == "INNER") {
					result += "INNER JOIN ";
					lateral_right = true;
				} else if (join_type == "LEFT") {
					result += "LEFT JOIN ";
					lateral_right = true;
				} else if (join_type == "RIGHT") {
					result += "RIGHT JOIN ";
				} else if (join_type == "OUTER") {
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
			if (condition && condition->kind != JSONValue::Kind::NUL) {
				result += " ON " + WriteExpression(*condition);
			} else if (!using_columns.empty()) {
				Decline("a join with USING");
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
			Relation relation;
			relation.binding = alias;
			auto leftmost = LeftmostSelect(*node);
			if (!leftmost) {
				relation.known = false;
			} else {
				auto types_entry = select_types.find(leftmost);
				bool is_set_operation = leftmost != node;
				idx_t item_index = 0;
				for (auto &item : leftmost->GetItems("select_list")) {
					PType item_type;
					if (!is_set_operation && types_entry != select_types.end() &&
					    item_index < types_entry->second.size()) {
						item_type = types_entry->second[item_index];
					}
					item_index++;
					if (IsStar(item)) {
						relation.known = false;
						break;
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
					relation.columns.emplace_back(name, item_type);
				}
			}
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
		Decline("a table reference of type " + type);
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
		for (auto &relation : scope.relations) {
			if (!relation.known) {
				unknown = true;
				continue;
			}
			ResolvedColumn candidate;
			if (FindRelationColumn(relation, name, candidate)) {
				matches++;
				result = candidate;
			}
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

	static void CheckColumnType(const PgColumnInfo &column) {
		switch (column.type.id) {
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
		default:
			Decline("the column " + column.name + " of an unsupported type");
		}
		switch (column.type.info) {
		case PgTypeAnnotation::STANDARD:
		case PgTypeAnnotation::FIXED_LENGTH_CHAR:
		case PgTypeAnnotation::NUMERIC_AS_DOUBLE:
		case PgTypeAnnotation::CAST_TO_VARCHAR:
		case PgTypeAnnotation::JSONB:
			break;
		default:
			Decline("the column " + column.name + " of an unsupported type");
		}
	}

	std::string WriteResolvedColumn(const ResolvedColumn &resolved, const std::string &qualifier) {
		std::string name;
		if (resolved.column) {
			CheckColumnType(*resolved.column);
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
					if (!ResolveInScope(scopes[i - 1], name, resolved)) {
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
		    {"datetime", LogicalTypeId::TIMESTAMP},
		    {"timestamptz", LogicalTypeId::TIMESTAMP_TZ},
		    {"interval", LogicalTypeId::INTERVAL},
		    {"uuid", LogicalTypeId::UUID},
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
		return false;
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
			return "DATE " + pgutil::WriteLiteral(text);
		case LogicalTypeId::TIME:
			return "TIME " + pgutil::WriteLiteral(text);
		case LogicalTypeId::TIMESTAMP:
			return "TIMESTAMP " + pgutil::WriteLiteral(text);
		case LogicalTypeId::TIMESTAMP_TZ:
			requires_time_zone = true;
			return "TIMESTAMPTZ " + pgutil::WriteLiteral(text);
		case LogicalTypeId::INTERVAL:
			return "INTERVAL " + pgutil::WriteLiteral(text);
		case LogicalTypeId::UUID:
			return "UUID " + pgutil::WriteLiteral(text);
		default:
			Decline("a constant of an unsupported type");
		}
	}

	//===--------------------------------------------------------------------===//
	// Types of expressions
	//===--------------------------------------------------------------------===//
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
		if (expression_class == "OPERATOR") {
			if (type == "OPERATOR_IS_NULL" || type == "OPERATOR_IS_NOT_NULL" || type == "OPERATOR_NOT" ||
			    type == "COMPARE_IN" || type == "COMPARE_NOT_IN") {
				return PType(LogicalTypeId::BOOLEAN);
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
		if (expression_class == "FUNCTION") {
			auto name = FunctionName(expr);
			std::vector<const JSONValue *> arguments;
			try {
				arguments = Arguments(expr);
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
			    name == "prefix") {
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
			if (name == "stddev" || name == "variance" || name == "stddev_pop" || name == "stddev_samp" ||
			    name == "var_pop" || name == "var_samp" || name == "/") {
				return PType(LogicalTypeId::DOUBLE);
			}
			if ((name == "+" || name == "-" || name == "*" || name == "%") && arguments.size() == 2) {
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
			return PType();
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
			if (!relation_name.empty()) {
				return pgutil::WriteIdentifier(relation_name) + ".*";
			}
			return "*";
		}
		if (expression_class == "FUNCTION") {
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
		Decline("an expression of class " + expression_class);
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
		return AGGREGATES.count(name) > 0;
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
					// e.g. date arithmetic, which Postgres does differently
					Decline("arithmetic on values that are not numbers");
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
		if (name == "ifnull" && arguments.size() == 2) {
			return "coalesce(" + WriteArgumentList(arguments) + ")";
		}
		Decline("the function " + name);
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
	std::deque<SelectScope> scopes;
	//! The types of the select list entries of the SELECTs written
	std::map<const JSONValue *, std::vector<PType>> select_types;
	idx_t unnamed_subquery_index = 0;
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

} // namespace

bool PgDatabase::HasBinaryCollation(Context &context) {
	std::lock_guard<std::mutex> guard(collation_lock);
	if (!collation_checked) {
		collation_checked = true;
		auto connection = pool->Acquire();
		std::string provider_query = version.AtLeast(15) ? "datlocprovider::text" : "'c'";
		auto result = connection->TryQuery(&context, "SELECT datcollate, " + provider_query +
		                                                 " FROM pg_database WHERE datname = current_database()");
		if (result && result->Count() > 0) {
			auto collation = pgutil::Lower(result->GetString(0, 0));
			auto provider = result->GetString(0, 1);
			if (provider == "b") {
				binary_collation = true;
			} else if (provider == "c") {
				binary_collation =
				    collation == "c" || collation == "posix" || collation == "c.utf-8" || collation == "c.utf8";
			}
		}
	}
	return binary_collation;
}

void PgDatabase::PushdownRemoteQuery(QueryPushdownInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto json = input.GetQuery();
	if (json.empty() || input.GetColumnCount() == 0) {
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
	if (type != "SELECT_NODE" && type != "SET_OPERATION_NODE") {
		return;
	}
	if (ParallelScansSupported() && IsTrivialQuery(node)) {
		return;
	}
	auto &transaction = input.GetTransaction().Cast<PgTransaction>();
	std::string sql;
	bool requires_time_zone;
	try {
		PgSQLWriter writer(context, transaction, input, HasBinaryCollation(context));
		writer.root = &node;
		sql = writer.WriteQuery(node);
		requires_time_zone = writer.requires_time_zone;
	} catch (NotPushable &ex) {
		debug(ex.reason);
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
	input.SetFunctionName("postgres_query");
	input.AddArgument(Value::Create(factory, varchar_t(name)));
	input.AddArgument(Value::Create(factory, varchar_t(sql)));
	if (!preliminary_queries.empty()) {
		input.AddNamedArgument("preliminary_queries", Value::CreateList(factory, preliminary_queries));
	}
	input.AddNamedArgument("modifies_database", Value::Create(factory, false));
}

} // namespace postgres_scanner
