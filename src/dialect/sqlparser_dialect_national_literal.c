#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "sqlparser_dialect_ast_surface_internal.h"
#include "sqlparser_dialect_national_literal_internal.h"

static const char *const sqlparser_string_charsets[] = {
	"armscii8", "ascii", "big5", "binary", "cp1250", "cp1251", "cp1256", "cp1257",
	"cp850", "cp852", "cp866", "cp932", "dec8", "eucjpms", "euckr", "gb18030",
	"gb2312", "gbk", "geostd8", "greek", "hebrew", "hp8", "keybcs2", "koi8r",
	"koi8u", "latin1", "latin2", "latin5", "latin7", "macce", "macroman", "sjis",
	"swe7", "tis620", "ucs2", "ujis", "utf16", "utf16le", "utf32", "utf8mb3",
	"utf8mb4", "utf8"
};

const char *sqlparser_dialect_string_charset(uint8_t type)
{
	return type >= 13U && type < 223U ? sqlparser_string_charsets[(type - 13U) / 5U] : NULL;
}

uint8_t sqlparser_dialect_string_type(const char *sql, size_t length)
{
	size_t i, pos;
	uint8_t form;
	if (sql == NULL || length == 0U) return SQLPARSER_STRING_TYPE_UNKNOWN;
	if (sql[0] == '\'' || sql[0] == '"') return SQLPARSER_STRING_TYPE_PLAIN;
	if (sql[0] == '$') return SQLPARSER_STRING_TYPE_DOLLAR;
	if (length >= 2U && sql[0] == '0') {
		if (sql[1] == 'x' || sql[1] == 'X') return SQLPARSER_STRING_TYPE_HEX_0X;
		if (sql[1] == 'b' || sql[1] == 'B') return SQLPARSER_STRING_TYPE_BIT_0B;
	}
	if (length >= 3U && (sql[1] == '\'' || sql[1] == '"')) {
		switch (sql[0] | 32) {
			case 'n': return SQLPARSER_STRING_TYPE_NATIONAL;
			case 'u': return SQLPARSER_STRING_TYPE_ORACLE_U;
			case 'q': return SQLPARSER_STRING_TYPE_ALTERNATIVE;
			case 'e': return SQLPARSER_STRING_TYPE_ESCAPE;
			case 'x': return SQLPARSER_STRING_TYPE_HEX;
			case 'b': return SQLPARSER_STRING_TYPE_BIT;
		}
	}
	if (length >= 4U && sql[2] == '\'') {
		if ((sql[0] | 32) == 'n' && (sql[1] | 32) == 'q') return SQLPARSER_STRING_TYPE_NATIONAL_ALTERNATIVE;
		if ((sql[0] | 32) == 'u' && sql[1] == '&') return SQLPARSER_STRING_TYPE_UNICODE_ESCAPE;
	}
	if (sql[0] != '_') return SQLPARSER_STRING_TYPE_UNKNOWN;
	for (pos = 1U; pos < length && sqlparser_public_char_is_ident((unsigned char)sql[pos]); pos++) {}
	for (i = 0U; i < sizeof(sqlparser_string_charsets) / sizeof(sqlparser_string_charsets[0]); i++) {
		size_t j;
		const char *name = sqlparser_string_charsets[i];
		for (j = 0U; j + 1U < pos && name[j] != '\0' && (sql[j + 1U] | 32) == name[j]; j++) {}
		if (j + 1U != pos || name[j] != '\0') continue;
		while (pos < length && (sql[pos] == ' ' || sql[pos] == '\t' || sql[pos] == '\r' || sql[pos] == '\n')) pos++;
		if (pos < length && sql[pos] == '_') return SQLPARSER_STRING_TYPE_UNKNOWN;
		form = sqlparser_dialect_string_type(sql + pos, length - pos);
		if (form == SQLPARSER_STRING_TYPE_PLAIN) form = 0U;
		else if (form >= SQLPARSER_STRING_TYPE_HEX && form <= SQLPARSER_STRING_TYPE_BIT_0B) form = (uint8_t)(form - SQLPARSER_STRING_TYPE_HEX + 1U);
		else return SQLPARSER_STRING_TYPE_UNKNOWN;
		return (uint8_t)(13U + i * 5U + form);
	}
	return SQLPARSER_STRING_TYPE_UNKNOWN;
}

