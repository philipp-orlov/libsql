/* Copyright (c) 2026 Philipp Orlov
 * SPDX-License-Identifier: Apache-2.0
 *
 * libsql behind the C interface of SQLite.
 *
 * A program written for SQLite compiles with this header in place of SQLite's sqlite3.h and links
 * with libsql's libsqlite3 in place of SQLite's. The functions declared here have SQLite's names,
 * arguments, result codes and lifetimes. A function of SQLite that is not declared here is not
 * supported: the program fails to compile or link, it does not misbehave at run time.
 * README.md, "In place of SQLite", lists the differences.
 */
#ifndef LIBSQL_SQLITE3_H
#define LIBSQL_SQLITE3_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SQLITE_API
#if defined(_WIN32)
#if defined(LIBSQL_SQLITE3_BUILD)
#define SQLITE_API __declspec(dllexport)
#elif defined(LIBSQL_SQLITE3_STATIC)
#define SQLITE_API
#else
#define SQLITE_API __declspec(dllimport)
#endif
#else
#define SQLITE_API __attribute__((visibility("default")))
#endif
#endif

/* The SQLite release whose language and results libsql follows. */
#define SQLITE_VERSION "3.45.1"
#define SQLITE_VERSION_NUMBER 3045001
#define SQLITE_SOURCE_ID "libsql"
/* Defined by this header only: a program can tell libsql from SQLite at compile time. */
#define LIBSQL_SQLITE3 1

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
typedef struct sqlite3_value sqlite3_value;
typedef int64_t sqlite3_int64;
typedef uint64_t sqlite3_uint64;
typedef sqlite3_int64 sqlite_int64;
typedef sqlite3_uint64 sqlite_uint64;
typedef int (*sqlite3_callback)(void*, int, char**, char**);
typedef void (*sqlite3_destructor_type)(void*);

#define SQLITE_STATIC ((sqlite3_destructor_type)0)
#define SQLITE_TRANSIENT ((sqlite3_destructor_type)-1)

/* Result codes. */
#define SQLITE_OK 0
#define SQLITE_ERROR 1
#define SQLITE_INTERNAL 2
#define SQLITE_PERM 3
#define SQLITE_ABORT 4
#define SQLITE_BUSY 5
#define SQLITE_LOCKED 6
#define SQLITE_NOMEM 7
#define SQLITE_READONLY 8
#define SQLITE_INTERRUPT 9
#define SQLITE_IOERR 10
#define SQLITE_CORRUPT 11
#define SQLITE_NOTFOUND 12
#define SQLITE_FULL 13
#define SQLITE_CANTOPEN 14
#define SQLITE_PROTOCOL 15
#define SQLITE_EMPTY 16
#define SQLITE_SCHEMA 17
#define SQLITE_TOOBIG 18
#define SQLITE_CONSTRAINT 19
#define SQLITE_MISMATCH 20
#define SQLITE_MISUSE 21
#define SQLITE_NOLFS 22
#define SQLITE_AUTH 23
#define SQLITE_FORMAT 24
#define SQLITE_RANGE 25
#define SQLITE_NOTADB 26
#define SQLITE_NOTICE 27
#define SQLITE_WARNING 28
#define SQLITE_ROW 100
#define SQLITE_DONE 101

/* Extended result codes that libsql reports. */
#define SQLITE_CONSTRAINT_CHECK (SQLITE_CONSTRAINT | (1 << 8))
#define SQLITE_CONSTRAINT_FOREIGNKEY (SQLITE_CONSTRAINT | (3 << 8))
#define SQLITE_CONSTRAINT_NOTNULL (SQLITE_CONSTRAINT | (5 << 8))
#define SQLITE_CONSTRAINT_PRIMARYKEY (SQLITE_CONSTRAINT | (6 << 8))
#define SQLITE_CONSTRAINT_TRIGGER (SQLITE_CONSTRAINT | (7 << 8))
#define SQLITE_CONSTRAINT_UNIQUE (SQLITE_CONSTRAINT | (8 << 8))
#define SQLITE_CONSTRAINT_DATATYPE (SQLITE_CONSTRAINT | (12 << 8))

