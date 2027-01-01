cmake_minimum_required(VERSION 3.16)
project(libsql VERSION 1.0.26.1206 LANGUAGES CXX)

# A build configured without a type gets Release: optimized code, and smaller binaries.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "libsql requires a 64-bit target")
endif()

# The language the library reads. One build reads one dialect.
set(SQL_DIALECT "sqlite" CACHE STRING "The SQL dialect: sqlite, mssql (Transact-SQL, with stored procedures and functions) or postgresql (PostgreSQL, with PL/pgSQL)")
set_property(CACHE SQL_DIALECT PROPERTY STRINGS sqlite mssql postgresql)
# A new dialect: add its name here, its value in src/internal/dialect.hpp, and its definition below.
set(SQL_DIALECTS sqlite mssql postgresql)
if(SQL_DIALECT STREQUAL "postgres" OR SQL_DIALECT STREQUAL "pg")
    set(SQL_DIALECT "postgresql" CACHE STRING "" FORCE)
endif()
if(NOT SQL_DIALECT IN_LIST SQL_DIALECTS)
    message(FATAL_ERROR "SQL_DIALECT must be one of: ${SQL_DIALECTS}")
endif()

option(SQL_WITH_BUFS "sql::BufsWriter binary results (needs libbufs)" ON)
option(SQL_WITH_TLS "wss:// for Database::connect and https for the sql tool (needs OpenSSL; libhttp is built with HTTP_WITH_SSL)" ON)
# Install rules and the exported targets: on when libsql is the project built, off when another project adds it with
# add_subdirectory (its sibling libraries are not installed then, and the export set could not name them).
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    option(SQL_INSTALL "Generate the install rules" ON)
else()
    option(SQL_INSTALL "Generate the install rules" OFF)
endif()
option(SQL_WITH_REMOTE "Remote databases over WebSocket: Database::connect and sql::remote::SqlSocket (needs libhttp and SQL_WITH_BUFS)" ON)
option(SQL_WITH_REPORTS "Reports in the sql tool: designer, runner, report files, PDF/CSV export and the embedded report font (needs SQL_WITH_REMOTE)" ON)
option(SQL_BUILD_TESTS "Build the test suite" ON)
option(SQL_BUILD_EXAMPLES "Build the examples" ON)
option(SQL_BUILD_TOOLS "Build the sql command line tool" ON)
option(SQL_BUILD_BENCHMARKS "Build the benchmarks (see benchmarks/)" OFF)
option(SQL_BUILD_CONFORMANCE "Build the SQLite conformance harness (see tests/conformance/)" OFF)
option(SQL_ENABLE_ASAN "Build with address+undefined sanitizers" OFF)
# Experimental: the binding has not been through the security/robustness review
# the C++ library has. Never part of a product build.
option(SQL_BUILD_C_API "Build libsql_c, the C interface (include/sql/sql_c.h) the C# binding loads" OFF)
option(SQL_BUILD_PYTHON "Build the Python binding (see python/README.md)" OFF)
option(SQL_BUILD_SQLITE3_API "Build libsqlite3: libsql behind the C interface of SQLite (compat/sqlite3/sqlite3.h)" OFF)

# The git submodules in deps/ by default. Their own deps/ stay empty: each gets its directories from here.
set(SQL_NOSQL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/libnosql"
    CACHE PATH "Source directory of libnosql, when it is not already installed")