size_t sqlparser_dialect_string_literal_end(
	sqlparser_dialect_t dialect, const char *sql, size_t start, size_t length)
{
	size_t pos = start, end;
	uint8_t type;
	if (sql == NULL || start >= length) return start;
	type = sqlparser_dialect_string_type(sql + start, length - start);
	if (type == SQLPARSER_STRING_TYPE_UNKNOWN) return start;
	if (type >= 13U && type < 223U) {
		pos++;
		while (pos < length && sqlparser_public_char_is_ident((unsigned char)sql[pos])) pos++;
		pos = sqlparser_public_skip_space(sql, pos);
		if (pos >= length) return start;
		type = sqlparser_dialect_string_type(sql + pos, length - pos);
	}
	if (type == SQLPARSER_STRING_TYPE_HEX_0X || type == SQLPARSER_STRING_TYPE_BIT_0B) {
		pos += 2U;
		end = pos;
		while (end < length && (type == SQLPARSER_STRING_TYPE_BIT_0B ? sql[end] == '0' || sql[end] == '1' :
			(sql[end] >= '0' && sql[end] <= '9') || (sql[end] >= 'a' && sql[end] <= 'f') || (sql[end] >= 'A' && sql[end] <= 'F'))) end++;
		return end > pos ? end : start;
	}
	if (type == SQLPARSER_STRING_TYPE_UNICODE_ESCAPE) return sqlparser_dialect_unicode_literal_end(sql, pos);
	if (type == SQLPARSER_STRING_TYPE_NATIONAL || type == SQLPARSER_STRING_TYPE_ORACLE_U ||
	    type == SQLPARSER_STRING_TYPE_ESCAPE || type == SQLPARSER_STRING_TYPE_HEX || type == SQLPARSER_STRING_TYPE_BIT) pos++;
	end = sqlparser_public_skip_quoted_or_comment(dialect, sql, pos);
	return end > pos && end <= length ? end : start;
}

size_t sqlparser_dialect_string_prefix_length(
	sqlparser_dialect_t dialect, const char *sql)
{
	size_t pos, name_end;
	if (sql == NULL) return 0U;
	if ((sql[0] == 'N' || sql[0] == 'n') &&
	    (sql[1] == '\'' || (sql[1] == '"' && sqlparser_dialect_is_mysql_compatible(dialect)))) return 1U;
	if ((sql[0] == 'U' || sql[0] == 'u') && sql[1] == '\'' &&
	    sqlparser_dialect_is_oracle_compatible(dialect)) return 1U;
	if (sql[0] != '_' || !sqlparser_dialect_is_mysql_compatible(dialect)) return 0U;
	for (pos = 1U; (sql[pos] >= 'a' && sql[pos] <= 'z') ||
	     (sql[pos] >= 'A' && sql[pos] <= 'Z') ||
	     (sql[pos] >= '0' && sql[pos] <= '9') || sql[pos] == '_'; pos++) {}
	name_end = pos;
	pos = sqlparser_public_skip_space(sql, pos);
	if (name_end == 1U || (sql[pos] != '\'' && sql[pos] != '"')) return 0U;
	/* Binary strings are not ordinary character-set text literals. */
	if (name_end == 7U && (sql[1] | 32) == 'b' && (sql[2] | 32) == 'i' &&
	    (sql[3] | 32) == 'n' && (sql[4] | 32) == 'a' &&
	    (sql[5] | 32) == 'r' && (sql[6] | 32) == 'y') return 0U;
	return pos;
}

/* Keep the UESCAPE delimiter with its Unicode token, not in the AST's
 * sequence of data literals. The SQL parser still validates the escape. */
size_t sqlparser_dialect_unicode_literal_end(const char *sql, size_t start)
{
	static const char keyword[] = "uescape";
	size_t end, pos, i;
	if (sql == NULL || (sql[start] != 'U' && sql[start] != 'u') ||
	    sql[start + 1U] != '&' ||
	    (sql[start + 2U] != '\'' && sql[start + 2U] != '"') ||
	    (start > 0U && sqlparser_public_char_is_ident((unsigned char)sql[start - 1U])))
		return start;
	end = sqlparser_public_skip_quoted_or_comment(SQLPARSER_DIALECT_POSTGRESQL, sql, start + 2U);
	pos = sqlparser_public_skip_trivia(SQLPARSER_DIALECT_POSTGRESQL, sql, end);
	for (i = 0U; i < sizeof(keyword) - 1U; i++)
		if ((sql[pos + i] | 32) != keyword[i]) return end;
	pos += sizeof(keyword) - 1U;
	if (sqlparser_public_char_is_ident((unsigned char)sql[pos])) return end;
	pos = sqlparser_public_skip_trivia(SQLPARSER_DIALECT_POSTGRESQL, sql, pos);
	return sql[pos] == '\'' ?
		sqlparser_public_skip_quoted_or_comment(SQLPARSER_DIALECT_POSTGRESQL, sql, pos) : end;
}

