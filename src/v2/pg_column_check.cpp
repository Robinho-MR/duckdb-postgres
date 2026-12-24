#include "pg_column_check.hpp"

#include <algorithm>

namespace postgres_scanner {

namespace {

constexpr idx_t NO_CHECK = static_cast<idx_t>(-1);

bool IsVirtualColumn(const PgScanBindData &bind, idx_t column) {
	return TableFunction::IsVirtualColumn(column) || column >= bind.names.size() || column >= bind.column_types.size();
}

//! The cast that is added to the column when it is read, empty if it is read as it is
bool HasReadCast(const PgType &type) {
	if (type.info == PgTypeAnnotation::CAST_TO_VARCHAR) {
		return true;
	}
	return type.id == LogicalTypeId::LIST && type.info == PgTypeAnnotation::STANDARD && !type.children.empty() &&
	       type.children[0].info == PgTypeAnnotation::CAST_TO_VARCHAR;
}

std::string GetTableName(const PgScanBindData &bind) {
	return pgutil::WriteIdentifier(bind.schema_name) + "." + pgutil::WriteIdentifier(bind.table_name);
}

[[noreturn]] void ThrowChanged(Context &context, const PgScanBindData &bind, const std::string &message) {
	if (!bind.table_name.empty()) {
		// the table is removed from the cache when the query fails
		try {
			auto database = PgDatabase::Find(context, bind.database_name);
			if (database) {
				database->MarkTableChanged(context, bind.schema_name, bind.table_name);
			}
		} catch (...) {
			// the query reports its own error
		}
	}
	std::map<std::string, std::string> info {{PgColumnCheck::COLUMN_TYPE_CHANGED, bind.table_name}};
	ThrowError(ErrorCode::INVALID_INPUT, message, info);
}

void VerifyColumn(Context &context, const PgScanBindData &bind, idx_t column, PGresult *result, idx_t result_index) {
	PgColumnType described;
	described.oid = PQftype(result, static_cast<int>(result_index));
	described.type_modifier = PQfmod(result, static_cast<int>(result_index));
	if (ColumnTypeMatches(bind.redshift, bind.type_config, described, bind.column_types[column], bind.types[column])) {
		return;
	}
	auto type_name = bind.types[column].ToLogicalType(context.GetFactory()).ToText();
	if (bind.table_name.empty()) {
		ThrowChanged(context, bind,
		             "The type of the column \"" + bind.names[column] +
		                 "\" of the Postgres query was changed since the query was prepared, it is not " + type_name +
		                 " any more. Prepare the query again");
	}
	ThrowChanged(
	    context, bind,
	    "The type of the column \"" + bind.names[column] + "\" of the Postgres table " + GetTableName(bind) +
	        " was changed since the table was loaded into the catalog, it is not " + type_name +
	        " any more. Run the query again (in a new transaction) to use the current definition of the table");
}

void CheckDescribed(PGConnection &connection, const PgDescribeCommand &command) {
	for (auto result : {command.prepare_result.get(), command.describe_result.get()}) {
		PGresult *res = result ? result->res : nullptr;
		if (PQresultStatus(res) != PGRES_COMMAND_OK) {
			connection.ThrowOwnedResultError(res, ErrorCode::BINDER, "Failed to check the types of Postgres columns: ");
		}
	}
}

} // namespace

bool PgColumnCheck::IsEnabled(Context &context) {
	return BooleanSetting(context, "pg_check_column_types", true);
}

bool PgColumnCheck::RequiresCheck(const PgScanBindData &bind, idx_t column) {
	if (IsVirtualColumn(bind, column)) {
		return false;
	}
	if (bind.redshift && bind.column_types[column].oid == 0) {
		// a late-binding view: the types of its columns are only known by their formatted names
		return false;
	}
	// Postgres converts a column that is read with a cast, whatever its type is
	return !HasReadCast(bind.types[column]);
}

void PgColumnCheck::VerifyScanResult(Context &context, const PgScanBindData &bind, const std::vector<idx_t> &column_ids,
                                     PGresult *result, bool text_format) {
	auto fields = static_cast<idx_t>(PQnfields(result));
	if (fields < column_ids.size()) {
		// only possible for a query that is executed as it is ("TABLE t"), a scan of a table names its columns
		ThrowChanged(context, bind,
		             "The Postgres query returns " + std::to_string(fields) + " columns instead of " +
		                 std::to_string(column_ids.size()) +
		                 ", a table was changed since the query was prepared. Prepare the query again");
	}
	for (idx_t i = 0; i < column_ids.size(); i++) {
		auto column = column_ids[i];
		if (!RequiresCheck(bind, column)) {
			continue;
		}
		if (text_format && bind.types[column].id == LogicalTypeId::VARCHAR) {
			// the text of any value is a string
			continue;
		}
		VerifyColumn(context, bind, column, result, i);
	}
}

void PgColumnCheck::DescribeTable(Context &context, PGConnection &connection, const PgScanBindData &bind,
                                  const std::vector<idx_t> &column_ids) {
	std::vector<idx_t> checked_columns;
	std::string col_names;
	for (auto column : column_ids) {
		if (!RequiresCheck(bind, column)) {
			continue;
		}
		col_names += checked_columns.empty() ? "" : ", ";
		col_names += pgutil::WriteIdentifier(bind.names[column]);
		checked_columns.push_back(column);
	}
	if (checked_columns.empty()) {
		return;
	}
	// without the filters: they can fail with another error when the type of a column has changed
	DescribeQuery(context, connection, bind, checked_columns, "SELECT " + col_names + " FROM " + GetTableName(bind));
}

void PgColumnCheck::DescribeQuery(Context &context, PGConnection &connection, const PgScanBindData &bind,
                                  const std::vector<idx_t> &column_ids, const std::string &query) {
	std::vector<PgDescribeCommand> commands;
	commands.emplace_back(std::string(), query);
	connection.PrepareAndDescribe(&context, commands);
	CheckDescribed(connection, commands[0]);
	VerifyScanResult(context, bind, column_ids, commands[0].describe_result->res, false);
}

//===--------------------------------------------------------------------===//
// Queries that are pushed down
//===--------------------------------------------------------------------===//
void PgColumnCheck::AddColumns(Context &context, PgDatabase &database, const PgTableInfo &info,
                               const std::vector<idx_t> &columns) {
	for (auto &table : tables) {
		if (table.bind.schema_name != info.schema || table.bind.table_name != info.name) {
			continue;
		}
		// the table is used more than once
		for (auto column : columns) {
			if (RequiresCheck(table.bind, column) &&
			    std::find(table.column_ids.begin(), table.column_ids.end(), column) == table.column_ids.end()) {
				table.column_ids.push_back(column);
			}
		}
		return;
	}
	TableColumns table;
	FillTableBindData(context, database, info, table.bind);
	if (!table.bind.check_column_types) {
		return;
	}
	for (auto column : columns) {
		if (RequiresCheck(table.bind, column) &&
		    std::find(table.column_ids.begin(), table.column_ids.end(), column) == table.column_ids.end()) {
			table.column_ids.push_back(column);
		}
	}
	if (!table.column_ids.empty()) {
		tables.push_back(std::move(table));
	}
}

void PgColumnCheck::EnumerateStatements(
    const std::function<void(const std::string &sql, const std::vector<std::pair<idx_t, idx_t>> &columns)> &callback)
    const {
	// a SELECT list in Postgres can have 1664 entries, a table 1600 columns
	static constexpr idx_t MAX_COLUMNS = 1600;
	std::vector<std::pair<idx_t, idx_t>> columns;
	std::string col_names;
	std::string table_names;
	auto flush = [&]() {
		if (!columns.empty()) {
			callback("SELECT " + col_names + " FROM " + table_names, columns);
		}
		columns.clear();
		col_names.clear();
		table_names.clear();
	};
	for (idx_t table_index = 0; table_index < tables.size(); table_index++) {
		auto &table = tables[table_index];
		if (columns.size() + table.column_ids.size() > MAX_COLUMNS) {
			flush();
		}
		// every table is only added once, so no aliases are needed: Postgres names a column in the error when it does
		// not exist any more
		auto table_name = GetTableName(table.bind);
		auto qualifier = tables.size() > 1 ? table_name + "." : std::string();
		table_names += (table_names.empty() ? "" : ", ") + table_name;
		for (auto column : table.column_ids) {
			col_names += (columns.empty() ? "" : ", ") + qualifier + pgutil::WriteIdentifier(table.bind.names[column]);
			columns.emplace_back(table_index, column);
		}
	}
	flush();
}

std::vector<PgDescribeCommand> PgColumnCheck::GetCommands() const {
	std::vector<PgDescribeCommand> commands;
	EnumerateStatements([&](const std::string &sql, const std::vector<std::pair<idx_t, idx_t>> &) {
		// the unnamed statement: it is replaced by the next one and does not have to be closed
		commands.emplace_back(std::string(), sql);
	});
	return commands;
}

void PgColumnCheck::Verify(Context &context, PGConnection &connection,
                           const std::vector<PgDescribeCommand> &commands) const {
	idx_t command_index = 0;
	EnumerateStatements([&](const std::string &, const std::vector<std::pair<idx_t, idx_t>> &columns) {
		auto &command = commands[command_index++];
		CheckDescribed(connection, command);
		for (idx_t i = 0; i < columns.size(); i++) {
			VerifyColumn(context, tables[columns[i].first].bind, columns[i].second, command.describe_result->res, i);
		}
	});
}

void PgColumnCheck::Run(Context &context, PGConnection &connection) const {
	auto commands = GetCommands();
	connection.PrepareAndDescribe(&context, commands);
	Verify(context, connection, commands);
}

//===--------------------------------------------------------------------===//
// Writes
//===--------------------------------------------------------------------===//
PgWriteCheck::PgWriteCheck(Context &context, PgDatabase &database, const PgTableInfo &info,
                           const std::vector<idx_t> &columns, bool text_format) {
	FillTableBindData(context, database, info, bind);
	if (!bind.check_column_types) {
		return;
	}
	for (auto column : columns) {
		// a string is sent as it is with the text formats, Postgres converts it or reports an error
		bool skip = !PgColumnCheck::RequiresCheck(bind, column) ||
		            (text_format && bind.types[column].id == LogicalTypeId::VARCHAR);
		unchecked_columns.push_back(skip ? NO_CHECK : column);
	}
}

bool PgWriteCheck::HasNewColumns(const std::vector<VectorView> &views, idx_t count) {
	for (idx_t c = 0; c < unchecked_columns.size() && c < views.size(); c++) {
		if (unchecked_columns[c] == NO_CHECK) {
			continue;
		}
		for (idx_t r = 0; r < count; r++) {
			if (views[c].IsValid(r)) {
				new_columns.push_back(unchecked_columns[c]);
				unchecked_columns[c] = NO_CHECK;
				break;
			}
		}
	}
	return !new_columns.empty();
}

void PgWriteCheck::Run(Context &context, PGConnection &connection) {
	auto columns = std::move(new_columns);
	new_columns.clear();
	PgColumnCheck::DescribeTable(context, connection, bind, columns);
}

} // namespace postgres_scanner
