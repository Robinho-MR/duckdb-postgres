#include "pg_common.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>

namespace postgres_scanner {

void ThrowError(ErrorCode code, const std::string &message) {
	throw duckdb::cxx::Exception(static_cast<int>(code), message, message);
}

void ThrowError(ErrorCode code, const std::string &message, const std::map<std::string, std::string> &extra_info) {
	throw duckdb::cxx::Exception(static_cast<int>(code), message, message, extra_info);
}

namespace pgutil {

std::string Lower(std::string_view text) {
	std::string result(text);
	for (auto &c : result) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return result;
}

std::string Upper(std::string_view text) {
	std::string result(text);
	for (auto &c : result) {
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	}
	return result;
}

bool CIEquals(std::string_view a, std::string_view b) {
	if (a.size() != b.size()) {
		return false;
	}
	for (idx_t i = 0; i < a.size(); i++) {
		if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
			return false;
		}
	}
	return true;
}

bool StartsWith(std::string_view text, std::string_view prefix) {
	return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool Contains(std::string_view text, std::string_view needle) {
	return text.find(needle) != std::string_view::npos;
}

std::string Replace(std::string text, std::string_view from, std::string_view to) {
	if (from.empty()) {
		return text;
	}
	size_t pos = 0;
	while ((pos = text.find(from, pos)) != std::string::npos) {
		text.replace(pos, from.size(), to);
		pos += to.size();
	}
	return text;
}

std::vector<std::string> Split(const std::string &text, char delimiter) {
	std::vector<std::string> result;
	std::string current;
	for (auto c : text) {
		if (c == delimiter) {
			result.push_back(std::move(current));
			current.clear();
		} else {
			current += c;
		}
	}
	result.push_back(std::move(current));
	return result;
}

static std::string Quote(const std::string &text, char quote) {
	std::string result(1, quote);
	for (auto c : text) {
		if (c == quote) {
			result += quote;
		}
		result += c;
	}
	result += quote;
	return result;
}

std::string WriteIdentifier(const std::string &identifier) {
	return Quote(identifier, '"');
}

std::string QuoteIdentifier(const std::string &identifier) {
	static constexpr const char *KEYWORDS[] = {
	    "all",    "and",    "any",     "array",  "as",    "asc",    "both",    "case",      "cast",  "check",
	    "column", "create", "default", "desc",   "do",    "else",   "end",     "false",     "for",   "from",
	    "grant",  "group",  "having",  "in",     "into",  "is",     "join",    "limit",     "not",   "null",
	    "on",     "or",     "order",   "select", "table", "then",   "to",      "true",      "union", "unique",
	    "user",   "using",  "when",    "where",  "with",  "offset", "primary", "references"};
	bool plain =
	    !identifier.empty() && (std::islower(static_cast<unsigned char>(identifier[0])) || identifier[0] == '_');
	for (auto c : identifier) {
		if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_')) {
			plain = false;
		}
	}
	if (plain) {
		for (auto keyword : KEYWORDS) {
			if (identifier == keyword) {
				plain = false;
			}
		}
	}
	return plain ? identifier : WriteIdentifier(identifier);
}

std::string WriteLiteral(const std::string &literal) {
	return Quote(literal, '\'');
}

std::string WriteLiteralsCommaSeparated(const std::vector<std::string> &literals) {
	std::string result;
	for (auto &literal : literals) {
		if (!result.empty()) {
			result += ", ";
		}
		result += WriteLiteral(literal);
	}
	return result;
}

std::string DuckLiteral(const std::string &text) {
	return Quote(text, '\'');
}

std::string EscapeConnectionValue(const std::string &value) {
	std::string result = "'";
	for (auto c : value) {
		if (c == '\'' || c == '\\') {
			result += '\\';
		}
		result += c;
	}
	return result + "'";
}

} // namespace pgutil

std::optional<Value> GetSetting(Context &context, const char *name) {
	auto option = context.GetConfig().TryGetOption(name);
	if (!option || option->value.IsNull()) {
		return std::nullopt;
	}
	return std::move(option->value);
}

bool BooleanSetting(Context &context, const char *name, bool default_value) {
	auto value = GetSetting(context, name);
	if (!value) {
		return default_value;
	}
	return value->Get<bool>();
}

std::optional<uint64_t> UnsignedSetting(Context &context, const char *name) {
	auto value = GetSetting(context, name);
	if (!value) {
		return std::nullopt;
	}
	return value->Cast(context.GetFactory(), context.GetFactory().ParseType("UBIGINT")).Get<uint64_t>();
}

std::optional<std::string> StringSetting(Context &context, const char *name) {
	auto value = GetSetting(context, name);
	if (!value) {
		return std::nullopt;
	}
	return value->ToText();
}

static std::atomic<bool> debug_print_queries {false};

bool DebugPrintQueries() {
	return debug_print_queries.load();
}

void SetDebugPrintQueries(bool enabled) {
	debug_print_queries = enabled;
}

} // namespace postgres_scanner
