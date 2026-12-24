cmake_minimum_required(VERSION 3.5...3.29)

project(PostgresScannerExtension)

# The postgres_scanner extension is written against DuckDB's stable C++ API
# only (tools/cpp/duckdb_cpp.hpp): it includes nothing of the engine. It is
# built twice from the same sources: postgres_scanner_extension, a static
# archive linked into the DuckDB binaries, and
# postgres_scanner_loadable_extension (postgres_scanner.duckdb_extension),
# which routes every engine call through the extension vtable.

set_extension_version_sources(postgres_scanner)

find_package(PostgreSQL REQUIRED)

set(POSTGRES_SCANNER_INCLUDE_DIRS
    ${CMAKE_CURRENT_LIST_DIR}/src/v2/include ${DUCKDB_MODULE_BASE_DIR}/tools/cpp
    ${CMAKE_CURRENT_LIST_DIR}/database-connector/src/include
    ${PostgreSQL_INCLUDE_DIRS})

if(WIN32)
  list(APPEND POSTGRES_SCANNER_INCLUDE_DIRS
       ${CMAKE_CURRENT_LIST_DIR}/vcpkg_ports/libpq/include/port/win32
       ${CMAKE_CURRENT_LIST_DIR}/vcpkg_ports/libpq/include/port/win32_msvc)
endif()

set(POSTGRES_SCANNER_EXTENSION_FILES
    src/v2/pg_binary.cpp
    src/v2/pg_catalog.cpp
    src/v2/pg_column_check.cpp
    src/v2/pg_common.cpp
    src/v2/pg_connection.cpp
    src/v2/pg_ducklake.cpp
    src/v2/pg_extension.cpp
    src/v2/pg_functions.cpp
    src/v2/pg_hstore.cpp
    src/v2/pg_pushdown.cpp
    src/v2/pg_reader.cpp
    src/v2/pg_scan.cpp
    src/v2/pg_types.cpp
    src/v2/pg_writer.cpp)

build_static_extension_capi_unstable(postgres_scanner ""
                                     ${POSTGRES_SCANNER_EXTENSION_FILES})
target_include_directories(postgres_scanner_extension
                           PRIVATE ${POSTGRES_SCANNER_INCLUDE_DIRS})
target_link_libraries(postgres_scanner_extension duckdb_cpp_api
                      PostgreSQL::PostgreSQL)

build_loadable_extension_capi_unstable(postgres_scanner ""
                                       ${POSTGRES_SCANNER_EXTENSION_FILES})
target_link_libraries(postgres_scanner_loadable_extension
                      duckdb_cpp_api_loadable PostgreSQL::PostgreSQL)
target_compile_definitions(postgres_scanner_loadable_extension
                           PRIVATE DUCKDB_CPP_API_LOADABLE)
target_include_directories(postgres_scanner_loadable_extension
                           PRIVATE ${POSTGRES_SCANNER_INCLUDE_DIRS})
# Keeps calls of the extension to libpq inside it when it is loaded into a
# process that has its own libpq (e.g. a Postgres backend)
if(NOT WIN32 AND NOT APPLE)
  target_link_options(postgres_scanner_loadable_extension PRIVATE
                      "-Wl,-Bsymbolic")
endif()
if(WIN32)
  target_link_libraries(postgres_scanner_loadable_extension wsock32 ws2_32
                        wldap32 secur32 crypt32)
endif()

install(
  TARGETS postgres_scanner_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