typedef struct {
	sqlparser_dialect_national_literals_t *literals;
	size_t record_end;
	size_t ordinal_base;
	size_t seen;
	size_t next_record;
} sqlparser_dialect_national_bind_t;

typedef struct {
	sqlparser_dialect_national_literals_t *literals;
	size_t seen;
} sqlparser_dialect_national_reconcile_t;

static void sqlparser_dialect_national_bind_visit(
	PgQuery__AConst *literal,
	size_t statement_index,
	void *context)
{
	sqlparser_dialect_national_bind_t *bind;
	size_t ordinal;

	(void)statement_index;
	bind = (sqlparser_dialect_national_bind_t *)context;
	ordinal = bind->ordinal_base + bind->seen;
	while (bind->next_record < bind->record_end &&
	       bind->literals->items[bind->next_record].ordinal < ordinal) {
		bind->next_record++;
	}
	if (bind->next_record < bind->record_end &&
	    bind->literals->items[bind->next_record].ordinal == ordinal) {
		bind->literals->items[bind->next_record].owner = literal;
		bind->next_record++;
	}
	bind->seen++;
}

static sqlparser_status_t sqlparser_dialect_national_bind_messages(
	sqlparser_dialect_national_literals_t *literals,
	size_t record_start,
	size_t record_end,
	size_t ordinal_base,
	ProtobufCMessage *const *roots,
	size_t root_count,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_national_bind_t bind;
	sqlparser_dialect_ast_surface_visitor_t visitor;

	if (record_start >= record_end) {
		return SQLPARSER_STATUS_OK;
	}
	memset(&bind, 0, sizeof(bind));
	bind.literals = literals;
	bind.record_end = record_end;
	bind.ordinal_base = ordinal_base;
	bind.next_record = record_start;
	memset(&visitor, 0, sizeof(visitor));
	visitor.context = &bind;
	visitor.string_literal = sqlparser_dialect_national_bind_visit;
	sqlparser_dialect_ast_surface_visit_roots(
		roots, root_count, 0U, &visitor);
	if (bind.next_record != record_end) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INTERNAL_ERROR,
			"national literal AST owner is missing");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_dialect_national_owner_compare(
	const void *left,
	const void *right)
{
	const sqlparser_dialect_national_literal_t *left_literal;
	const sqlparser_dialect_national_literal_t *right_literal;
	uintptr_t left_owner;
	uintptr_t right_owner;

	left_literal = (const sqlparser_dialect_national_literal_t *)left;
	right_literal = (const sqlparser_dialect_national_literal_t *)right;
	left_owner = (uintptr_t)left_literal->owner;
	right_owner = (uintptr_t)right_literal->owner;
	return left_owner < right_owner ? -1 : left_owner > right_owner;
}

static int sqlparser_dialect_national_ordinal_compare(
	const void *left,
	const void *right)
{
	const sqlparser_dialect_national_literal_t *left_literal;
	const sqlparser_dialect_national_literal_t *right_literal;

	left_literal = (const sqlparser_dialect_national_literal_t *)left;
	right_literal = (const sqlparser_dialect_national_literal_t *)right;
	return left_literal->ordinal < right_literal->ordinal ?
		-1 : left_literal->ordinal > right_literal->ordinal;
}

static sqlparser_dialect_national_literal_t *
sqlparser_dialect_national_find_owner_sorted(
	sqlparser_dialect_national_literals_t *literals,
	const PgQuery__AConst *owner,
	size_t count)
{
	sqlparser_dialect_national_literal_t key;

	if (count == 0U) {
		return NULL;
	}
	memset(&key, 0, sizeof(key));
	key.owner = (PgQuery__AConst *)owner;
	return (sqlparser_dialect_national_literal_t *)bsearch(
		&key,
		literals->items,
		count,
		sizeof(*literals->items),
		sqlparser_dialect_national_owner_compare);
}

