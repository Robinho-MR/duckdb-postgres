//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_scan.hpp
//
// Reads the rows of a Postgres table or query: the scan of the tables of an
// attached database, and postgres_query / postgres_execute.
//===----------------------------------------------------------------------===//

#pragma once

#include "pg_catalog.hpp"
#include "pg_reader.hpp"

namespace postgres_scanner {

constexpr idx_t POSTGRES_TID_MAX = 4294967295ULL;
constexpr idx_t DEFAULT_PAGES_PER_TASK = 1000;

struct PgScanBindData {
	std::string database_name;
	//! A table, or (when empty) the query in sql
	std::string schema_name;
	std::string table_name;
	std::string sql;
	//! The Postgres names and the types of the columns
	std::vector<std::string> names;
	std::vector<PgType> types;
	//! The Postgres type of each column of a table
	std::vector<std::string> pg_type_names;
	//! The types of the columns within Postgres when the table was loaded, or when the query was described
	std::vector<PgColumnType> column_types;
	//! Check that the types of the columns have not changed since the table was loaded / the query was bound, see
	//! pg_column_check.hpp
	bool check_column_types = false;
	bool redshift = false;
	//! postgres_query: the transaction that has described the query (PgTransaction::GetSerial). The tables of the
	//! query stay locked until its end, only a prepared statement can find other types: it is executed in later ones
	uint64_t bind_transaction = 0;
	//! The index of the tableoid virtual column, when the table has one
	bool has_table_oid = false;
	idx_t pages_approx = 0;
	idx_t pages_per_task = DEFAULT_PAGES_PER_TASK;
	idx_t max_threads = 1;
	bool use_text_protocol = false;
	PgQueryMode query_mode = PgQueryMode::AUTO;
	PgTypeConfig type_config;
	//! The conditions of the filters pushed into the query
	std::vector<std::string> conditions;
	//! The accepted filters as EXPLAIN shows them, and the DuckDB names of the columns
	std::vector<std::string> display_filters;
	std::vector<std::string> display_names;
	//! postgres_query / postgres_execute
	bool use_transaction = true;
	//! The connection pinned with postgres_pin_connection the query runs on, 0 for none
	uint64_t pinned_connection_id = 0;
	bool command_only = false;
	bool clear_catalog_cache = false;
	std::vector<std::string> preliminary_queries;
	PgQueryParams params;
	//! The statement postgres_query prepared in bind, shared by the executions of a prepared DuckDB statement
	std::shared_ptr<PgPreparedStatement> prepared_statement;

	//! Sets the pages of a table, which decide whether it is read in ctid ranges
	void SetTablePages(Context &context, const PgDatabase &database, int64_t approx_num_pages, bool parallel);
};

//! The bind data of a scan of a table: its columns, their types and the settings of the context
void FillTableBindData(Context &context, PgDatabase &database, const PgTableInfo &info, PgScanBindData &bind);

//! The scan function of the tables of the attached databases, and of postgres_query
void PostgresScanInitGlobal(TableFunction::InitGlobalInput &input);
void PostgresScanInitLocal(TableFunction::InitLocalInput &input);
void PostgresScanExec(TableFunction::ExecInput &input);
void PostgresScanProgress(TableFunction::ProgressInput &input);
void PostgresScanPartitionData(TableFunction::PartitionDataInput &input);
void PostgresScanFilterPushdown(TableFunction::FilterPushdownInput &input);

void RegisterPostgresFunctions(Extension &extension, Factory &factory);
void RegisterPostgresBinaryFunctions(Extension &extension, Factory &factory);
//! postgres_hstore_get and postgres_hstore_to_json
void RegisterPostgresHstoreFunctions(Extension &extension, Factory &factory);
//! The SQL writers DuckLake calls to prune data files with stats kept in Postgres
void RegisterPostgresDucklakeFunctions(Extension &extension, Factory &factory);

//! Takes a pinned connection out of the pool of the database, for the duration of one call
PgPooledConnection UnpinConnection(PgDatabase &database, uint64_t connection_id);

} // namespace postgres_scanner
