//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_column_check.hpp
//
// Checks that the columns a query reads or writes still have the types it was
// bound with: a table can be changed in Postgres after it was cached.
//===----------------------------------------------------------------------===//

#pragma once

#include "pg_scan.hpp"

namespace postgres_scanner {

//! Checks that the columns that a query reads still have the types that the query was bound with. A table can be
//! changed after it was loaded into the catalog: the values are read (and pushed down queries are written) for the
//! types in the catalog, a BIGINT column that has become a DOUBLE PRECISION one gives wrong values without an error.
//!
//! * plain queries: the result has the types of its columns, they are compared before the first row is read
//! * binary COPY: the data has no types, the query is described first. This locks the table (ACCESS SHARE) until the
//!   end of the transaction, the types cannot change before the COPY
//! * queries that are pushed down: the used columns of the tables are described together with the query itself, the
//!   types of its result do not tell the types of the columns it is computed from
//! * writes: see PgWriteCheck
class PgColumnCheck {
public:
	//! The key in the extra info of the error when a column can have another type than the cached one
	static constexpr const char *COLUMN_TYPE_CHANGED = "postgres_column_type_changed";

	//! Whether the check is enabled (pg_check_column_types)
	static bool IsEnabled(Context &context);
	//! Whether the column can be read incorrectly when its type has changed
	static bool RequiresCheck(const PgScanBindData &bind, idx_t column);

	//! Compares the types of the columns of the result (or of the description) of a scan query
	static void VerifyScanResult(Context &context, const PgScanBindData &bind, const std::vector<idx_t> &column_ids,
	                             PGresult *result, bool text_format);
	//! Describes the columns that a binary COPY is going to read from a table and compares their types. Nothing is
	//! sent when none of them requires the check
	static void DescribeTable(Context &context, PGConnection &connection, const PgScanBindData &bind,
	                          const std::vector<idx_t> &column_ids);
	//! Describes a query (without a table) that a binary COPY is going to run and compares the types of its result
	static void DescribeQuery(Context &context, PGConnection &connection, const PgScanBindData &bind,
	                          const std::vector<idx_t> &column_ids, const std::string &query);

public:
	//! The columns of the tables that a query that is pushed down reads or writes
	void AddColumns(Context &context, PgDatabase &database, const PgTableInfo &info, const std::vector<idx_t> &columns);

	bool Empty() const {
		return tables.empty();
	}
	//! The statements to describe
	std::vector<PgDescribeCommand> GetCommands() const;
	//! Compares the types with the descriptions, "commands" starts with the ones from GetCommands
	void Verify(Context &context, PGConnection &connection, const std::vector<PgDescribeCommand> &commands) const;
	//! Describes and compares
	void Run(Context &context, PGConnection &connection) const;

private:
	struct TableColumns {
		PgScanBindData bind;
		std::vector<idx_t> column_ids;
	};

	//! Calls the callback for each statement with the columns it describes: (index in tables, column id)
	void EnumerateStatements(
	    const std::function<void(const std::string &sql, const std::vector<std::pair<idx_t, idx_t>> &columns)>
	        &callback) const;

private:
	std::vector<TableColumns> tables;
};

//! Checks the types of the columns that an INSERT or UPDATE sends values for: DuckDB has converted the values to the
//! types in the catalog. A binary COPY stores the bytes of a BIGINT as a DOUBLE PRECISION, with the text formats the
//! value 1.7 was already rounded to 2.
//! A column is checked before its first value is sent. NULLs have no type: a column that only gets NULLs is never
//! checked. DELETE does not need the check.
class PgWriteCheck {
public:
	//! "columns" are the columns of the table that the columns of the written chunks belong to
	PgWriteCheck(Context &context, PgDatabase &database, const PgTableInfo &info, const std::vector<idx_t> &columns,
	             bool text_format);

	//! Whether the chunk has the first non-NULL values of a column: Run has to be called before it is sent
	bool HasNewColumns(const std::vector<VectorView> &views, idx_t count);
	//! Describes these columns and compares their types - the connection must not be in a COPY
	void Run(Context &context, PGConnection &connection);

private:
	PgScanBindData bind;
	//! The columns of the chunks that were not checked yet, INVALID_INDEX for the ones that do not require a check
	std::vector<idx_t> unchecked_columns;
	std::vector<idx_t> new_columns;
};

} // namespace postgres_scanner