static void sqlparser_dialect_national_reconcile_visit(
	PgQuery__AConst *literal,
	size_t statement_index,
	void *context)
{
	sqlparser_dialect_national_reconcile_t *reconcile;
	sqlparser_dialect_national_literal_t *record;

	(void)statement_index;
	reconcile = (sqlparser_dialect_national_reconcile_t *)context;
	record = sqlparser_dialect_national_find_owner_sorted(
		reconcile->literals,
		literal,
		reconcile->literals->count);
	if (record != NULL) {
		record->ordinal = reconcile->seen;
	}
	reconcile->seen++;
}

void sqlparser_dialect_national_literals_clear(
	sqlparser_dialect_national_literals_t *literals)
{
	size_t index;

	if (literals == NULL) {
		return;
	}
	for (index = 0U; index < literals->count; index++) {
		free(literals->items[index].sql);
		free(literals->items[index].surface_sql);
	}
	free(literals->items);
	memset(literals, 0, sizeof(*literals));
}

sqlparser_status_t sqlparser_dialect_national_literals_append(
	sqlparser_dialect_national_literals_t *literals,
	const char *literal_sql,
	size_t literal_sql_length,
	size_t ordinal,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_national_literal_t *items;
	char *copy;
	size_t capacity;

	if (literals == NULL || literal_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"national literal arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (literals->count == literals->capacity) {
		capacity = literals->capacity == 0U ? 4U : literals->capacity * 2U;
		if (capacity < literals->capacity ||
		    capacity > SIZE_MAX / sizeof(*items)) {
			sqlparser_error_set_message(
				out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		items = (sqlparser_dialect_national_literal_t *)realloc(
			literals->items, capacity * sizeof(*items));
		if (items == NULL) {
			sqlparser_error_set_message(
				out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		literals->items = items;
		literals->capacity = capacity;
	}
	copy = sqlparser_strndup(literal_sql, literal_sql_length);
	if (copy == NULL) {
		sqlparser_error_set_message(
			out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	literals->items[literals->count].sql = copy;
	literals->items[literals->count].surface_sql = NULL;
	literals->items[literals->count].ordinal = ordinal;
	literals->items[literals->count].owner = NULL;
	literals->count++;
	return SQLPARSER_STATUS_OK;
}

sqlparser_status_t sqlparser_dialect_national_literals_append_surface(
	sqlparser_dialect_national_literals_t *literals,
	const char *literal_sql,
	size_t literal_sql_length,
	const char *surface_sql,
	size_t surface_sql_length,
	size_t ordinal,
	sqlparser_error_t *out_error)
{
	char *surface_copy;
	sqlparser_status_t status;

	if (surface_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"literal surface must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_dialect_national_literals_append(
		literals,
		literal_sql,
		literal_sql_length,
		ordinal,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	surface_copy = sqlparser_strndup(surface_sql, surface_sql_length);
	if (surface_copy == NULL) {
		literals->count--;
		free(literals->items[literals->count].sql);
		sqlparser_error_set_message(
			out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	literals->items[literals->count - 1U].surface_sql = surface_copy;
	return SQLPARSER_STATUS_OK;
}

const sqlparser_dialect_national_literal_t *
sqlparser_dialect_national_literals_find(
	const sqlparser_dialect_national_literals_t *literals,
	size_t ordinal,
	const char *sql,
	size_t start,
	size_t end)
{
	size_t left;
	size_t right;

	if (literals == NULL || sql == NULL || end <= start) {
		return NULL;
	}
	left = 0U;
	right = literals->count;
	while (left < right) {
		size_t middle;
		const sqlparser_dialect_national_literal_t *literal;

		middle = left + (right - left) / 2U;
		literal = &literals->items[middle];
		if (literal->ordinal < ordinal) {
			left = middle + 1U;
		} else {
			right = middle;
		}
	}
	if (left >= literals->count ||
	    literals->items[left].ordinal != ordinal ||
	    (literals->items[left].owner == NULL &&
	     (strlen(literals->items[left].sql) != end - start ||
	      memcmp(literals->items[left].sql, sql + start, end - start) != 0))) {
		return NULL;
	}
	return &literals->items[left];
}

const sqlparser_dialect_national_literal_t *
sqlparser_dialect_national_literals_find_owner(
	const sqlparser_dialect_national_literals_t *literals,
	const PgQuery__AConst *owner)
{
	size_t index;

	if (literals == NULL || owner == NULL) {
		return NULL;
	}
	for (index = 0U; index < literals->count; index++) {
		if (literals->items[index].owner == owner) {
			return &literals->items[index];
		}
	}
	return NULL;
}

sqlparser_status_t sqlparser_dialect_national_literals_clone(
	const sqlparser_dialect_national_literals_t *source,
	sqlparser_dialect_national_literals_t *target,
	sqlparser_error_t *out_error)
{
	size_t index;
	sqlparser_status_t status;

	if (source == NULL || target == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"national literal state must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(target, 0, sizeof(*target));
	target->literal_count = source->literal_count;
	for (index = 0U; index < source->count; index++) {
		if (source->items[index].surface_sql != NULL) {
			status = sqlparser_dialect_national_literals_append_surface(
				target,
				source->items[index].sql,
				strlen(source->items[index].sql),
				source->items[index].surface_sql,
				strlen(source->items[index].surface_sql),
				source->items[index].ordinal,
				out_error);
		} else {
			status = sqlparser_dialect_national_literals_append(
				target,
				source->items[index].sql,
				strlen(source->items[index].sql),
				source->items[index].ordinal,
				out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_dialect_national_literals_clear(target);
			return status;
		}
	}
	target->fragment_start = target->count;
	target->fragment_literal_base = target->literal_count;
	return SQLPARSER_STATUS_OK;
}

void sqlparser_dialect_national_literals_begin_fragment(
	sqlparser_dialect_national_literals_t *literals)
{
	if (literals == NULL) {
		return;
	}
	literals->fragment_start = literals->count;
	literals->fragment_literal_base = literals->literal_count;
}

sqlparser_status_t sqlparser_dialect_national_literals_bind_ast(
	sqlparser_dialect_national_literals_t *literals,
	const PgQuery__ParseResult *ast,
	sqlparser_error_t *out_error)
{
	ProtobufCMessage *roots[1];
	size_t index;

	if (literals == NULL || literals->count == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	for (index = 0U; index < literals->count; index++) {
		literals->items[index].owner = NULL;
	}
	if (ast == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	roots[0] = (ProtobufCMessage *)ast;
	return sqlparser_dialect_national_bind_messages(
		literals,
		0U,
		literals->count,
		0U,
		roots,
		1U,
		out_error);
}

sqlparser_status_t sqlparser_dialect_national_literals_bind_fragment(
	sqlparser_dialect_national_literals_t *literals,
	const PgQuery__ParseResult *base_ast,
	ProtobufCMessage *const *roots,
	size_t root_count,
	sqlparser_error_t *out_error)
{
	ProtobufCMessage *base_roots[1];
	sqlparser_status_t status;

	if (literals == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	if (literals->fragment_start > literals->count) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INTERNAL_ERROR,
			"national literal fragment checkpoint is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	base_roots[0] = (ProtobufCMessage *)base_ast;
	status = sqlparser_dialect_national_bind_messages(
		literals,
		0U,
		literals->fragment_start,
		0U,
		base_roots,
		base_ast != NULL ? 1U : 0U,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	return sqlparser_dialect_national_bind_messages(
		literals,
		literals->fragment_start,
		literals->count,
		literals->fragment_literal_base,
		roots,
		root_count,
		out_error);
}

void sqlparser_dialect_national_literals_reconcile(
	sqlparser_dialect_national_literals_t *literals,
	const PgQuery__ParseResult *ast)
{
	sqlparser_dialect_national_reconcile_t reconcile;
	sqlparser_dialect_ast_surface_visitor_t visitor;
	size_t read_index;
	size_t write_index;

	if (literals == NULL || ast == NULL) {
		return;
	}
	if (literals->count > 1U) {
		qsort(
			literals->items,
			literals->count,
			sizeof(*literals->items),
			sqlparser_dialect_national_owner_compare);
	}
	for (read_index = 0U; read_index < literals->count; read_index++) {
		literals->items[read_index].ordinal = SIZE_MAX;
	}
	memset(&reconcile, 0, sizeof(reconcile));
	reconcile.literals = literals;
	memset(&visitor, 0, sizeof(visitor));
	visitor.context = &reconcile;
	visitor.string_literal = sqlparser_dialect_national_reconcile_visit;
	sqlparser_dialect_ast_surface_visit(ast, &visitor);
	write_index = 0U;
	for (read_index = 0U; read_index < literals->count; read_index++) {
		if (literals->items[read_index].ordinal == SIZE_MAX) {
			free(literals->items[read_index].sql);
			free(literals->items[read_index].surface_sql);
			continue;
		}
		if (write_index != read_index) {
			literals->items[write_index] = literals->items[read_index];
		}
		write_index++;
	}
	literals->count = write_index;
	if (literals->count > 1U) {
		qsort(
			literals->items,
			literals->count,
			sizeof(*literals->items),
			sqlparser_dialect_national_ordinal_compare);
	}
	literals->literal_count = reconcile.seen;
	literals->fragment_start = literals->count;
	literals->fragment_literal_base = literals->literal_count;
}

typedef struct {
	sqlparser_dialect_national_literals_t *literals;
	size_t source_record_count;
} sqlparser_dialect_national_clone_t;

static sqlparser_status_t sqlparser_dialect_national_clone_visit(
	const PgQuery__AConst *source,
	PgQuery__AConst *clone,
	void *context,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_national_clone_t *clone_context;
	sqlparser_dialect_national_literal_t *record;
	sqlparser_status_t status;

	if ((source->val_case != PG_QUERY__A__CONST__VAL_SVAL ||
	     source->sval == NULL) &&
	    (source->val_case != PG_QUERY__A__CONST__VAL_BSVAL ||
	     source->bsval == NULL)) {
		return SQLPARSER_STATUS_OK;
	}
	clone_context = (sqlparser_dialect_national_clone_t *)context;
	record = sqlparser_dialect_national_find_owner_sorted(
		clone_context->literals,
		source,
		clone_context->source_record_count);
	if (record == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	if (record->surface_sql != NULL) {
		status = sqlparser_dialect_national_literals_append_surface(
			clone_context->literals,
			record->sql,
			strlen(record->sql),
			record->surface_sql,
			strlen(record->surface_sql),
			SIZE_MAX,
			out_error);
	} else {
		status = sqlparser_dialect_national_literals_append(
			clone_context->literals,
			record->sql,
			strlen(record->sql),
			SIZE_MAX,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		clone_context->literals->items[
			clone_context->literals->count - 1U].owner = clone;
	}
	return status;
}

/* Ordinals in an isolated fragment start at zero and count all of its string
 * literals, including ordinary ones. Identity, not text equality, selects the
 * national records that belong to the supplied live roots. */
typedef struct {
	const sqlparser_dialect_national_literals_t *literals;
	sqlparser_dialect_national_literal_view_t *view;
	size_t capacity;
	size_t seen;
	sqlparser_status_t status;
	sqlparser_error_t *error;
} sqlparser_dialect_national_projection_t;

static void sqlparser_dialect_national_projection_visit(
	PgQuery__AConst *literal,
	size_t statement_index,
	void *context)
{
	sqlparser_dialect_national_projection_t *projection;
	const sqlparser_dialect_national_literal_t *record;

	(void)statement_index;
	projection = (sqlparser_dialect_national_projection_t *)context;
	if (projection->status != SQLPARSER_STATUS_OK) {
		return;
	}
	if (projection->seen == SIZE_MAX) {
		projection->status = SQLPARSER_STATUS_RESOURCE_LIMIT;
		sqlparser_error_set_message(projection->error, projection->status,
			"fragment literal count is too large");
		return;
	}
	record = sqlparser_dialect_national_literals_find_owner(
		projection->literals, literal);
	if (record != NULL) {
		if (projection->view->count == projection->capacity) {
			sqlparser_dialect_national_literal_view_entry_t *items;
			size_t capacity;

			capacity = projection->capacity == 0U ? 4U : projection->capacity * 2U;
			if (capacity < projection->capacity ||
			    capacity > SIZE_MAX / sizeof(*items)) {
				projection->status = SQLPARSER_STATUS_NO_MEMORY;
				sqlparser_error_set_message(projection->error, projection->status,
					"out of memory");
				return;
			}
			items = (sqlparser_dialect_national_literal_view_entry_t *)realloc(
				projection->view->items, capacity * sizeof(*items));
			if (items == NULL) {
				projection->status = SQLPARSER_STATUS_NO_MEMORY;
				sqlparser_error_set_message(projection->error, projection->status,
					"out of memory");
				return;
			}
			projection->view->items = items;
			projection->capacity = capacity;
		}
		projection->view->items[projection->view->count].literal = record;
		projection->view->items[projection->view->count].ordinal = projection->seen;
		projection->view->count++;
	}
	projection->seen++;
}

sqlparser_status_t sqlparser_dialect_national_literals_project_fragment(
	const sqlparser_dialect_national_literals_t *literals,
	ProtobufCMessage *const *roots,
	size_t root_count,
	sqlparser_dialect_national_literal_view_t *out_view,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_national_projection_t projection;
	sqlparser_dialect_ast_surface_visitor_t visitor;

	if (out_view == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT,
			"fragment literal view must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(out_view, 0, sizeof(*out_view));
	if (literals == NULL || literals->count == 0U ||
	    roots == NULL || root_count == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	memset(&projection, 0, sizeof(projection));
	projection.literals = literals;
	projection.view = out_view;
	projection.status = SQLPARSER_STATUS_OK;
	projection.error = out_error;
	memset(&visitor, 0, sizeof(visitor));
	visitor.context = &projection;
	visitor.string_literal = sqlparser_dialect_national_projection_visit;
	sqlparser_dialect_ast_surface_visit_roots(roots, root_count, 0U, &visitor);
	if (projection.status != SQLPARSER_STATUS_OK) {
		sqlparser_dialect_national_literal_view_release(out_view);
	}
	return projection.status;
}

void sqlparser_dialect_national_literal_view_release(
	sqlparser_dialect_national_literal_view_t *view)
{
	if (view != NULL) {
		free(view->items);
		memset(view, 0, sizeof(*view));
	}
}

const sqlparser_dialect_national_literal_t *sqlparser_dialect_national_literal_view_find(
	const sqlparser_dialect_national_literal_view_t *view,
	size_t ordinal,
	const char *sql,
	size_t start,
	size_t end)
{
	size_t left;
	size_t right;
	const sqlparser_dialect_national_literal_t *literal;

	if (view == NULL || sql == NULL || end <= start) {
		return 0;
	}
	left = 0U;
	right = view->count;
	while (left < right) {
		size_t middle;

		middle = left + (right - left) / 2U;
		if (view->items[middle].ordinal < ordinal) {
			left = middle + 1U;
		} else {
			right = middle;
		}
	}
	if (left >= view->count || view->items[left].ordinal != ordinal) {
		return 0;
	}
	literal = view->items[left].literal;
	return literal != NULL && (literal->owner != NULL ||
		(literal->sql != NULL && strlen(literal->sql) == end - start &&
		 memcmp(literal->sql, sql + start, end - start) == 0)) ? literal : NULL;
}

sqlparser_status_t sqlparser_dialect_national_literals_clone_owners(
	sqlparser_dialect_national_literals_t *literals,
	const ProtobufCMessage *source_root,
	const ProtobufCMessage *clone_root,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_ast_surface_clone_visitor_t visitor;
	sqlparser_dialect_national_clone_t clone_context;
	size_t original_count;
	sqlparser_status_t status;

	if (literals == NULL || source_root == NULL || clone_root == NULL ||
	    literals->count == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	original_count = literals->count;
	if (original_count > 1U) {
		qsort(
			literals->items,
			original_count,
			sizeof(*literals->items),
			sqlparser_dialect_national_owner_compare);
	}
	memset(&clone_context, 0, sizeof(clone_context));
	clone_context.literals = literals;
	clone_context.source_record_count = original_count;
	memset(&visitor, 0, sizeof(visitor));
	visitor.context = &clone_context;
	visitor.string_literal = sqlparser_dialect_national_clone_visit;
	status = sqlparser_dialect_ast_surface_clone(
		source_root,
		(ProtobufCMessage *)clone_root,
		&visitor,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		while (literals->count > original_count) {
			literals->count--;
			free(literals->items[literals->count].sql);
			free(literals->items[literals->count].surface_sql);
		}
		if (status == SQLPARSER_STATUS_INTERNAL_ERROR) {
			sqlparser_error_set_message(
				out_error,
				status,
				"cloned national literal AST shape is inconsistent");
		}
	}
	return status;
}