set(SQL_BUFS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/libbufs" CACHE PATH "Source directory of libbufs")
set(SQL_HTTP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/libhttp" CACHE PATH "Source directory of libhttp, when it is not already part of the build")
set(SQL_RPC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/librpc" CACHE PATH "Source directory of librpc, when it is not already part of the build")
set(SQL_LIBCORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/libcore" CACHE PATH "Source directory of libcore")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Link-time optimization for optimized builds: libsql calls into libnosql's
# cursor on every row, and only LTO can inline across the two libraries.
option(SQL_LTO "Link-time optimization in Release/RelWithDebInfo builds" OFF)
if(SQL_LTO AND NOT SQL_ENABLE_ASAN)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT sql_ipo_ok OUTPUT sql_ipo_msg LANGUAGES CXX)
    if(sql_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
    else()
        message(STATUS "libsql: LTO not supported here: ${sql_ipo_msg}")
    endif()
endif()

# Profile-guided optimization (GCC/Clang). Build with GENERATE, run a
# representative workload (tools/pgo-build.sh runs the benchmarks), then
# rebuild the same tree with USE. Applies to libnosql as well.
set(SQL_PGO "" CACHE STRING "Profile-guided optimization: empty, GENERATE or USE")
set_property(CACHE SQL_PGO PROPERTY STRINGS "" GENERATE USE)
set(SQL_PGO_DIR "${CMAKE_BINARY_DIR}/pgo-data" CACHE PATH "Where PGO profiles are written and read")
if(SQL_PGO STREQUAL "GENERATE")
    add_compile_options(-fprofile-generate=${SQL_PGO_DIR} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${SQL_PGO_DIR})
elseif(SQL_PGO STREQUAL "USE")
    add_compile_options(-fprofile-use=${SQL_PGO_DIR} -fprofile-partial-training -Wno-missing-profile)
    add_link_options(-fprofile-use=${SQL_PGO_DIR})
elseif(NOT SQL_PGO STREQUAL "")
    message(FATAL_ERROR "SQL_PGO must be empty, GENERATE or USE")
endif()

# An extension module is a shared object, so everything linked into it --
# libnosql included, which is added below -- has to be position independent.
if(SQL_BUILD_PYTHON OR SQL_BUILD_C_API OR SQL_BUILD_SQLITE3_API)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

# --- shared utilities (libcore) -------------------------------------------
# Configure libcore once before libnosql/libbufs/libhttp/librpc so every
# sibling sees consistent options (such as CORE_NET_IO_URING).
if(NOT TARGET core::base)
    if(NOT EXISTS "${SQL_LIBCORE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "libcore not found. Run git submodule update --init, or set SQL_LIBCORE_DIR.")
    endif()
    set(CORE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    if(SQL_INSTALL)
        set(CORE_INSTALL ON CACHE BOOL "Install libcore with libsql" FORCE)
    endif()
    if(DEFINED HTTP_WITH_IO_URING)
        set(CORE_NET_IO_URING ${HTTP_WITH_IO_URING} CACHE BOOL "" FORCE)
    endif()
    add_subdirectory("${SQL_LIBCORE_DIR}" libcore)
endif()

# --- the storage engine ---------------------------------------------------
# Prefer an installed libnosql; fall back to SQL_NOSQL_DIR. Its own
# tests and samples stay out of this build either way.
if(NOT TARGET nosql::nosql)
    find_package(nosql QUIET)
endif()
if(NOT TARGET nosql::nosql)
    if(NOT EXISTS "${SQL_NOSQL_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "libnosql not found. Install it, run git submodule update --init, or set SQL_NOSQL_DIR.")
    endif()
    set(NOSQL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(NOSQL_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(NOSQL_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(NOSQL_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(NOSQL_LIBCORE_DIR "${SQL_LIBCORE_DIR}" CACHE PATH "" FORCE)
    # The export set of libsql's install names nosql: libnosql added here has to install and export itself.
    if(SQL_INSTALL)
        set(NOSQL_INSTALL ON CACHE BOOL "" FORCE)
    endif()
    # libsql itself needs only the core store. The blob archive is compiled in
    # for the tests and the Python binding, which exercise it; the message
    # queue and replication are never needed. Set them explicitly to override.
    if(SQL_BUILD_TESTS OR SQL_BUILD_PYTHON)
        set(NOSQL_WITH_BLOB ON CACHE BOOL "Build libnosql's BlobStorage")
    else()
        set(NOSQL_WITH_BLOB OFF CACHE BOOL "Build libnosql's BlobStorage")
    endif()
    set(NOSQL_WITH_MQ OFF CACHE BOOL "Build libnosql's message queue")
    set(NOSQL_WITH_REPLICATION OFF CACHE BOOL "Build libnosql's replication")
    add_subdirectory("${SQL_NOSQL_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/nosql")
endif()

# --- binary results -------------------------------------------------------
# libbufs is header-only plus the bufsc schema compiler, built from
# SQL_BUFS_DIR. Its tests and benchmarks stay out of this build.
if(SQL_WITH_BUFS AND NOT TARGET bufs::bufs)
    if(NOT EXISTS "${SQL_BUFS_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "libbufs not found. Run git submodule update --init, set SQL_BUFS_DIR, or set SQL_WITH_BUFS=OFF.")
    endif()
    set(BUFS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BUFS_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(BUFS_LIBCORE_DIR "${SQL_LIBCORE_DIR}" CACHE PATH "" FORCE)
    add_subdirectory("${SQL_BUFS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/bufs")
endif()

# --- remote databases -----------------------------------------------------
# libhttp (WebSocket server routes and client) from SQL_HTTP_DIR; the sql tool's web interface
# shares it. Its tests, examples and benchmarks stay out of this build.
if(SQL_WITH_REMOTE AND NOT SQL_WITH_BUFS)
    message(FATAL_ERROR "SQL_WITH_REMOTE needs SQL_WITH_BUFS (results travel as libbufs messages)")
endif()
if((SQL_WITH_REMOTE OR SQL_BUILD_TOOLS) AND NOT TARGET http)
    if(EXISTS "${SQL_HTTP_DIR}/CMakeLists.txt")
        set(HTTP_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(HTTP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(HTTP_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
        set(HTTP_LIBCORE_DIR "${SQL_LIBCORE_DIR}" CACHE PATH "" FORCE)
        if(SQL_WITH_REMOTE)
            set(HTTP_WITH_SYNC_WS_CLIENT ON CACHE BOOL "" FORCE)
        endif()
        if(SQL_WITH_TLS)
            find_package(OpenSSL 1.1.1 QUIET)
            if(OpenSSL_FOUND)
                set(HTTP_WITH_SSL ON CACHE BOOL "" FORCE)
            else()
                message(STATUS "OpenSSL not found: wss:// is unavailable (libhttp is built without TLS)")
            endif()
        endif()
        add_subdirectory("${SQL_HTTP_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/libhttp")
    elseif(SQL_WITH_REMOTE)
        message(FATAL_ERROR "libhttp not found. Run git submodule update --init, set SQL_HTTP_DIR, or set SQL_WITH_REMOTE=OFF.")
    endif()
endif()

# librpc carries the remote protocol (WebSocket and local sockets); rpcc, its protocol compiler, writes the service
# stubs from include/sql/wire/remote.bufs.
if(SQL_WITH_REMOTE AND NOT TARGET rpc)
    if(NOT EXISTS "${SQL_RPC_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "librpc not found. Run git submodule update --init, set SQL_RPC_DIR, or set SQL_WITH_REMOTE=OFF.")
    endif()
    set(RPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(RPC_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(RPC_BUFS_DIR "${SQL_BUFS_DIR}" CACHE PATH "" FORCE)
    set(RPC_HTTP_DIR "${SQL_HTTP_DIR}" CACHE PATH "" FORCE)
    set(RPC_LIBCORE_DIR "${SQL_LIBCORE_DIR}" CACHE PATH "" FORCE)
    add_subdirectory("${SQL_RPC_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/librpc")
endif()

add_library(sql
    src/value.cpp
    src/database.cpp
    src/json.cpp
    src/internal/access.cpp
    src/internal/catalog.cpp
    src/internal/collation.cpp
    src/internal/cnumeric.cpp
    src/internal/ddl.cpp
    src/internal/dml.cpp
    src/internal/encoding.cpp
    src/internal/eval.cpp
    src/internal/explain.cpp
    src/internal/func.cpp
    src/internal/func_aggregate.cpp
    src/internal/func_core.cpp
    src/internal/func_date.cpp
    src/internal/func_json.cpp
    src/internal/func_printf.cpp
    src/internal/func_tsql.cpp
    src/internal/func_pg.cpp
    src/internal/func_user.cpp
    src/internal/lexer.cpp
    src/internal/parser.cpp
    src/internal/plan_select.cpp
    src/internal/pragma.cpp
    src/internal/pragma_storage.cpp
    src/internal/run_select.cpp
    src/internal/schema.cpp
    src/internal/statement.cpp
    src/internal/types.cpp
)
add_library(sql::sql ALIAS sql)
target_link_libraries(sql PUBLIC $<BUILD_INTERFACE:core::mem> $<BUILD_INTERFACE:core::json> $<BUILD_INTERFACE:core::base> $<BUILD_INTERFACE:core::hash>)

target_include_directories(sql
    PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_features(sql PUBLIC cxx_std_17)
if(NOT SQL_DIALECT STREQUAL "sqlite")
    string(TOUPPER "${SQL_DIALECT}" SQL_DIALECT_UPPER)
    target_compile_definitions(sql PUBLIC SQL_DIALECT_${SQL_DIALECT_UPPER}=1)
endif()
target_link_libraries(sql PUBLIC nosql::nosql)

if(SQL_WITH_BUFS)
    target_sources(sql PRIVATE src/bufs.cpp)
    bufs_generate(sql SCHEMAS include/sql/wire/resultset.bufs
                  OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen/sql/wire)
    target_include_directories(sql PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/gen>)
    # bufs_generate links libbufs PRIVATE, and a static library re-exports that as LINK_ONLY, which an
    # install export would have to resolve. Readers of the generated header need libbufs PUBLIC
    # anyway. It has no install rules yet, so it is a build-tree dependency: an installed libsql
    # expects libbufs on the include path.
    set_property(TARGET sql PROPERTY INTERFACE_LINK_LIBRARIES
        nosql::nosql
        $<BUILD_INTERFACE:core::mem>
        $<BUILD_INTERFACE:core::json>
        $<BUILD_INTERFACE:core::base>
        $<BUILD_INTERFACE:core::hash>
        $<BUILD_INTERFACE:bufs::bufs>)
    target_compile_definitions(sql PUBLIC SQL_WITH_BUFS=1)
endif()

if(SQL_WITH_REMOTE)
    target_sources(sql PRIVATE src/remote/sql_socket.cpp src/remote/client.cpp)
    rpc_generate(sql SCHEMAS ${CMAKE_CURRENT_SOURCE_DIR}/include/sql/wire/remote.bufs
                 INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/include/sql/wire
                 OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen/sql/wire NO_LINK)
    set_property(TARGET sql APPEND PROPERTY LINK_LIBRARIES rpc)
    set_property(TARGET sql APPEND PROPERTY INTERFACE_LINK_LIBRARIES $<BUILD_INTERFACE:rpc>)
    # Like libbufs, libhttp is a build-tree dependency: the plain LINK_LIBRARIES property builds sql itself against
    # it without putting it into the install export (a PRIVATE link of a static library would).
    set_property(TARGET sql APPEND PROPERTY LINK_LIBRARIES http)
    set_property(TARGET sql APPEND PROPERTY INTERFACE_LINK_LIBRARIES $<BUILD_INTERFACE:http>)
    target_compile_definitions(sql PUBLIC SQL_WITH_REMOTE=1)
else()
    target_sources(sql PRIVATE src/remote/client_stub.cpp)
endif()

if(MSVC)
    # C4324: alignas padding is intended (cache lines).
    target_compile_options(sql PRIVATE /W4 /permissive- /Zc:__cplusplus /wd4324)
    target_compile_options(sql INTERFACE /wd4324)  # sql.hpp's aligned Values reaches the code that includes it
    target_compile_definitions(sql PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(sql PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

if(SQL_ENABLE_ASAN AND NOT MSVC)
    target_compile_options(sql PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(sql PUBLIC -fsanitize=address,undefined)
endif()

set_target_properties(sql PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    OUTPUT_NAME sql
)

# The TDS server (include/sql/tds/server.hpp): SQL Server's clients reach a database of the Transact-SQL dialect.
# Its connections run on libnet's loop and its requests on libsched's pool.
if(SQL_DIALECT STREQUAL "mssql")
    if(NOT TARGET core::net)
        message(FATAL_ERROR "the TDS server needs libnet of libcore (core::net)")
    endif()
    add_library(sql_tds STATIC src/tds/protocol.cpp src/tds/server.cpp)
    add_library(sql::tds ALIAS sql_tds)
    target_include_directories(sql_tds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(sql_tds PUBLIC sql PRIVATE core::net core::sched core::base)
    # Encryption with libhttp's TLS context, on OpenSSL.
    if(TARGET http AND HTTP_WITH_SSL AND NOT HTTP_TLS_SCHANNEL)
        target_link_libraries(sql_tds PRIVATE http)
        target_compile_definitions(sql_tds PRIVATE SQL_TDS_TLS=1)
    endif()
    if(MSVC)
        target_compile_options(sql_tds PRIVATE /W4 /permissive- /Zc:__cplusplus)
        target_compile_definitions(sql_tds PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    else()
        target_compile_options(sql_tds PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    endif()
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(SQL_BUILD_C_API)
    add_library(sql_c SHARED src/c_api.cpp)
    target_link_libraries(sql_c PRIVATE sql)
    set_target_properties(sql_c PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    if(SQL_INSTALL)
        install(TARGETS sql_c LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
endif()

# libsql in place of SQLite: a program includes compat/sqlite3/sqlite3.h and links this libsqlite3. It is built and
# installed in a directory of its own, so that it never replaces the system's SQLite by accident.
if(SQL_BUILD_SQLITE3_API)
    add_library(sql_sqlite3 SHARED src/sqlite3_api.cpp)
    target_link_libraries(sql_sqlite3 PRIVATE sql)
    target_include_directories(sql_sqlite3 PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/compat/sqlite3>)
    # The backup sets AUTOINCREMENT counters through the catalog (src/internal).
    target_include_directories(sql_sqlite3 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(sql_sqlite3 PRIVATE LIBSQL_SQLITE3_BUILD)
    set_target_properties(sql_sqlite3 PROPERTIES
        OUTPUT_NAME sqlite3
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/sqlite3
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/sqlite3
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/sqlite3
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    if(SQL_INSTALL)
        install(TARGETS sql_sqlite3
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/libsql-sqlite3
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/libsql-sqlite3
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        install(FILES compat/sqlite3/sqlite3.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libsql-sqlite3)
    endif()
endif()

if(SQL_INSTALL)
    install(TARGETS sql EXPORT sql-targets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY include/sql DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if(SQL_WITH_BUFS)
        install(DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/gen/sql/wire
                DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/sql FILES_MATCHING PATTERN "*.hpp")
    endif()
    install(EXPORT sql-targets NAMESPACE sql:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sql)

    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/sqlConfigVersion.cmake"
        VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/sqlConfig.cmake"
        "include(CMakeFindDependencyMacro)\n"
        "find_dependency(nosql)\n"
        "include(\"\${CMAKE_CURRENT_LIST_DIR}/sql-targets.cmake\")\n")
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/sqlConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/sqlConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sql)
endif()

# The deepest statements that libsql accepts need the 8 MB of stack that Linux gives a thread; Windows gives 1 MB unless
# the executable asks. (A program that embeds libsql has to ask too.)
if(MSVC)
    add_link_options(/STACK:8388608)
endif()

if(SQL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(SQL_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
if(SQL_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
# Before the benchmarks: bench_vs_sqlite links the conformance oracle.
if(SQL_BUILD_CONFORMANCE)
    enable_testing()
    add_subdirectory(tests/conformance)
endif()
if(SQL_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
# After the conformance harness: the test also runs against its SQLite.
if(SQL_BUILD_SQLITE3_API AND SQL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/sqlite3_api)
endif()
if(SQL_BUILD_PYTHON)
    add_subdirectory(python)
endif()
if(SQL_BUILD_C_API AND SQL_BUILD_TESTS)
    find_program(SQL_DOTNET dotnet HINTS $ENV{DOTNET_ROOT} $ENV{HOME}/.dotnet)
    if(SQL_DOTNET)
        # The remote half of the tests needs the sql tool to serve a database.
        set(served_by "")
        if(TARGET sql_cli)
            set(served_by $<TARGET_FILE:sql_cli>)
        endif()
        add_test(NAME csharp_binding
                 COMMAND ${SQL_DOTNET} run --project ${CMAKE_CURRENT_SOURCE_DIR}/bindings/csharp/LibSql.Tests --
                         ${CMAKE_CURRENT_BINARY_DIR}/csharp_work ${served_by})
        set_tests_properties(csharp_binding PROPERTIES TIMEOUT 300
            ENVIRONMENT "SQL_LIBRARY=$<TARGET_FILE:sql_c>;DOTNET_CLI_TELEMETRY_OPTOUT=1;DOTNET_NOLOGO=1;DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1")
    else()
        message(STATUS "libsql: C# tests skipped (dotnet not found)")
    endif()
endif()

# Windows with OpenSSL: its DLLs are not on the PATH of a program that a shell or ctest starts. Each program and DLL
# of the build gets them in its own directory, and an install puts them next to the sql tool.
if(WIN32 AND TARGET http AND HTTP_WITH_SSL AND NOT HTTP_TLS_SCHANNEL)
    get_filename_component(sql_openssl_bin "${OPENSSL_INCLUDE_DIR}/../bin" ABSOLUTE)
    file(GLOB sql_openssl_dlls "${sql_openssl_bin}/libssl*.dll" "${sql_openssl_bin}/libcrypto*.dll")
    if(sql_openssl_dlls)
        set(sql_openssl_copies "")
        function(sql_copy_openssl_dlls dir)
            get_property(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
            foreach(t IN LISTS targets)
                get_target_property(type ${t} TYPE)
                if(type MATCHES "^(EXECUTABLE|SHARED_LIBRARY|MODULE_LIBRARY)$")
                    list(APPEND sql_openssl_copies
                         COMMAND ${CMAKE_COMMAND} -E copy_if_different ${sql_openssl_dlls} $<TARGET_FILE_DIR:${t}>)
                endif()
            endforeach()
            get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
            foreach(d IN LISTS subdirs)
                sql_copy_openssl_dlls("${d}")
            endforeach()
            set(sql_openssl_copies "${sql_openssl_copies}" PARENT_SCOPE)
        endfunction()
        sql_copy_openssl_dlls("${CMAKE_CURRENT_SOURCE_DIR}")
        add_custom_target(sql_openssl_dlls ALL ${sql_openssl_copies} VERBATIM)
        if(TARGET sql_cli)
            install(FILES ${sql_openssl_dlls} DESTINATION ${CMAKE_INSTALL_BINDIR})
        endif()
    else()
        message(WARNING "libsql: the OpenSSL DLLs are not in ${sql_openssl_bin}: copy them next to the programs")
    endif()
endif()
