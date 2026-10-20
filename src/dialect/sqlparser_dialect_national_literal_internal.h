#ifndef SQLPARSER_DIALECT_NATIONAL_LITERAL_INTERNAL_H
#define SQLPARSER_DIALECT_NATIONAL_LITERAL_INTERNAL_H

#include "sqlparser_dialect_internal.h"

typedef struct {
	char *sql;
	/* MySQL retains spelling; Oracle stores only an alternate prefix here. */
	char *surface_sql;
	size_t ordinal;
	PgQuery__AConst *owner;
} sqlparser_dialect_national_literal_t;

typedef struct {
	sqlparser_dialect_national_literal_t *items;
	size_t count;
	size_t capacity;
	size_t literal_count;
	size_t fragment_start;
	size_t fragment_literal_base;
} sqlparser_dialect_national_literals_t;

void sqlparser_dialect_national_literals_clear(
	sqlparser_dialect_national_literals_t *literals);
sqlparser_status_t sqlparser_dialect_national_literals_append(
	sqlparser_dialect_national_literals_t *literals,
	const char *literal_sql,
	size_t literal_sql_length,
	size_t ordinal,
	sqlparser_error_t *out_error);
sqlparser_status_t sqlparser_dialect_national_literals_append_surface(
	sqlparser_dialect_national_literals_t *literals,
	const char *literal_sql,
	size_t literal_sql_length,
	const char *surface_sql,
	size_t surface_sql_length,
	size_t ordinal,
	sqlparser_error_t *out_error);
const sqlparser_dialect_national_literal_t *sqlparser_dialect_national_literals_find(
	const sqlparser_dialect_national_literals_t *literals,
	size_t ordinal,
	const char *sql,
	size_t start,
	size_t end);
const sqlparser_dialect_national_literal_t *
sqlparser_dialect_national_literals_find_owner(
	const sqlparser_dialect_national_literals_t *literals,
	const PgQuery__AConst *owner);
sqlparser_status_t sqlparser_dialect_national_literals_clone(
	const sqlparser_dialect_national_literals_t *source,
	sqlparser_dialect_national_literals_t *target,
	sqlparser_error_t *out_error);
void sqlparser_dialect_national_literals_begin_fragment(
	sqlparser_dialect_national_literals_t *literals);
sqlparser_status_t sqlparser_dialect_national_literals_bind_ast(
	sqlparser_dialect_national_literals_t *literals,
	const PgQuery__ParseResult *ast,
	sqlparser_error_t *out_error);
sqlparser_status_t sqlparser_dialect_national_literals_bind_fragment(
	sqlparser_dialect_national_literals_t *literals,
	const PgQuery__ParseResult *base_ast,
	ProtobufCMessage *const *roots,
	size_t root_count,
	sqlparser_error_t *out_error);
void sqlparser_dialect_national_literals_reconcile(
	sqlparser_dialect_national_literals_t *literals,
	const PgQuery__ParseResult *ast);
sqlparser_status_t sqlparser_dialect_national_literals_clone_owners(
	sqlparser_dialect_national_literals_t *literals,
	const ProtobufCMessage *source_root,
	const ProtobufCMessage *clone_root,
	sqlparser_error_t *out_error);

/* Render-scoped projection. Entries borrow immutable state records; only the
 * entry array is owned here. Never pass this view to national_literals_clear. */
typedef struct {
	const sqlparser_dialect_national_literal_t *literal;
	size_t ordinal;
} sqlparser_dialect_national_literal_view_entry_t;

typedef struct {
	sqlparser_dialect_national_literal_view_entry_t *items;
	size_t count;
} sqlparser_dialect_national_literal_view_t;

sqlparser_status_t sqlparser_dialect_national_literals_project_fragment(
	const sqlparser_dialect_national_literals_t *literals,
	ProtobufCMessage *const *roots,
	size_t root_count,
	sqlparser_dialect_national_literal_view_t *out_view,
	sqlparser_error_t *out_error);
void sqlparser_dialect_national_literal_view_release(
	sqlparser_dialect_national_literal_view_t *view);
const sqlparser_dialect_national_literal_t *sqlparser_dialect_national_literal_view_find(
	const sqlparser_dialect_national_literal_view_t *view,
	size_t ordinal,
	const char *sql,
	size_t start,
	size_t end);

size_t sqlparser_dialect_string_prefix_length(
	sqlparser_dialect_t dialect, const char *sql);
uint8_t sqlparser_dialect_string_type(const char *sql, size_t length);
const char *sqlparser_dialect_string_charset(uint8_t type);
size_t sqlparser_dialect_string_literal_end(
	sqlparser_dialect_t dialect, const char *sql, size_t start, size_t length);
size_t sqlparser_dialect_unicode_literal_end(const char *sql, size_t start);

#endif
