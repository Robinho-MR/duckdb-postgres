#include "pg_scan.hpp"

#include <cctype>
#include <cstdio>

namespace postgres_scanner {

namespace {

struct HstorePair {
	std::string key;
	std::optional<std::string> value;
};

bool IsSpace(char c) {
	return std::isspace(static_cast<unsigned char>(c));
}

void SkipWhitespace(const std::string &input, idx_t &pos) {
	while (pos < input.size() && IsSpace(input[pos])) {
		++pos;
	}
}

bool IsNullLiteral(const std::string &s) {
	return s.size() == 4 && pgutil::Lower(s) == "null";
}

[[noreturn]] void ThrowSyntaxError(char near, idx_t pos) {
	ThrowError(ErrorCode::INVALID_INPUT, std::string("syntax error in hstore, near \"") + near + "\" at position " +
	                                         std::to_string(static_cast<int>(pos)));
}

//! A key or a value; nothing for an unquoted NULL value, or at the end of the input
std::optional<std::string> ReadToken(const std::string &input, idx_t &pos, bool is_key) {
	SkipWhitespace(input, pos);
	if (pos >= input.size()) {
		return std::nullopt;
	}

	std::string result;
	if (input[pos] == '"') {
		++pos;
		while (pos < input.size()) {
			char c = input[pos];
			++pos;
			if (c == '"') {
				return result;
			}
			if (c == '\\') {
				if (pos >= input.size()) {
					break;
				}
				result += input[pos];
				++pos;
			} else {
				result += c;
			}
		}
		ThrowError(ErrorCode::INVALID_INPUT, "syntax error in hstore: unexpected end of string");
	}

	auto terminator = is_key ? '=' : ',';
	while (pos < input.size()) {
		char c = input[pos];
		if (IsSpace(c) || c == terminator) {
			break;
		}
		if (c == '\\') {
			++pos;
			if (pos >= input.size()) {
				ThrowError(ErrorCode::INVALID_INPUT, "syntax error in hstore: unexpected end of string");
			}
			result += input[pos];
		} else {
			result += c;
		}
		++pos;
	}

	if (is_key && result.empty()) {
		ThrowSyntaxError(input[pos], pos);
	}
	if (!is_key && IsNullLiteral(result)) {
		return std::nullopt;
	}
	return result;
}

void ExpectArrow(const std::string &input, idx_t &pos) {
	SkipWhitespace(input, pos);
	if (pos + 1 >= input.size() || input[pos] != '=' || input[pos + 1] != '>') {
		ThrowSyntaxError(pos < input.size() ? input[pos] : '?', pos);
	}
	pos += 2;
}

std::vector<HstorePair> ParseHstore(const std::string &input) {
	std::vector<HstorePair> pairs;
	idx_t pos = 0;

	SkipWhitespace(input, pos);
	while (pos < input.size()) {
		auto key = ReadToken(input, pos, true);
		ExpectArrow(input, pos);
		auto value = ReadToken(input, pos, false);
		pairs.push_back({key ? std::move(*key) : std::string(), std::move(value)});

		SkipWhitespace(input, pos);
		if (pos >= input.size()) {
			break;
		}
		if (input[pos] != ',') {
			ThrowSyntaxError(input[pos], pos);
		}
		++pos;
		SkipWhitespace(input, pos);
	}
	return pairs;
}

void JsonEscapeString(std::string &out, const std::string &s) {
	out += '"';
	for (char c : s) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (static_cast<unsigned char>(c) < 0x20) {
				char buf[8];
				snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
				out += buf;
			} else {
				out += c;
			}
			break;
		}
	}
	out += '"';
}

void HstoreGetExec(ScalarFunction::ExecInput &input) {
	ScalarExecutor::Execute<std::optional<std::string>, std::string_view, std::string_view>(
	    input, [](std::string_view hstore, std::string_view key) -> std::optional<std::string> {
		    auto pairs = ParseHstore(std::string(hstore));
		    // the last pair of a key wins
		    for (auto it = pairs.rbegin(); it != pairs.rend(); ++it) {
			    if (it->key == key) {
				    return it->value;
			    }
		    }
		    return std::nullopt;
	    });
}

void HstoreToJsonExec(ScalarFunction::ExecInput &input) {
	ScalarExecutor::Execute<std::string, std::string_view>(input, [](std::string_view hstore) -> std::string {
		auto pairs = ParseHstore(std::string(hstore));
		std::string json = "{";
		bool first = true;
		for (auto &pair : pairs) {
			if (!first) {
				json += ", ";
			}
			first = false;
			JsonEscapeString(json, pair.key);
			json += ": ";
			if (pair.value) {
				JsonEscapeString(json, *pair.value);
			} else {
				json += "null";
			}
		}
		json += '}';
		return json;
	});
}

} // namespace

void RegisterPostgresHstoreFunctions(Extension &extension, Factory &factory) {
	auto varchar = factory.ParseType("VARCHAR");

	auto hstore_get = ScalarFunction::Create(factory);
	hstore_get.SetName("postgres_hstore_get").SetExecCallback(HstoreGetExec);
	hstore_get.GetSignature().AddParameter(varchar).AddParameter(varchar).SetReturnType(varchar);
	hstore_get.SetFallibility(FunctionFallibility::FALLIBLE);
	extension.Register(hstore_get);

	auto hstore_to_json = ScalarFunction::Create(factory);
	hstore_to_json.SetName("postgres_hstore_to_json").SetExecCallback(HstoreToJsonExec);
	// JSON is VARCHAR under the alias, as DuckDB's json extension defines it
	hstore_to_json.GetSignature().AddParameter(varchar).SetReturnType(varchar.WithAlias(factory, "JSON"));
	hstore_to_json.SetFallibility(FunctionFallibility::FALLIBLE);
	extension.Register(hstore_to_json);
}

} // namespace postgres_scanner
