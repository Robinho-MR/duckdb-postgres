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
	//! postgres_query / postgres_execute
	bool use_transaction = true;
	bool command_only = false;
	bool clear_catalog_cache = false;
	std::vector<std::string> preliminary_queries;
	std::vector<std::optional<std::string>> params;

	//! Sets the pages of a table, which decide whether it is read in ctid ranges
	void SetTablePages(Context &context, const PgDatabase &database, int64_t approx_num_pages, bool parallel);
};

//! The scan function of the tables of the attached databases, and of postgres_query
void PostgresScanInitGlobal(TableFunction::InitGlobalInput &input);
void PostgresScanInitLocal(TableFunction::InitLocalInput &input);
void PostgresScanExec(TableFunction::ExecInput &input);
void PostgresScanProgress(TableFunction::ProgressInput &input);
void PostgresScanPartitionData(TableFunction::PartitionDataInput &input);
void PostgresScanFilterPushdown(TableFunction::FilterPushdownInput &input);

void RegisterPostgresFunctions(Extension &extension, Factory &factory);

} // namespace postgres_scanner