/* Flags of sqlite3_open_v2. The others of SQLite are accepted and have no effect. */
#define SQLITE_OPEN_READONLY 0x00000001
#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_OPEN_CREATE 0x00000004
#define SQLITE_OPEN_URI 0x00000040
#define SQLITE_OPEN_MEMORY 0x00000080
#define SQLITE_OPEN_NOMUTEX 0x00008000
#define SQLITE_OPEN_FULLMUTEX 0x00010000
#define SQLITE_OPEN_SHAREDCACHE 0x00020000
#define SQLITE_OPEN_PRIVATECACHE 0x00040000
#define SQLITE_OPEN_NOFOLLOW 0x01000000
#define SQLITE_OPEN_EXRESCODE 0x02000000

/* Storage classes. A DATETIME value of libsql reads as SQLITE_TEXT. */
#define SQLITE_INTEGER 1
#define SQLITE_FLOAT 2
#define SQLITE_TEXT 3
#define SQLITE3_TEXT 3
#define SQLITE_BLOB 4
#define SQLITE_NULL 5

#define SQLITE_UTF8 1

#define SQLITE_PREPARE_PERSISTENT 0x01
#define SQLITE_PREPARE_NORMALIZE 0x02
#define SQLITE_PREPARE_NO_VTAB 0x04

#define SQLITE_CONFIG_SINGLETHREAD 1
#define SQLITE_CONFIG_MULTITHREAD 2
#define SQLITE_CONFIG_SERIALIZED 3

#define SQLITE_CHECKPOINT_PASSIVE 0
#define SQLITE_CHECKPOINT_FULL 1
#define SQLITE_CHECKPOINT_RESTART 2
#define SQLITE_CHECKPOINT_TRUNCATE 3

/* The library. */
SQLITE_API const char* sqlite3_libversion(void);
SQLITE_API int sqlite3_libversion_number(void);
SQLITE_API const char* sqlite3_sourceid(void);
SQLITE_API int sqlite3_threadsafe(void);
SQLITE_API int sqlite3_initialize(void);
SQLITE_API int sqlite3_shutdown(void);
SQLITE_API int sqlite3_config(int op, ...);
SQLITE_API int sqlite3_complete(const char* sql);
SQLITE_API int sqlite3_sleep(int ms);
SQLITE_API int sqlite3_enable_shared_cache(int on);

/* Connections. */
SQLITE_API int sqlite3_open(const char* filename, sqlite3** db);
SQLITE_API int sqlite3_open_v2(const char* filename, sqlite3** db, int flags, const char* vfs);
SQLITE_API int sqlite3_close(sqlite3* db);
SQLITE_API int sqlite3_close_v2(sqlite3* db);
SQLITE_API int sqlite3_exec(sqlite3* db, const char* sql, sqlite3_callback callback, void* arg, char** errmsg);
SQLITE_API int sqlite3_get_table(sqlite3* db, const char* sql, char*** result, int* rows, int* columns,
                                 char** errmsg);
SQLITE_API void sqlite3_free_table(char** result);
SQLITE_API int sqlite3_errcode(sqlite3* db);
SQLITE_API int sqlite3_extended_errcode(sqlite3* db);
SQLITE_API const char* sqlite3_errmsg(sqlite3* db);
SQLITE_API const char* sqlite3_errstr(int code);
SQLITE_API int sqlite3_extended_result_codes(sqlite3* db, int on);
SQLITE_API int sqlite3_changes(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_changes64(sqlite3* db);
SQLITE_API int sqlite3_total_changes(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_total_changes64(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_last_insert_rowid(sqlite3* db);
SQLITE_API int sqlite3_get_autocommit(sqlite3* db);
SQLITE_API void sqlite3_interrupt(sqlite3* db);
SQLITE_API int sqlite3_busy_timeout(sqlite3* db, int ms);
SQLITE_API const char* sqlite3_db_filename(sqlite3* db, const char* name);
SQLITE_API int sqlite3_db_readonly(sqlite3* db, const char* name);
SQLITE_API sqlite3_stmt* sqlite3_next_stmt(sqlite3* db, sqlite3_stmt* stmt);
/* libsql has no write-ahead log: there is nothing to checkpoint, and these succeed at once. */
SQLITE_API int sqlite3_wal_checkpoint(sqlite3* db, const char* name);
SQLITE_API int sqlite3_wal_checkpoint_v2(sqlite3* db, const char* name, int mode, int* log_frames,
                                         int* checkpointed_frames);
SQLITE_API int sqlite3_wal_autocheckpoint(sqlite3* db, int frames);

/* Statements. */
SQLITE_API int sqlite3_prepare(sqlite3* db, const char* sql, int bytes, sqlite3_stmt** stmt, const char** tail);
SQLITE_API int sqlite3_prepare_v2(sqlite3* db, const char* sql, int bytes, sqlite3_stmt** stmt, const char** tail);
SQLITE_API int sqlite3_prepare_v3(sqlite3* db, const char* sql, int bytes, unsigned int flags, sqlite3_stmt** stmt,
                                  const char** tail);
SQLITE_API int sqlite3_step(sqlite3_stmt* stmt);
SQLITE_API int sqlite3_reset(sqlite3_stmt* stmt);
SQLITE_API int sqlite3_finalize(sqlite3_stmt* stmt);
SQLITE_API int sqlite3_clear_bindings(sqlite3_stmt* stmt);
SQLITE_API const char* sqlite3_sql(sqlite3_stmt* stmt);
SQLITE_API sqlite3* sqlite3_db_handle(sqlite3_stmt* stmt);
SQLITE_API int sqlite3_stmt_readonly(sqlite3_stmt* stmt);
SQLITE_API int sqlite3_stmt_busy(sqlite3_stmt* stmt);

/* Parameters. */
SQLITE_API int sqlite3_bind_parameter_count(sqlite3_stmt* stmt);
SQLITE_API int sqlite3_bind_parameter_index(sqlite3_stmt* stmt, const char* name);
SQLITE_API const char* sqlite3_bind_parameter_name(sqlite3_stmt* stmt, int index);
SQLITE_API int sqlite3_bind_null(sqlite3_stmt* stmt, int index);
SQLITE_API int sqlite3_bind_int(sqlite3_stmt* stmt, int index, int value);
SQLITE_API int sqlite3_bind_int64(sqlite3_stmt* stmt, int index, sqlite3_int64 value);
SQLITE_API int sqlite3_bind_double(sqlite3_stmt* stmt, int index, double value);
SQLITE_API int sqlite3_bind_text(sqlite3_stmt* stmt, int index, const char* text, int bytes,
                                 sqlite3_destructor_type destructor);
SQLITE_API int sqlite3_bind_text64(sqlite3_stmt* stmt, int index, const char* text, sqlite3_uint64 bytes,
                                   sqlite3_destructor_type destructor, unsigned char encoding);
SQLITE_API int sqlite3_bind_blob(sqlite3_stmt* stmt, int index, const void* data, int bytes,
                                 sqlite3_destructor_type destructor);
SQLITE_API int sqlite3_bind_blob64(sqlite3_stmt* stmt, int index, const void* data, sqlite3_uint64 bytes,
                                   sqlite3_destructor_type destructor);
SQLITE_API int sqlite3_bind_zeroblob(sqlite3_stmt* stmt, int index, int bytes);
SQLITE_API int sqlite3_bind_value(sqlite3_stmt* stmt, int index, const sqlite3_value* value);

/* The current row. */
SQLITE_API int sqlite3_column_count(sqlite3_stmt* stmt);
SQLITE_API int sqlite3_data_count(sqlite3_stmt* stmt);
SQLITE_API const char* sqlite3_column_name(sqlite3_stmt* stmt, int column);
SQLITE_API const char* sqlite3_column_decltype(sqlite3_stmt* stmt, int column);
SQLITE_API int sqlite3_column_type(sqlite3_stmt* stmt, int column);
SQLITE_API int sqlite3_column_int(sqlite3_stmt* stmt, int column);
SQLITE_API sqlite3_int64 sqlite3_column_int64(sqlite3_stmt* stmt, int column);
SQLITE_API double sqlite3_column_double(sqlite3_stmt* stmt, int column);
SQLITE_API const unsigned char* sqlite3_column_text(sqlite3_stmt* stmt, int column);
SQLITE_API const void* sqlite3_column_blob(sqlite3_stmt* stmt, int column);
SQLITE_API int sqlite3_column_bytes(sqlite3_stmt* stmt, int column);
SQLITE_API sqlite3_value* sqlite3_column_value(sqlite3_stmt* stmt, int column);

/* Values. */
SQLITE_API int sqlite3_value_type(sqlite3_value* value);
SQLITE_API int sqlite3_value_int(sqlite3_value* value);
SQLITE_API sqlite3_int64 sqlite3_value_int64(sqlite3_value* value);
SQLITE_API double sqlite3_value_double(sqlite3_value* value);
SQLITE_API const unsigned char* sqlite3_value_text(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_blob(sqlite3_value* value);
SQLITE_API int sqlite3_value_bytes(sqlite3_value* value);
SQLITE_API sqlite3_value* sqlite3_value_dup(const sqlite3_value* value);
SQLITE_API void sqlite3_value_free(sqlite3_value* value);

/* Memory and text. The formats are C's, and SQLite's %q, %Q, %w and %z. */
SQLITE_API void* sqlite3_malloc(int bytes);
SQLITE_API void* sqlite3_malloc64(sqlite3_uint64 bytes);
SQLITE_API void* sqlite3_realloc(void* p, int bytes);
SQLITE_API void* sqlite3_realloc64(void* p, sqlite3_uint64 bytes);
SQLITE_API void sqlite3_free(void* p);
SQLITE_API char* sqlite3_mprintf(const char* format, ...);
SQLITE_API char* sqlite3_vmprintf(const char* format, va_list args);
SQLITE_API char* sqlite3_snprintf(int size, char* buffer, const char* format, ...);
SQLITE_API char* sqlite3_vsnprintf(int size, char* buffer, const char* format, va_list args);

/* ---- Functions and collations of the caller's ----------------------------------------------- */

typedef struct sqlite3_context sqlite3_context;

#define SQLITE_UTF8 1
#define SQLITE_UTF16LE 2
#define SQLITE_UTF16BE 3
#define SQLITE_UTF16 4
#define SQLITE_ANY 5
#define SQLITE_UTF16_ALIGNED 8
#define SQLITE_DETERMINISTIC 0x000000800
#define SQLITE_DIRECTONLY 0x000080000
#define SQLITE_SUBTYPE 0x000100000
#define SQLITE_INNOCUOUS 0x000200000
#define SQLITE_RESULT_SUBTYPE 0x001000000

/* A function belongs to its connection. The text encoding selects how sqlite3_value_text16 and the
 * 16-bit registration read text; SQLITE_DETERMINISTIC is the one flag with an effect. */
SQLITE_API int sqlite3_create_function(sqlite3* db, const char* name, int arg_count, int text_rep, void* app,
                                       void (*func)(sqlite3_context*, int, sqlite3_value**),
                                       void (*step)(sqlite3_context*, int, sqlite3_value**),
                                       void (*final)(sqlite3_context*));
SQLITE_API int sqlite3_create_function_v2(sqlite3* db, const char* name, int arg_count, int text_rep, void* app,
                                          void (*func)(sqlite3_context*, int, sqlite3_value**),
                                          void (*step)(sqlite3_context*, int, sqlite3_value**),
                                          void (*final)(sqlite3_context*), void (*destroy)(void*));
SQLITE_API int sqlite3_create_function16(sqlite3* db, const void* name, int arg_count, int text_rep, void* app,
                                         void (*func)(sqlite3_context*, int, sqlite3_value**),
                                         void (*step)(sqlite3_context*, int, sqlite3_value**),
                                         void (*final)(sqlite3_context*));
SQLITE_API int sqlite3_create_window_function(sqlite3* db, const char* name, int arg_count, int text_rep, void* app,
                                              void (*step)(sqlite3_context*, int, sqlite3_value**),
                                              void (*final)(sqlite3_context*), void (*value)(sqlite3_context*),
                                              void (*inverse)(sqlite3_context*, int, sqlite3_value**),
                                              void (*destroy)(void*));

SQLITE_API void* sqlite3_user_data(sqlite3_context* context);
SQLITE_API sqlite3* sqlite3_context_db_handle(sqlite3_context* context);
SQLITE_API void* sqlite3_aggregate_context(sqlite3_context* context, int bytes);
/* Auxiliary data is never kept: get returns NULL and set calls the destructor at once, which SQLite allows. */
SQLITE_API void* sqlite3_get_auxdata(sqlite3_context* context, int arg);
SQLITE_API void sqlite3_set_auxdata(sqlite3_context* context, int arg, void* data, void (*destroy)(void*));

SQLITE_API void sqlite3_result_null(sqlite3_context* context);
SQLITE_API void sqlite3_result_int(sqlite3_context* context, int value);
SQLITE_API void sqlite3_result_int64(sqlite3_context* context, sqlite3_int64 value);
SQLITE_API void sqlite3_result_double(sqlite3_context* context, double value);
SQLITE_API void sqlite3_result_text(sqlite3_context* context, const char* text, int bytes, void (*destroy)(void*));
SQLITE_API void sqlite3_result_text64(sqlite3_context* context, const char* text, sqlite3_uint64 bytes,
                                      void (*destroy)(void*), unsigned char encoding);
SQLITE_API void sqlite3_result_text16(sqlite3_context* context, const void* text, int bytes, void (*destroy)(void*));
SQLITE_API void sqlite3_result_text16le(sqlite3_context* context, const void* text, int bytes, void (*destroy)(void*));
SQLITE_API void sqlite3_result_text16be(sqlite3_context* context, const void* text, int bytes, void (*destroy)(void*));
SQLITE_API void sqlite3_result_blob(sqlite3_context* context, const void* data, int bytes, void (*destroy)(void*));
SQLITE_API void sqlite3_result_blob64(sqlite3_context* context, const void* data, sqlite3_uint64 bytes,
                                      void (*destroy)(void*));
SQLITE_API void sqlite3_result_zeroblob(sqlite3_context* context, int bytes);
SQLITE_API int sqlite3_result_zeroblob64(sqlite3_context* context, sqlite3_uint64 bytes);
SQLITE_API void sqlite3_result_value(sqlite3_context* context, sqlite3_value* value);
SQLITE_API void sqlite3_result_error(sqlite3_context* context, const char* message, int bytes);
SQLITE_API void sqlite3_result_error16(sqlite3_context* context, const void* message, int bytes);
SQLITE_API void sqlite3_result_error_code(sqlite3_context* context, int code);
SQLITE_API void sqlite3_result_error_nomem(sqlite3_context* context);
SQLITE_API void sqlite3_result_error_toobig(sqlite3_context* context);

SQLITE_API int sqlite3_value_numeric_type(sqlite3_value* value);
SQLITE_API int sqlite3_value_nochange(sqlite3_value* value);
SQLITE_API int sqlite3_value_frombind(sqlite3_value* value);

/* A collation belongs to the process: the last registration of a name serves every connection, and it goes when
 * the connection that made it closes. It orders comparisons, ORDER BY, GROUP BY and DISTINCT. It cannot order a
 * PRIMARY KEY, a UNIQUE constraint or an index: such a CREATE statement fails. */
SQLITE_API int sqlite3_create_collation(sqlite3* db, const char* name, int text_rep, void* arg,
                                        int (*compare)(void*, int, const void*, int, const void*));
SQLITE_API int sqlite3_create_collation_v2(sqlite3* db, const char* name, int text_rep, void* arg,
                                           int (*compare)(void*, int, const void*, int, const void*),
                                           void (*destroy)(void*));
SQLITE_API int sqlite3_create_collation16(sqlite3* db, const void* name, int text_rep, void* arg,
                                          int (*compare)(void*, int, const void*, int, const void*));

/* ---- Hooks, tracing and the busy handler ----------------------------------------------------- */

#define SQLITE_DELETE 9
#define SQLITE_INSERT 18
#define SQLITE_UPDATE 23
#define SQLITE_CONSTRAINT_COMMITHOOK (SQLITE_CONSTRAINT | (2 << 8))

/* The update hook reports each row written to a rowid table. Each of the three returns the argument of the hook
 * it replaces. */
SQLITE_API void* sqlite3_update_hook(sqlite3* db, void (*hook)(void*, int, char const*, char const*, sqlite3_int64),
                                     void* arg);
SQLITE_API void* sqlite3_commit_hook(sqlite3* db, int (*hook)(void*), void* arg);
SQLITE_API void* sqlite3_rollback_hook(sqlite3* db, void (*hook)(void*), void* arg);

#define SQLITE_TRACE_STMT 0x01
#define SQLITE_TRACE_PROFILE 0x02
#define SQLITE_TRACE_ROW 0x04
#define SQLITE_TRACE_CLOSE 0x08

/* A statement runs whole at its first step, so SQLITE_TRACE_PROFILE follows that step and gives the time of the
 * run. Statements that a trigger runs are not traced. */
SQLITE_API int sqlite3_trace_v2(sqlite3* db, unsigned mask, int (*callback)(unsigned, void*, void*, void*), void* arg);
SQLITE_API void* sqlite3_trace(sqlite3* db, void (*callback)(void*, const char*), void* arg);
SQLITE_API void* sqlite3_profile(sqlite3* db, void (*callback)(void*, const char*, sqlite3_uint64), void* arg);
SQLITE_API char* sqlite3_expanded_sql(sqlite3_stmt* stmt);

/* The handler is asked when a statement outside a transaction finds the writer slot taken. A handler replaces
 * the timeout of sqlite3_busy_timeout, and the reverse. */
SQLITE_API int sqlite3_busy_handler(sqlite3* db, int (*handler)(void*, int), void* arg);

/* ---- UTF-16 ---------------------------------------------------------------------------------- */

/* Text is stored as UTF-8; these convert at the call. 16-bit text is in the byte order of the machine unless the
 * name says otherwise. */
SQLITE_API int sqlite3_open16(const void* filename, sqlite3** db);
SQLITE_API int sqlite3_prepare16(sqlite3* db, const void* sql, int bytes, sqlite3_stmt** stmt, const void** tail);
SQLITE_API int sqlite3_prepare16_v2(sqlite3* db, const void* sql, int bytes, sqlite3_stmt** stmt, const void** tail);
SQLITE_API int sqlite3_prepare16_v3(sqlite3* db, const void* sql, int bytes, unsigned int flags, sqlite3_stmt** stmt,
                                    const void** tail);
SQLITE_API int sqlite3_complete16(const void* sql);
SQLITE_API const void* sqlite3_errmsg16(sqlite3* db);
SQLITE_API int sqlite3_bind_text16(sqlite3_stmt* stmt, int index, const void* text, int bytes, void (*destroy)(void*));
SQLITE_API const void* sqlite3_column_name16(sqlite3_stmt* stmt, int column);
SQLITE_API const void* sqlite3_column_decltype16(sqlite3_stmt* stmt, int column);
SQLITE_API const void* sqlite3_column_text16(sqlite3_stmt* stmt, int column);
SQLITE_API int sqlite3_column_bytes16(sqlite3_stmt* stmt, int column);
SQLITE_API const void* sqlite3_value_text16(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_text16le(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_text16be(sqlite3_value* value);
SQLITE_API int sqlite3_value_bytes16(sqlite3_value* value);

/* ---- Blob I/O -------------------------------------------------------------------------------- */

typedef struct sqlite3_blob sqlite3_blob;

/* The handle holds a copy of the value. A read copies from it; a write changes the copy and stores the whole
 * value again in one statement. The length of the value cannot change, as in SQLite. */
SQLITE_API int sqlite3_blob_open(sqlite3* db, const char* schema, const char* table, const char* column,
                                 sqlite3_int64 rowid, int flags, sqlite3_blob** blob);
SQLITE_API int sqlite3_blob_reopen(sqlite3_blob* blob, sqlite3_int64 rowid);
SQLITE_API int sqlite3_blob_close(sqlite3_blob* blob);
SQLITE_API int sqlite3_blob_bytes(sqlite3_blob* blob);
SQLITE_API int sqlite3_blob_read(sqlite3_blob* blob, void* out, int bytes, int offset);
SQLITE_API int sqlite3_blob_write(sqlite3_blob* blob, const void* data, int bytes, int offset);

/* ---- Backup ---------------------------------------------------------------------------------- */

typedef struct sqlite3_backup sqlite3_backup;

/* The first sqlite3_backup_step copies the whole source into the destination, in one transaction, whatever the
 * page count asked for, and returns SQLITE_DONE. What the destination held before is dropped. Only "main" can
 * be the source and the destination. */
SQLITE_API sqlite3_backup* sqlite3_backup_init(sqlite3* dest, const char* dest_name, sqlite3* source,
                                               const char* source_name);
SQLITE_API int sqlite3_backup_step(sqlite3_backup* backup, int pages);
SQLITE_API int sqlite3_backup_finish(sqlite3_backup* backup);
SQLITE_API int sqlite3_backup_remaining(sqlite3_backup* backup);
SQLITE_API int sqlite3_backup_pagecount(sqlite3_backup* backup);

/* ---- The rest -------------------------------------------------------------------------------- */

#define SQLITE_LIMIT_LENGTH 0
#define SQLITE_LIMIT_SQL_LENGTH 1
#define SQLITE_LIMIT_COLUMN 2
#define SQLITE_LIMIT_EXPR_DEPTH 3
#define SQLITE_LIMIT_COMPOUND_SELECT 4
#define SQLITE_LIMIT_VDBE_OP 5
#define SQLITE_LIMIT_FUNCTION_ARG 6
#define SQLITE_LIMIT_ATTACHED 7
#define SQLITE_LIMIT_LIKE_PATTERN_LENGTH 8
#define SQLITE_LIMIT_VARIABLE_NUMBER 9
#define SQLITE_LIMIT_TRIGGER_DEPTH 10
#define SQLITE_LIMIT_WORKER_THREADS 11

/* Keeps and returns the values, as SQLite does. libsql's own limits apply; these are not enforced. */
SQLITE_API int sqlite3_limit(sqlite3* db, int id, int value);

#define SQLITE_DBCONFIG_MAINDBNAME 1000
#define SQLITE_DBCONFIG_LOOKASIDE 1001
#define SQLITE_DBCONFIG_ENABLE_FKEY 1002
#define SQLITE_DBCONFIG_ENABLE_TRIGGER 1003
#define SQLITE_DBCONFIG_ENABLE_FTS3_TOKENIZER 1004
#define SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION 1005
#define SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE 1006
#define SQLITE_DBCONFIG_ENABLE_QPSG 1007
#define SQLITE_DBCONFIG_TRIGGER_EQP 1008
#define SQLITE_DBCONFIG_RESET_DATABASE 1009
#define SQLITE_DBCONFIG_DEFENSIVE 1010
#define SQLITE_DBCONFIG_WRITABLE_SCHEMA 1011
#define SQLITE_DBCONFIG_LEGACY_ALTER_TABLE 1012
#define SQLITE_DBCONFIG_DQS_DML 1013
#define SQLITE_DBCONFIG_DQS_DDL 1014
#define SQLITE_DBCONFIG_ENABLE_VIEW 1015
#define SQLITE_DBCONFIG_LEGACY_FILE_FORMAT 1016
#define SQLITE_DBCONFIG_TRUSTED_SCHEMA 1017
#define SQLITE_DBCONFIG_STMT_SCANSTATUS 1018
#define SQLITE_DBCONFIG_REVERSE_SCANORDER 1019

/* SQLITE_DBCONFIG_ENABLE_FKEY sets and reports PRAGMA foreign_keys. ENABLE_TRIGGER and ENABLE_VIEW report 1,
 * the other switches 0, and none of them changes anything. */
SQLITE_API int sqlite3_db_config(sqlite3* db, int op, ...);

SQLITE_API int sqlite3_table_column_metadata(sqlite3* db, const char* schema, const char* table, const char* column,
                                             char const** data_type, char const** collation, int* not_null,
                                             int* primary_key, int* autoincrement);

#define SQLITE_TXN_NONE 0
#define SQLITE_TXN_READ 1
#define SQLITE_TXN_WRITE 2

/* SQLITE_TXN_WRITE inside BEGIN ... COMMIT, else SQLITE_TXN_NONE. */
SQLITE_API int sqlite3_txn_state(sqlite3* db, const char* schema);
SQLITE_API int sqlite3_error_offset(sqlite3* db);
SQLITE_API int sqlite3_system_errno(sqlite3* db);
SQLITE_API int sqlite3_stricmp(const char* a, const char* b);
SQLITE_API int sqlite3_strnicmp(const char* a, const char* b, int n);
SQLITE_API void sqlite3_randomness(int bytes, void* out);
/* libsql frees working memory by itself: these have nothing to release and report nothing in use. */
SQLITE_API int sqlite3_release_memory(int bytes);
SQLITE_API int sqlite3_db_release_memory(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_memory_used(void);
SQLITE_API sqlite3_int64 sqlite3_memory_highwater(int reset);
SQLITE_API sqlite3_int64 sqlite3_soft_heap_limit64(sqlite3_int64 bytes);

#ifdef __cplusplus
}
#endif

#endif /* LIBSQL_SQLITE3_H */
