#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlparser_dialect_bind_internal.h"
#include "sqlparser_dialect_ast_surface_internal.h"
#include "sqlparser_dialect_internal.h"
#include "sqlparser_dialect_minus_internal.h"
#include "sqlparser_dialect_national_literal_internal.h"
#include "sqlparser_dialect_oracle_internal.h"
#include "../core/sqlparser_ast_internal.h"

typedef struct {
	char *data;
	size_t len;
	size_t capacity;
} sqlparser_oracle_buffer_t;

typedef struct {
	char *parser_object_name;
	char *public_object_name;
	char *public_link_name;
	char *public_object_sql;
	char *public_link_sql;
	PgQuery__RangeVar *owner;
} sqlparser_oracle_dblink_relation_t;

typedef struct {
	char **bind_names;
	size_t bind_count;
	size_t bind_capacity;
	sqlparser_dialect_prepared_binds_t prepared_binds;
	sqlparser_dialect_national_literals_t national_literals;
	size_t bind_occurrence_count;
	sqlparser_oracle_dblink_relation_t *dblink_relations;
	size_t dblink_count;
	size_t dblink_capacity;
	size_t next_dblink_id;
	sqlparser_dialect_minuses_t minuses;
	sqlparser_dialect_multi_insert_t *multi_insert;
	sqlparser_dialect_returning_into_state_t returning_into;
} sqlparser_oracle_state_t;

static int sqlparser_oracle_is_ident_start(unsigned char c);
static int sqlparser_oracle_is_ident_char(unsigned char c);
static size_t sqlparser_oracle_skip_dollar_quoted_span(
	const char *sql,
	size_t index);

static void sqlparser_oracle_dblink_relation_clear(
	sqlparser_oracle_dblink_relation_t *relation)
{
	if (relation == NULL) {
		return;
	}
	free(relation->parser_object_name);
	free(relation->public_object_name);
	free(relation->public_link_name);
	free(relation->public_object_sql);
	free(relation->public_link_sql);
	memset(relation, 0, sizeof(*relation));
}

static void sqlparser_oracle_buffer_release(sqlparser_oracle_buffer_t *buffer)
{
	if (buffer == NULL) {
		return;
	}

	free(buffer->data);
	buffer->data = NULL;
	buffer->len = 0U;
	buffer->capacity = 0U;
}

static sqlparser_status_t sqlparser_oracle_buffer_reserve(
	sqlparser_oracle_buffer_t *buffer,
	size_t extra,
	sqlparser_error_t *out_error)
{
	char *next;
	size_t required;
	size_t next_capacity;

	if (buffer == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"buffer must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (extra > ((size_t)-1) - buffer->len - 1U) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	required = buffer->len + extra + 1U;
	if (required <= buffer->capacity) {
		return SQLPARSER_STATUS_OK;
	}

	next_capacity = buffer->capacity == 0U ? 256U : buffer->capacity;
	while (next_capacity < required) {
		if (next_capacity > ((size_t)-1) / 2U) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		next_capacity *= 2U;
	}

	next = (char *)realloc(buffer->data, next_capacity);
	if (next == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	buffer->data = next;
	buffer->capacity = next_capacity;
	buffer->data[buffer->len] = '\0';
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_buffer_append_mem(
	sqlparser_oracle_buffer_t *buffer,
	const char *data,
	size_t len,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (len == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	if (data == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"append data must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	status = sqlparser_oracle_buffer_reserve(buffer, len, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	memcpy(buffer->data + buffer->len, data, len);
	buffer->len += len;
	buffer->data[buffer->len] = '\0';
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_buffer_append_char(
	sqlparser_oracle_buffer_t *buffer,
	char value,
	sqlparser_error_t *out_error)
{
	return sqlparser_oracle_buffer_append_mem(buffer, &value, 1U, out_error);
}

static sqlparser_status_t sqlparser_oracle_buffer_append_cstr(
	sqlparser_oracle_buffer_t *buffer,
	const char *text,
	sqlparser_error_t *out_error)
{
	return sqlparser_oracle_buffer_append_mem(buffer, text, text != NULL ? strlen(text) : 0U, out_error);
}

static char *sqlparser_oracle_buffer_take(sqlparser_oracle_buffer_t *buffer)
{
	char *data;

	if (buffer == NULL) {
		return NULL;
	}

	data = buffer->data;
	buffer->data = NULL;
	buffer->len = 0U;
	buffer->capacity = 0U;
	return data;
}

static void sqlparser_oracle_relation_clear(sqlparser_dialect_multi_insert_relation_t *relation)
{
	if (relation == NULL) {
		return;
	}
	free(relation->database_name);
	free(relation->schema_name);
	free(relation->table_name);
	free(relation->link_name);
	free(relation->link_sql);
	free(relation->sql);
	memset(relation, 0, sizeof(*relation));
}

static void sqlparser_oracle_column_clear(sqlparser_dialect_multi_insert_column_t *column)
{
	if (column == NULL) {
		return;
	}
	free(column->name);
	free(column->sql);
	memset(column, 0, sizeof(*column));
}

static void sqlparser_oracle_value_clear(sqlparser_dialect_multi_insert_value_t *value)
{
	if (value == NULL) {
		return;
	}
	free(value->public_sql);
	free(value->parser_sql);
	free(value->literal_string_value);
	free(value->literal_float_value);
	memset(value, 0, sizeof(*value));
}

static void sqlparser_oracle_compact_values_clear(
	sqlparser_oracle_compact_value_t *values, size_t count)
{
	size_t index;
	for (index = 0U; index < count; index++) free(values[index].public_sql);
	free(values);
}

static void sqlparser_oracle_multi_insert_branch_clear(sqlparser_dialect_multi_insert_branch_t *branch)
{
	size_t index;

	if (branch == NULL) {
		return;
	}
	if (branch->oracle_header_text_block != NULL) {
		free(branch->oracle_header_text_block);
	} else {
		sqlparser_oracle_relation_clear(&branch->relation);
		for (index = 0U; index < branch->column_count; index++) {
			sqlparser_oracle_column_clear(&branch->columns[index]);
		}
	}
	free(branch->columns);
	if (branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
		sqlparser_oracle_compact_values_clear(branch->oracle_compact_cells, branch->cell_count);
	} else {
		for (index = 0U; index < branch->cell_count; index++) {
			sqlparser_oracle_value_clear(&branch->cells[index]);
		}
		free(branch->cells);
	}
	free(branch->condition_public_sql);
	free(branch->condition_parser_sql);
	memset(branch, 0, sizeof(*branch));
}

static void sqlparser_oracle_multi_insert_destroy(sqlparser_dialect_multi_insert_t *multi)
{
	size_t branch_index;

	if (multi == NULL) {
		return;
	}
	for (branch_index = 0U; branch_index < multi->branch_count; branch_index++) {
		sqlparser_oracle_multi_insert_branch_clear(&multi->branches[branch_index]);
	}
	free(multi->branches);
	free(multi->source_public_sql);
	free(multi->source_parser_sql);
	free(multi->oracle_spans);
	free(multi->oracle_pending_ids);
	free(multi);
}

static sqlparser_status_t sqlparser_oracle_buffer_finish(
	sqlparser_oracle_buffer_t *buffer,
	sqlparser_error_t *out_error)
{
	if (buffer == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"buffer must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	return sqlparser_oracle_buffer_reserve(buffer, 0U, out_error);
}

static sqlparser_status_t sqlparser_oracle_buffer_reserve_input_length(
	sqlparser_oracle_buffer_t *buffer,
	size_t input_len,
	sqlparser_error_t *out_error)
{
	char *next;
	size_t required;

	if (buffer == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"buffer must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (input_len == (size_t)-1) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	required = input_len + 1U;
	if (required <= buffer->capacity) {
		return SQLPARSER_STATUS_OK;
	}

	next = (char *)realloc(buffer->data, required);
	if (next == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	buffer->data = next;
	buffer->capacity = required;
	buffer->data[buffer->len] = '\0';
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_buffer_reserve_input(
	sqlparser_oracle_buffer_t *buffer,
	const char *input,
	sqlparser_error_t *out_error)
{
	/* Preserve the original invalid-buffer check before reading input. */
	if (buffer == NULL)
		return sqlparser_oracle_buffer_reserve_input_length(buffer, 0U, out_error);
	return sqlparser_oracle_buffer_reserve_input_length(
		buffer, input != NULL ? strlen(input) : 0U, out_error);
}

static void sqlparser_oracle_state_destroy(void *state)
{
	sqlparser_oracle_state_t *oracle_state;
	size_t index;

	oracle_state = (sqlparser_oracle_state_t *)state;
	if (oracle_state == NULL) {
		return;
	}

	for (index = 0U; index < oracle_state->bind_count; index++) {
		free(oracle_state->bind_names[index]);
	}
	free(oracle_state->bind_names);
	sqlparser_dialect_prepared_binds_clear(
		&oracle_state->prepared_binds);
	sqlparser_dialect_national_literals_clear(
		&oracle_state->national_literals);
	sqlparser_dialect_minuses_clear(&oracle_state->minuses);
	for (index = 0U; index < oracle_state->dblink_count; index++) {
		sqlparser_oracle_dblink_relation_clear(
			&oracle_state->dblink_relations[index]);
	}
	free(oracle_state->dblink_relations);
	sqlparser_oracle_multi_insert_destroy(oracle_state->multi_insert);
	sqlparser_dialect_returning_into_state_clear(
		&oracle_state->returning_into);
	free(oracle_state);
}

static sqlparser_status_t sqlparser_oracle_state_new(
	sqlparser_oracle_state_t **out_state,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_state_t *state;

	if (out_state == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"out_state must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	state = (sqlparser_oracle_state_t *)calloc(1U, sizeof(*state));
	if (state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	*out_state = state;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_store_national_literal(
	sqlparser_oracle_state_t *state,
	const char *literal,
	size_t len,
	size_t ordinal,
	sqlparser_error_t *out_error)
{
	return state != NULL ?
		sqlparser_dialect_national_literals_append(
			&state->national_literals,
			literal,
			len,
			ordinal,
			out_error) :
		SQLPARSER_STATUS_INVALID_ARGUMENT;
}

static const sqlparser_dialect_national_literal_t *sqlparser_oracle_national_literal_find(
	const sqlparser_oracle_state_t *state,
	size_t ordinal,
	const char *sql,
	size_t start,
	size_t end)
{
	return state != NULL ?
		sqlparser_dialect_national_literals_find(
			&state->national_literals,
			ordinal,
			sql,
			start,
			end) : NULL;
}

static size_t sqlparser_oracle_identifier_token_end(const char *sql, size_t start)
{
	size_t pos;

	if (sql == NULL || sql[start] == '\0') {
		return start;
	}
	if (sql[start] == '"') {
		pos = start + 1U;
		while (sql[pos] != '\0') {
			if (sql[pos] == '"') {
				if (sql[pos + 1U] == '"') {
					pos += 2U;
					continue;
				}
				return pos + 1U;
			}
			pos++;
		}
		return start;
	}
	if (!sqlparser_oracle_is_ident_start((unsigned char)sql[start])) {
		return start;
	}
	pos = start + 1U;
	while (sqlparser_oracle_is_ident_char((unsigned char)sql[pos])) {
		pos++;
	}
	return pos;
}

static sqlparser_status_t sqlparser_oracle_identifier_unquote(
	const char *sql,
	size_t start,
	size_t end,
	char **out_name,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	size_t pos;

	if (out_name == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "identifier output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_name = NULL;
	if (sql == NULL || start >= end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "identifier must not be empty");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (sql[start] != '"') {
		*out_name = sqlparser_strndup(sql + start, end - start);
		if (*out_name == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		return SQLPARSER_STATUS_OK;
	}

	memset(&out, 0, sizeof(out));
	pos = start + 1U;
	while (pos + 1U <= end && sql[pos] != '\0') {
		if (sql[pos] == '"') {
			if (pos + 1U < end && sql[pos + 1U] == '"') {
				if (sqlparser_oracle_buffer_append_char(&out, '"', out_error) != SQLPARSER_STATUS_OK) {
					sqlparser_oracle_buffer_release(&out);
					return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
				}
				pos += 2U;
				continue;
			}
			break;
		}
		if (sqlparser_oracle_buffer_append_char(&out, sql[pos], out_error) != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		pos++;
	}
	if (sqlparser_oracle_buffer_finish(&out, out_error) != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
	}
	*out_name = sqlparser_oracle_buffer_take(&out);
	return SQLPARSER_STATUS_OK;
}

static const sqlparser_oracle_dblink_relation_t *sqlparser_oracle_state_find_dblink_relation(
	const sqlparser_oracle_state_t *state,
	const char *parser_object_name)
{
	size_t index;

	if (state == NULL || parser_object_name == NULL) {
		return NULL;
	}
	for (index = 0U; index < state->dblink_count; index++) {
		if (state->dblink_relations[index].parser_object_name != NULL &&
		    strcmp(state->dblink_relations[index].parser_object_name, parser_object_name) == 0) {
			return &state->dblink_relations[index];
		}
	}
	return NULL;
}

static sqlparser_status_t sqlparser_oracle_state_append_dblink_relation(
	sqlparser_oracle_state_t *state,
	const char *parser_object_name,
	const char *public_object_name,
	const char *public_link_name,
	const char *public_object_sql,
	size_t public_object_sql_len,
	const char *public_link_sql,
	size_t public_link_sql_len,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_dblink_relation_t copy;
	sqlparser_oracle_dblink_relation_t *next;
	sqlparser_oracle_dblink_relation_t *relation;
	size_t next_capacity;

	if (state == NULL || parser_object_name == NULL || public_object_name == NULL ||
	    public_link_name == NULL || public_object_sql == NULL || public_link_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "database link relation arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(&copy, 0, sizeof(copy));
	copy.parser_object_name = sqlparser_strdup(parser_object_name);
	copy.public_object_name = sqlparser_strdup(public_object_name);
	copy.public_link_name = sqlparser_strdup(public_link_name);
	copy.public_object_sql = sqlparser_strndup(
		public_object_sql, public_object_sql_len);
	copy.public_link_sql = sqlparser_strndup(
		public_link_sql, public_link_sql_len);
	if (copy.parser_object_name == NULL || copy.public_object_name == NULL ||
	    copy.public_link_name == NULL || copy.public_object_sql == NULL ||
	    copy.public_link_sql == NULL) {
		sqlparser_oracle_dblink_relation_clear(&copy);
		sqlparser_error_set_message(
			out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	if (state->dblink_count == state->dblink_capacity) {
		next_capacity = state->dblink_capacity == 0U ? 4U : state->dblink_capacity * 2U;
		if (next_capacity < state->dblink_capacity) {
			sqlparser_oracle_dblink_relation_clear(&copy);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		next = (sqlparser_oracle_dblink_relation_t *)realloc(
			state->dblink_relations,
			next_capacity * sizeof(*next));
		if (next == NULL) {
			sqlparser_oracle_dblink_relation_clear(&copy);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		state->dblink_relations = next;
		state->dblink_capacity = next_capacity;
	}

	relation = &state->dblink_relations[state->dblink_count];
	*relation = copy;
	state->dblink_count++;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_oracle_public_identifier_is_empty(
	const char *sql,
	size_t start,
	size_t end)
{
	return sql == NULL || start >= end || (sql[start] == '"' && end == start + 2U);
}

static sqlparser_status_t sqlparser_oracle_try_copy_database_link_relation(
	const char *input_sql,
	size_t *index,
	sqlparser_oracle_buffer_t *out,
	sqlparser_oracle_state_t *state,
	sqlparser_error_t *out_error)
{
	char marker[64];
	char *object_name;
	char *link_name;
	size_t start;
	size_t pos;
	size_t part_start[4];
	size_t part_end[4];
	size_t part_count;
	size_t at_pos;
	size_t link_start;
	size_t link_end;
	int marker_len;
	sqlparser_status_t status;

	if (input_sql == NULL || index == NULL || out == NULL || state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "database link scan arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	start = *index;
	pos = start;
	part_count = 0U;
	for (;;) {
		size_t ident_start;
		size_t ident_end;

		if (part_count >= sizeof(part_start) / sizeof(part_start[0])) {
			return SQLPARSER_STATUS_OK;
		}
		ident_start = pos;
		ident_end = sqlparser_oracle_identifier_token_end(input_sql, ident_start);
		if (ident_end == ident_start ||
		    sqlparser_oracle_public_identifier_is_empty(input_sql, ident_start, ident_end)) {
			return SQLPARSER_STATUS_OK;
		}
		part_start[part_count] = ident_start;
		part_end[part_count] = ident_end;
		part_count++;
		pos = ident_end;
		if (input_sql[pos] != '.') {
			break;
		}
		pos++;
	}
	if (input_sql[pos] != '@') {
		return SQLPARSER_STATUS_OK;
	}

	at_pos = pos;
	link_start = at_pos + 1U;
	link_end = sqlparser_oracle_identifier_token_end(input_sql, link_start);
	if (link_end == link_start ||
	    sqlparser_oracle_public_identifier_is_empty(input_sql, link_start, link_end)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "invalid Oracle database link name");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	if (state->next_dblink_id == SIZE_MAX) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"database link marker range is exhausted");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	state->next_dblink_id++;
	marker_len = snprintf(
		marker,
		sizeof(marker),
		"sqlparser_oracle_dblink_%zu",
		state->next_dblink_id);
	if (marker_len <= 0 || (size_t)marker_len >= sizeof(marker)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "database link marker is too long");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}

	object_name = NULL;
	link_name = NULL;
	status = sqlparser_oracle_identifier_unquote(
		input_sql,
		part_start[part_count - 1U],
		part_end[part_count - 1U],
		&object_name,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_identifier_unquote(input_sql, link_start, link_end, &link_name, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		free(object_name);
		free(link_name);
		return status;
	}

	status = sqlparser_oracle_state_append_dblink_relation(
		state,
		marker,
		object_name,
		link_name,
		input_sql + part_start[part_count - 1U],
		part_end[part_count - 1U] - part_start[part_count - 1U],
		input_sql + link_start,
		link_end - link_start,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_mem(
			out,
			input_sql + start,
			part_start[part_count - 1U] - start,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(out, marker, out_error);
	}
	free(object_name);
	free(link_name);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	*index = link_end;
	return SQLPARSER_STATUS_OK;
}

int sqlparser_oracle_state_has_multi_insert(const void *state)
{
	const sqlparser_oracle_state_t *oracle_state;

	oracle_state = (const sqlparser_oracle_state_t *)state;
	return oracle_state != NULL &&
		oracle_state->multi_insert != NULL &&
		oracle_state->multi_insert->mode != SQLPARSER_DIALECT_MULTI_INSERT_NONE;
}

const sqlparser_dialect_multi_insert_t *sqlparser_oracle_state_multi_insert(const void *state)
{
	const sqlparser_oracle_state_t *oracle_state;

	oracle_state = (const sqlparser_oracle_state_t *)state;
	return oracle_state != NULL ? oracle_state->multi_insert : NULL;
}

const sqlparser_dialect_returning_into_state_t *
sqlparser_oracle_state_returning_into(const void *state)
{
	const sqlparser_oracle_state_t *oracle_state;

	oracle_state = (const sqlparser_oracle_state_t *)state;
	return oracle_state != NULL ? &oracle_state->returning_into : NULL;
}

static int sqlparser_oracle_is_ident_start(unsigned char c)
{
	return isalpha(c) || c == '_';
}

static int sqlparser_oracle_is_ident_char(unsigned char c)
{
	return isalnum(c) || c == '_' || c == '$' || c == '#';
}

static int sqlparser_oracle_is_word_boundary(const char *text, size_t pos, size_t len)
{
	unsigned char prev;
	unsigned char next;

	prev = pos == 0U ? 0U : (unsigned char)text[pos - 1U];
	next = text[pos + len] == '\0' ? 0U : (unsigned char)text[pos + len];
	return !sqlparser_oracle_is_ident_char(prev) && !sqlparser_oracle_is_ident_char(next);
}

static int sqlparser_oracle_ascii_word_equal(const char *text, size_t pos, const char *word)
{
	size_t index;
	size_t len;

	if (text == NULL || word == NULL) {
		return 0;
	}

	len = strlen(word);
	for (index = 0U; index < len; index++) {
		if (text[pos + index] == '\0') {
			return 0;
		}
		if (tolower((unsigned char)text[pos + index]) != tolower((unsigned char)word[index])) {
			return 0;
		}
	}

	return sqlparser_oracle_is_word_boundary(text, pos, len);
}

static size_t sqlparser_oracle_skip_quoted_or_comment_span(
	const char *sql,
	size_t index);

static size_t sqlparser_oracle_skip_hierarchy_trivia(
	const char *input,
	size_t pos)
{
	size_t next;

	for (;;) {
		while (isspace((unsigned char)input[pos])) {
			pos++;
		}
		if (!((input[pos] == '-' && input[pos + 1U] == '-') ||
		      (input[pos] == '/' && input[pos + 1U] == '*'))) {
			return pos;
		}
		next = sqlparser_oracle_skip_quoted_or_comment_span(input, pos);
		if (next <= pos) {
			return pos;
		}
		pos = next;
	}
}

static const char *sqlparser_oracle_hierarchy_internal_keyword(
	const char *input,
	size_t pos,
	size_t *out_source_length)
{
	size_t next;

	if (sqlparser_oracle_ascii_word_equal(input, pos, "connect_by_root")) {
		*out_source_length = strlen("connect_by_root");
		return SQLPARSER_INTERNAL_HIERARCHY_CONNECT_BY_ROOT;
	}
	if (sqlparser_oracle_ascii_word_equal(input, pos, "connect")) {
		next = sqlparser_oracle_skip_hierarchy_trivia(
			input,
			pos + strlen("connect"));
		if (sqlparser_oracle_ascii_word_equal(input, next, "by")) {
			*out_source_length = strlen("connect");
			return SQLPARSER_INTERNAL_HIERARCHY_CONNECT_BY;
		}
	}
	if (sqlparser_oracle_ascii_word_equal(input, pos, "start")) {
		next = sqlparser_oracle_skip_hierarchy_trivia(
			input,
			pos + strlen("start"));
		if (sqlparser_oracle_ascii_word_equal(input, next, "with")) {
			*out_source_length = strlen("start");
			return SQLPARSER_INTERNAL_HIERARCHY_START_WITH;
		}
	}
	if (sqlparser_oracle_ascii_word_equal(input, pos, "nocycle")) {
		*out_source_length = strlen("nocycle");
		return SQLPARSER_INTERNAL_HIERARCHY_NOCYCLE;
	}
	if (sqlparser_oracle_ascii_word_equal(input, pos, "prior")) {
		*out_source_length = strlen("prior");
		return SQLPARSER_INTERNAL_HIERARCHY_PRIOR;
	}
	*out_source_length = 0U;
	return NULL;
}

static size_t sqlparser_oracle_trim_left(const char *text, size_t start, size_t end)
{
	while (start < end && isspace((unsigned char)text[start])) {
		start++;
	}
	return start;
}

static size_t sqlparser_oracle_trim_right(const char *text, size_t start, size_t end)
{
	(void)start;
	while (end > start && isspace((unsigned char)text[end - 1U])) {
		end--;
	}
	return end;
}

static size_t sqlparser_oracle_q_quote_prefix_len(const char *text)
{
	if (text == NULL) {
		return 0U;
	}
	if ((text[0] == 'q' || text[0] == 'Q') && text[1] == '\'') {
		return 1U;
	}
	if ((text[0] == 'n' || text[0] == 'N') &&
	    (text[1] == 'q' || text[1] == 'Q') &&
	    text[2] == '\'') {
		return 2U;
	}

	return 0U;
}

static int sqlparser_oracle_is_prefixed_string_literal(const char *text)
{
	return text != NULL &&
		(text[0] == 'n' || text[0] == 'N' || text[0] == 'u' || text[0] == 'U') &&
		text[1] == '\'';
}

static int sqlparser_oracle_copy_quoted_or_comment(
	const char *sql,
	size_t *index,
	sqlparser_oracle_buffer_t *out,
	sqlparser_error_t *out_error)
{
	char quote;
	size_t end;
	size_t pos;

	end = sqlparser_oracle_skip_dollar_quoted_span(sql, *index);
	if (end > *index) {
		if (sqlparser_oracle_buffer_append_mem(
			    out,
			    sql + *index,
			    end - *index,
			    out_error) != SQLPARSER_STATUS_OK) {
			return -1;
		}
		*index = end;
		return 1;
	}

	quote = sql[*index];
	if (quote == '\'' || quote == '"') {
		pos = *index;
		if (sqlparser_oracle_buffer_append_char(out, sql[pos], out_error) != SQLPARSER_STATUS_OK) {
			return -1;
		}
		pos++;
		while (sql[pos] != '\0') {
			if (sqlparser_oracle_buffer_append_char(out, sql[pos], out_error) != SQLPARSER_STATUS_OK) {
				return -1;
			}
			if (sql[pos] == quote) {
				if (sql[pos + 1U] == quote) {
					pos++;
					if (sqlparser_oracle_buffer_append_char(out, sql[pos], out_error) !=
					    SQLPARSER_STATUS_OK) {
						return -1;
					}
				} else {
					pos++;
					break;
				}
			}
			pos++;
		}
		*index = pos;
		return 1;
	}

	if (sql[*index] == '-' && sql[*index + 1U] == '-') {
		pos = *index;
		while (sql[pos] != '\0') {
			if (sqlparser_oracle_buffer_append_char(out, sql[pos], out_error) != SQLPARSER_STATUS_OK) {
				return -1;
			}
			if (sql[pos] == '\n') {
				pos++;
				break;
			}
			pos++;
		}
		*index = pos;
		return 1;
	}

	if (sql[*index] == '/' && sql[*index + 1U] == '*') {
		pos = *index;
		while (sql[pos] != '\0') {
			if (sqlparser_oracle_buffer_append_char(out, sql[pos], out_error) != SQLPARSER_STATUS_OK) {
				return -1;
			}
			if (sql[pos] == '*' && sql[pos + 1U] == '/') {
				pos++;
				if (sqlparser_oracle_buffer_append_char(out, sql[pos], out_error) !=
				    SQLPARSER_STATUS_OK) {
					return -1;
				}
				pos++;
				break;
			}
			pos++;
		}
		*index = pos;
		return 1;
	}

	return 0;
}

static sqlparser_status_t sqlparser_oracle_copy_prefixed_string_literal(
	const char *input,
	size_t *index,
	sqlparser_oracle_buffer_t *out,
	sqlparser_error_t *out_error)
{
	size_t literal_index;
	int copied;

	if (!sqlparser_oracle_is_prefixed_string_literal(input + *index)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "invalid Oracle national string literal");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	literal_index = *index + 1U;
	copied = sqlparser_oracle_copy_quoted_or_comment(input, &literal_index, out, out_error);
	if (copied < 0) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
	}
	if (copied == 0) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "unterminated Oracle national string literal");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	*index = literal_index;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_mask_non_code(
	const char *sql,
	char **out_masked,
	sqlparser_error_t *out_error)
{
	char *masked;
	size_t len;
	size_t index;

	len = strlen(sql);
	masked = sqlparser_strndup(sql, len);
	if (masked == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	for (index = 0U; index < len; index++) {
		size_t q_prefix_len;

		q_prefix_len = sqlparser_oracle_q_quote_prefix_len(masked + index);
		if (q_prefix_len > 0U) {
			char open_delim;
			char close_delim;
			size_t prefix_pos;

			for (prefix_pos = 0U; prefix_pos <= q_prefix_len; prefix_pos++) {
				masked[index + prefix_pos] = ' ';
			}
			index += q_prefix_len + 1U;
			if (index >= len) {
				break;
			}
			open_delim = masked[index];
			close_delim = open_delim;
			if (open_delim == '[') {
				close_delim = ']';
			} else if (open_delim == '{') {
				close_delim = '}';
			} else if (open_delim == '(') {
				close_delim = ')';
			} else if (open_delim == '<') {
				close_delim = '>';
			}
			masked[index] = ' ';
			index++;
			while (index < len) {
				if (masked[index] == close_delim && masked[index + 1U] == '\'') {
					masked[index] = ' ';
					masked[index + 1U] = ' ';
					index++;
					break;
				}
				masked[index] = ' ';
				index++;
			}
		} else if (masked[index] == '\'') {
			index++;
			while (index < len) {
				if (masked[index] == '\'' && masked[index + 1U] == '\'') {
					masked[index] = ' ';
					masked[index + 1U] = ' ';
					index += 2U;
					continue;
				}
				if (masked[index] == '\'') {
					break;
				}
				masked[index] = ' ';
				index++;
			}
		} else if (masked[index] == '"') {
			index++;
			while (index < len) {
				if (masked[index] == '"' && masked[index + 1U] == '"') {
					masked[index] = ' ';
					masked[index + 1U] = ' ';
					index += 2U;
					continue;
				}
				if (masked[index] == '"') {
					break;
				}
				masked[index] = ' ';
				index++;
			}
		} else if (masked[index] == '-' && masked[index + 1U] == '-') {
			while (index < len && masked[index] != '\n') {
				masked[index] = ' ';
				index++;
			}
		} else if (masked[index] == '/' && masked[index + 1U] == '*') {
			masked[index] = ' ';
			masked[index + 1U] = ' ';
			index += 2U;
			while (index < len) {
				if (masked[index] == '*' && masked[index + 1U] == '/') {
					masked[index] = ' ';
					masked[index + 1U] = ' ';
					index++;
					break;
				}
				masked[index] = ' ';
				index++;
			}
		}
	}

	for (index = 0U; index < len; index++) {
		masked[index] = (char)tolower((unsigned char)masked[index]);
	}

	*out_masked = masked;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_oracle_contains_phrase(const char *masked, const char *phrase)
{
	size_t phrase_len;
	size_t last_phrase_pos;
	int needs_left_boundary;
	int needs_right_boundary;
	size_t pos;

	if (masked == NULL || phrase == NULL || phrase[0] == '\0') {
		return 0;
	}

	phrase_len = strlen(phrase);
	last_phrase_pos = phrase_len;
	while (last_phrase_pos > 0U && isspace((unsigned char)phrase[last_phrase_pos - 1U])) {
		last_phrase_pos--;
	}
	if (last_phrase_pos == 0U) {
		return 0;
	}

	needs_left_boundary = sqlparser_oracle_is_ident_char((unsigned char)phrase[0]);
	needs_right_boundary = sqlparser_oracle_is_ident_char((unsigned char)phrase[last_phrase_pos - 1U]);

	for (pos = 0U; masked[pos] != '\0'; pos++) {
		size_t text_pos;
		size_t phrase_pos;
		int matched;

		if (needs_left_boundary && pos > 0U &&
		    sqlparser_oracle_is_ident_char((unsigned char)masked[pos - 1U])) {
			continue;
		}

		text_pos = pos;
		phrase_pos = 0U;
		matched = 1;
		while (phrase[phrase_pos] != '\0') {
			if (isspace((unsigned char)phrase[phrase_pos])) {
				int saw_space;

				saw_space = 0;
				while (isspace((unsigned char)phrase[phrase_pos])) {
					phrase_pos++;
				}
				while (isspace((unsigned char)masked[text_pos])) {
					saw_space = 1;
					text_pos++;
				}
				if (!saw_space) {
					matched = 0;
					break;
				}
				continue;
			}
			if (masked[text_pos] != phrase[phrase_pos]) {
				matched = 0;
				break;
			}
			text_pos++;
			phrase_pos++;
		}

		if (matched &&
		    (!needs_right_boundary || !sqlparser_oracle_is_ident_char((unsigned char)masked[text_pos]))) {
			return 1;
		}
	}

	return 0;
}

static int sqlparser_oracle_raw_contains_word_span(const char *sql, const char *word, size_t word_len)
{
	size_t pos;

	if (sql == NULL || word == NULL || word_len == 0U) {
		return 0;
	}

	for (pos = 0U; sql[pos] != '\0'; pos++) {
		size_t index;

		if (pos > 0U && sqlparser_oracle_is_ident_char((unsigned char)sql[pos - 1U])) {
			continue;
		}

		for (index = 0U; index < word_len; index++) {
			if (sql[pos + index] == '\0') {
				break;
			}
			if (tolower((unsigned char)sql[pos + index]) !=
			    tolower((unsigned char)word[index])) {
				break;
			}
		}
		if (index == word_len &&
		    !sqlparser_oracle_is_ident_char((unsigned char)sql[pos + word_len])) {
			return 1;
		}
	}

	return 0;
}

static int sqlparser_oracle_raw_contains_word(const char *sql, const char *word)
{
	return sqlparser_oracle_raw_contains_word_span(sql, word, word != NULL ? strlen(word) : 0U);
}

static int sqlparser_oracle_raw_may_contain_phrase(const char *sql, const char *phrase)
{
	size_t pos;
	int saw_token;

	if (sql == NULL || phrase == NULL) {
		return 0;
	}

	pos = 0U;
	saw_token = 0;
	while (phrase[pos] != '\0') {
		size_t start;
		size_t len;

		while (phrase[pos] != '\0' &&
		       !sqlparser_oracle_is_ident_char((unsigned char)phrase[pos])) {
			pos++;
		}
		start = pos;
		while (phrase[pos] != '\0' &&
		       sqlparser_oracle_is_ident_char((unsigned char)phrase[pos])) {
			pos++;
		}
		len = pos - start;
		if (len == 0U) {
			continue;
		}

		saw_token = 1;
		if (!sqlparser_oracle_raw_contains_word_span(sql, phrase + start, len)) {
			return 0;
		}
	}

	return saw_token;
}

static int sqlparser_oracle_starts_with_word(const char *masked, const char *word)
{
	size_t pos;

	if (masked == NULL || word == NULL) {
		return 0;
	}

	pos = 0U;
	while (isspace((unsigned char)masked[pos])) {
		pos++;
	}

	return sqlparser_oracle_ascii_word_equal(masked, pos, word);
}

static sqlparser_status_t sqlparser_oracle_reject_unsupported(
	const char *sql,
	sqlparser_error_t *out_error)
{
	static const char *const unsupported_phrases[] = {
		"log errors",
		"pivot",
		"unpivot",
		"match_recognize",
		"model",
		"as of scn",
		"as of timestamp",
		"versions between",
		"create package",
		"create or replace package",
		"create procedure",
		"create or replace procedure",
		"create function",
		"create or replace function",
		"create trigger",
		"create or replace trigger",
		"alter session",
		"alter system",
		"database link",
	};
	char *masked;
	sqlparser_status_t status;
	size_t index;
	int needs_mask;

	needs_mask =
		sqlparser_oracle_raw_contains_word(sql, "begin") ||
		sqlparser_oracle_raw_contains_word(sql, "declare") ||
		strstr(sql, "(+)") != NULL;
	for (index = 0U; !needs_mask &&
	     index < sizeof(unsupported_phrases) / sizeof(unsupported_phrases[0]); index++) {
		if (sqlparser_oracle_raw_may_contain_phrase(sql, unsupported_phrases[index])) {
			needs_mask = 1;
		}
	}
	if (!needs_mask) {
		return SQLPARSER_STATUS_OK;
	}

	masked = NULL;
	status = sqlparser_oracle_mask_non_code(sql, &masked, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	if (sqlparser_oracle_starts_with_word(masked, "begin") ||
	    sqlparser_oracle_starts_with_word(masked, "declare")) {
		free(masked);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"unsupported Oracle syntax: PL/SQL block");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}

	if (strstr(masked, "(+)") != NULL) {
		free(masked);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"unsupported Oracle syntax: legacy outer join operator (+)");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}

	for (index = 0U; index < sizeof(unsupported_phrases) / sizeof(unsupported_phrases[0]); index++) {
		if (sqlparser_oracle_contains_phrase(masked, unsupported_phrases[index])) {
			char message[256];

			(void)snprintf(
				message,
				sizeof(message),
				"unsupported Oracle syntax: %s",
				unsupported_phrases[index]);
			free(masked);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, message);
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
	}

	free(masked);
	return SQLPARSER_STATUS_OK;
}

static size_t sqlparser_oracle_session_value_token_end(
	const char *input_sql,
	size_t start,
	size_t end,
	sqlparser_error_t *out_error);

static size_t sqlparser_oracle_identifier_token_end_bounded(
	const char *sql,
	size_t start,
	size_t end);

static sqlparser_status_t sqlparser_oracle_preprocess_alter_session_switch(
	const char *input_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	const char *sentinel_name;
	size_t start;
	size_t end;
	size_t pos;
	size_t param_start;
	size_t param_end;
	size_t value_start;
	size_t value_end;
	size_t service_start;
	size_t service_end;
	int has_service;
	int is_generic_session_param;
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (input_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	start = sqlparser_oracle_trim_left(input_sql, 0U, strlen(input_sql));
	end = sqlparser_oracle_trim_right(input_sql, start, strlen(input_sql));
	if (end > start && input_sql[end - 1U] == ';') {
		end--;
		end = sqlparser_oracle_trim_right(input_sql, start, end);
	}
	pos = start;
	if (!sqlparser_oracle_ascii_word_equal(input_sql, pos, "alter")) {
		return SQLPARSER_STATUS_OK;
	}
	pos = sqlparser_oracle_trim_left(input_sql, pos + strlen("alter"), end);
	if (!sqlparser_oracle_ascii_word_equal(input_sql, pos, "session")) {
		return SQLPARSER_STATUS_OK;
	}
	pos = sqlparser_oracle_trim_left(input_sql, pos + strlen("session"), end);
	if (!sqlparser_oracle_ascii_word_equal(input_sql, pos, "set")) {
		return SQLPARSER_STATUS_OK;
	}
	pos = sqlparser_oracle_trim_left(input_sql, pos + strlen("set"), end);
	param_start = pos;
	while (pos < end && sqlparser_oracle_is_ident_char((unsigned char)input_sql[pos])) {
		pos++;
	}
	param_end = pos;
	if (param_start == param_end) {
		return SQLPARSER_STATUS_OK;
	}

	sentinel_name = NULL;
	is_generic_session_param = 0;
	if (param_end - param_start == strlen("current_schema") &&
	    sqlparser_oracle_ascii_word_equal(input_sql, param_start, "current_schema")) {
		sentinel_name = SQLPARSER_INTERNAL_CURRENT_SCHEMA;
	} else if (param_end - param_start == strlen("container") &&
	           sqlparser_oracle_ascii_word_equal(input_sql, param_start, "container")) {
		sentinel_name = SQLPARSER_INTERNAL_CURRENT_DATABASE;
	} else {
		is_generic_session_param = 1;
	}

	pos = sqlparser_oracle_trim_left(input_sql, pos, end);
	if (pos >= end || input_sql[pos] != '=') {
		return SQLPARSER_STATUS_OK;
	}
	pos++;
	value_start = sqlparser_oracle_trim_left(input_sql, pos, end);
	value_end = sqlparser_oracle_session_value_token_end(input_sql, value_start, end, out_error);
	if (value_end == 0U) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_PARSE_ERROR;
	}
	if (value_start >= value_end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "ALTER SESSION SET requires a value");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	if (!is_generic_session_param &&
	    (input_sql[value_start] == '\'' ||
	     sqlparser_oracle_identifier_token_end_bounded(input_sql, value_start, end) != value_end)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "ALTER SESSION schema or container requires an identifier");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	has_service = 0;
	service_start = 0U;
	service_end = 0U;
	pos = sqlparser_oracle_trim_left(input_sql, value_end, end);
	if (pos < end) {
		if (is_generic_session_param ||
		    strcmp(sentinel_name, SQLPARSER_INTERNAL_CURRENT_DATABASE) != 0 ||
		    !sqlparser_oracle_ascii_word_equal(input_sql, pos, "service")) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "unsupported ALTER SESSION SET suffix");
			return SQLPARSER_STATUS_PARSE_ERROR;
		}
		pos = sqlparser_oracle_trim_left(input_sql, pos + strlen("service"), end);
		if (pos >= end || input_sql[pos] != '=') {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "ALTER SESSION SET CONTAINER SERVICE requires '='");
			return SQLPARSER_STATUS_PARSE_ERROR;
		}
		pos++;
		service_start = sqlparser_oracle_trim_left(input_sql, pos, end);
		service_end = sqlparser_oracle_session_value_token_end(input_sql, service_start, end, out_error);
		if (service_end == 0U) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_PARSE_ERROR;
		}
		if (service_start >= service_end) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "ALTER SESSION SET CONTAINER SERVICE requires a value");
			return SQLPARSER_STATUS_PARSE_ERROR;
		}
		if (input_sql[service_start] == '\'' ||
		    sqlparser_oracle_identifier_token_end_bounded(input_sql, service_start, end) != service_end) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "ALTER SESSION SET CONTAINER SERVICE requires an identifier");
			return SQLPARSER_STATUS_PARSE_ERROR;
		}
		pos = sqlparser_oracle_trim_left(input_sql, service_end, end);
		if (pos != end) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "unsupported ALTER SESSION SET CONTAINER suffix");
			return SQLPARSER_STATUS_PARSE_ERROR;
		}
		has_service = 1;
	}

	memset(&out, 0, sizeof(out));
	status = sqlparser_oracle_buffer_append_cstr(&out, "SET ", out_error);
	if (status == SQLPARSER_STATUS_OK && is_generic_session_param) {
		status = sqlparser_oracle_buffer_append_char(&out, '"', out_error);
	}
	if (status == SQLPARSER_STATUS_OK && is_generic_session_param) {
		status = sqlparser_oracle_buffer_append_cstr(
			&out,
			SQLPARSER_INTERNAL_ORACLE_SESSION_PARAM_PREFIX,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK && is_generic_session_param) {
		status = sqlparser_oracle_buffer_append_mem(
			&out,
			input_sql + param_start,
			param_end - param_start,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK && is_generic_session_param) {
		status = sqlparser_oracle_buffer_append_char(&out, '"', out_error);
	}
	if (status == SQLPARSER_STATUS_OK && !is_generic_session_param) {
		status = sqlparser_oracle_buffer_append_cstr(&out, sentinel_name, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, " = ", out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_mem(
			&out,
			input_sql + value_start,
			value_end - value_start,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK && has_service) {
		status = sqlparser_oracle_buffer_append_cstr(&out, ", ", out_error);
	}
	if (status == SQLPARSER_STATUS_OK && has_service) {
		status = sqlparser_oracle_buffer_append_mem(
			&out,
			input_sql + service_start,
			service_end - service_start,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}

	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_append_internal_string_literal(
	sqlparser_oracle_buffer_t *out,
	const char *input_sql,
	size_t start,
	size_t end,
	sqlparser_error_t *out_error)
{
	size_t pos;
	sqlparser_status_t status;

	status = sqlparser_oracle_buffer_append_char(out, '\'', out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	for (pos = start; pos < end; pos++) {
		if (input_sql[pos] == '\'') {
			status = sqlparser_oracle_buffer_append_cstr(out, "''", out_error);
		} else {
			status = sqlparser_oracle_buffer_append_char(out, input_sql[pos], out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
	}
	return sqlparser_oracle_buffer_append_char(out, '\'', out_error);
}

static sqlparser_status_t sqlparser_oracle_preprocess_execute_immediate(
	const char *input_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	size_t start;
	size_t end;
	size_t pos;
	size_t value_start;
	size_t value_end;
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (input_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	start = sqlparser_oracle_trim_left(input_sql, 0U, strlen(input_sql));
	end = sqlparser_oracle_trim_right(input_sql, start, strlen(input_sql));
	if (end > start && input_sql[end - 1U] == ';') {
		end--;
		end = sqlparser_oracle_trim_right(input_sql, start, end);
	}
	if (!sqlparser_oracle_ascii_word_equal(input_sql, start, "execute")) {
		return SQLPARSER_STATUS_OK;
	}
	pos = sqlparser_oracle_trim_left(input_sql, start + strlen("execute"), end);
	if (!sqlparser_oracle_ascii_word_equal(input_sql, pos, "immediate")) {
		return SQLPARSER_STATUS_OK;
	}
	value_start = sqlparser_oracle_trim_left(input_sql, pos + strlen("immediate"), end);
	value_end = sqlparser_oracle_trim_right(input_sql, value_start, end);
	if (value_start >= value_end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "EXECUTE IMMEDIATE requires SQL text");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	memset(&out, 0, sizeof(out));
	status = sqlparser_oracle_buffer_append_cstr(&out, "SET ", out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, SQLPARSER_INTERNAL_ORACLE_EXECUTE_IMMEDIATE, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, " TO ", out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_append_internal_string_literal(&out, input_sql, value_start, value_end, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}
	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static size_t sqlparser_oracle_session_value_token_end(
	const char *input_sql,
	size_t start,
	size_t end,
	sqlparser_error_t *out_error)
{
	char quote;
	size_t pos;
	size_t q_prefix_len;

	if (start >= end) {
		return start;
	}

	q_prefix_len = sqlparser_oracle_q_quote_prefix_len(input_sql + start);
	if (q_prefix_len > 0U) {
		pos = sqlparser_oracle_skip_quoted_or_comment_span(
			input_sql,
			start);
		if (pos <= end) {
			return pos;
		}
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_PARSE_ERROR,
			"unterminated ALTER SESSION value");
		return 0U;
	}
	quote = input_sql[start];
	if (quote == '\'' || quote == '"') {
		pos = start + 1U;
		while (pos < end) {
			if (input_sql[pos] == quote) {
				if (pos + 1U < end && input_sql[pos + 1U] == quote) {
					pos += 2U;
					continue;
				}
				return pos + 1U;
			}
			pos++;
		}
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "unterminated ALTER SESSION value");
		return 0U;
	}

	pos = start;
	while (pos < end && !isspace((unsigned char)input_sql[pos])) {
		pos++;
	}
	return pos;
}

static size_t sqlparser_oracle_skip_dollar_quoted_span(
	const char *sql,
	size_t index)
{
	size_t delimiter_end;
	size_t delimiter_length;
	size_t pos;

	if (sql[index] != '$' ||
	    (index > 0U &&
	     sqlparser_oracle_is_ident_char((unsigned char)sql[index - 1U]))) {
		return index;
	}
	delimiter_end = index + 1U;
	while (isalnum((unsigned char)sql[delimiter_end]) ||
	       sql[delimiter_end] == '_') {
		delimiter_end++;
	}
	if (sql[delimiter_end] != '$') {
		return index;
	}
	delimiter_length = delimiter_end - index + 1U;
	pos = delimiter_end + 1U;
	while (sql[pos] != '\0') {
		if (strncmp(sql + pos, sql + index, delimiter_length) == 0) {
			return pos + delimiter_length;
		}
		pos++;
	}
	return pos;
}

static size_t sqlparser_oracle_skip_quoted_or_comment_span(const char *sql, size_t index)
{
	char quote;
	char open_delim;
	char close_delim;
	size_t q_prefix_len;
	size_t pos;

	/* The helper immediately declines every other leading byte. */
	if (sql[index] == '$') {
		pos = sqlparser_oracle_skip_dollar_quoted_span(sql, index);
		if (pos != index) {
			return pos;
		}
	}

	q_prefix_len = sqlparser_oracle_q_quote_prefix_len(sql + index);
	if (q_prefix_len > 0U) {
		pos = index + q_prefix_len + 1U;
		if (sql[pos] == '\0') {
			return pos;
		}
		open_delim = sql[pos];
		close_delim = open_delim;
		if (open_delim == '[') {
			close_delim = ']';
		} else if (open_delim == '{') {
			close_delim = '}';
		} else if (open_delim == '(') {
			close_delim = ')';
		} else if (open_delim == '<') {
			close_delim = '>';
		}
		pos++;
		while (sql[pos] != '\0') {
			if (sql[pos] == close_delim && sql[pos + 1U] == '\'') {
				return pos + 2U;
			}
			pos++;
		}
		return pos;
	}

	quote = sql[index];
	if (quote == '\'' || quote == '"') {
		pos = index + 1U;
		while (sql[pos] != '\0') {
			if (sql[pos] == quote && sql[pos + 1U] == quote) {
				pos += 2U;
				continue;
			}
			if (sql[pos] == quote) {
				return pos + 1U;
			}
			pos++;
		}
		return pos;
	}

	if (sql[index] == '-' && sql[index + 1U] == '-') {
		pos = index + 2U;
		while (sql[pos] != '\0' && sql[pos] != '\n') {
			pos++;
		}
		return pos;
	}

	if (sql[index] == '/' && sql[index + 1U] == '*') {
		pos = index + 2U;
		while (sql[pos] != '\0') {
			if (sql[pos] == '*' && sql[pos + 1U] == '/') {
				return pos + 2U;
			}
			pos++;
		}
		return pos;
	}

	return index;
}

static size_t sqlparser_oracle_statement_end(const char *sql, size_t start)
{
	size_t index;
	size_t skipped;

	index = start;
	while (sql[index] != '\0') {
		/* All other leading bytes are declined by the original helper. */
		index += strcspn(sql + index, "$qQnN'\"-/;");
		if (sql[index] == '\0') {
			break;
		}
		skipped = sqlparser_oracle_skip_quoted_or_comment_span(sql, index);
		if (skipped > index) {
			index = skipped;
			continue;
		}
		if (sql[index] == ';') {
			break;
		}
		index++;
	}
	return index;
}

/* Necessary leading bytes only: keep the full helper and its absolute index
 * for every possible quote/comment, including unsuccessful prefix matches. */
static inline int sqlparser_oracle_quote_or_comment_may_start(unsigned char ch)
{
	return ch == '$' || ch == 'q' || ch == 'Q' || ch == 'n' || ch == 'N' ||
		ch == '\'' || ch == '"' || ch == '-' || ch == '/';
}

static size_t sqlparser_oracle_skip_leading_trivia_with_span_proof(
	const char *sql,
	size_t start,
	size_t end,
	int nested_block_comments,
	int *span_safe)
{
	size_t pos;
	size_t skipped;

	pos = start;
	for (;;) {
		while (pos < end && isspace((unsigned char)sql[pos])) {
			if (span_safe != NULL && (unsigned char)sql[pos] >= 0x80U) *span_safe = 0;
			pos++;
		}
		if (pos >= end ||
		    !((sql[pos] == '-' && pos + 1U < end && sql[pos + 1U] == '-') ||
		      (sql[pos] == '/' && pos + 1U < end && sql[pos + 1U] == '*'))) {
			return pos;
		}
		/* A skipped comment is outside the deliberately comment-free proof. */
		if (span_safe != NULL) *span_safe = 0;
		if (nested_block_comments && sql[pos] == '/') {
			size_t depth;

			depth = 1U;
			pos += 2U;
			while (pos + 1U < end && depth > 0U) {
				if (sql[pos] == '/' && sql[pos + 1U] == '*') {
					depth++;
					pos += 2U;
				} else if (sql[pos] == '*' && sql[pos + 1U] == '/') {
					depth--;
					pos += 2U;
				} else {
					pos++;
				}
			}
			if (depth > 0U) {
				return end;
			}
			continue;
		}
		skipped = sqlparser_oracle_skip_quoted_or_comment_span(sql, pos);
		if (skipped <= pos) {
			return pos;
		}
		pos = skipped < end ? skipped : end;
	}
}

static size_t sqlparser_oracle_skip_leading_trivia(
	const char *sql, size_t start, size_t end, int nested_block_comments)
{
	return sqlparser_oracle_skip_leading_trivia_with_span_proof(
		sql, start, end, nested_block_comments, NULL);
}

/* These variants record facts during the existing whitespace walks. */
static size_t sqlparser_oracle_span_trim_left(
	const char *sql, size_t start, size_t end, int *span_safe)
{
	while (start < end && isspace((unsigned char)sql[start])) {
		if ((unsigned char)sql[start] >= 0x80U) *span_safe = 0;
		start++;
	}
	return start;
}

static size_t sqlparser_oracle_span_trim_right(
	const char *sql, size_t start, size_t end, int *span_safe)
{
	while (end > start && isspace((unsigned char)sql[end - 1U])) {
		if ((unsigned char)sql[end - 1U] >= 0x80U) *span_safe = 0;
		end--;
	}
	return end;
}

/* One ASCII identifier at a time. State 0 needs a name, 1 is in its
 * token, and 2 permits only whitespace or a relation component separator. */
static int sqlparser_oracle_span_name_byte(unsigned char ch, int dotted, int *state)
{
	if (ch >= 0x80U) return 0;
	if (isspace(ch)) {
		if (*state == 1) *state = 2;
		return 1;
	}
	if (dotted && ch == '.') {
		if (*state == 0) return 0;
		*state = 0;
		return 1;
	}
	if (*state == 2) return 0;
	if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_' ||
	    (*state == 1 && ch >= '0' && ch <= '9')) {
		*state = 1;
		return 1;
	}
	return 0;
}

/* A constructor fact must not outlive the ctype semantics used by the public
 * scanner. Check a fixed alphabet, not locale-owned pointers or source bytes.
 * All unquoted admitted bytes are ASCII; high bytes inside ordinary strings
 * are opaque, and high-byte whitespace at cell boundaries is excluded. */
static int sqlparser_oracle_span_ascii_ctype(void)
{
	unsigned int ch;
	for (ch = 0U; ch < 128U; ch++) {
		int upper = ch >= 'A' && ch <= 'Z';
		int alnum = upper || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
		int space = ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
		if (!!isalnum(ch) != alnum || !!isspace(ch) != space ||
		    tolower(ch) != (int)(upper ? ch + ('a' - 'A') : ch)) return 0;
	}
	/* Locale-folded high bytes cannot masquerade as a keyword byte in a
	 * constructor helper's fixed-length INSERT/INTO/VALUES/EXCEPT jump. */
	for (; ch < 256U; ch++) if (tolower(ch) < 128) return 0;
	return 1;
}

static size_t sqlparser_oracle_skip_space_bounded(const char *sql, size_t pos, size_t end)
{
	while (pos < end && isspace((unsigned char)sql[pos])) {
		pos++;
	}
	return pos;
}

static int sqlparser_oracle_word_at_bounded(
	const char *sql,
	size_t pos,
	size_t end,
	const char *word)
{
	size_t index;
	size_t word_len;
	unsigned char prev;
	unsigned char next;

	if (sql == NULL || word == NULL || pos >= end) {
		return 0;
	}
	word_len = strlen(word);
	if (word_len == 0U || pos + word_len > end) {
		return 0;
	}
	for (index = 0U; index < word_len; index++) {
		if (tolower((unsigned char)sql[pos + index]) != tolower((unsigned char)word[index])) {
			return 0;
		}
	}
	prev = pos == 0U ? 0U : (unsigned char)sql[pos - 1U];
	next = pos + word_len >= end ? 0U : (unsigned char)sql[pos + word_len];
	return !sqlparser_oracle_is_ident_char(prev) && !sqlparser_oracle_is_ident_char(next);
}

static size_t sqlparser_oracle_identifier_token_end_bounded(
	const char *sql,
	size_t start,
	size_t end)
{
	size_t pos;

	if (sql == NULL || start >= end) {
		return start;
	}
	if (sql[start] == '"') {
		pos = start + 1U;
		while (pos < end) {
			if (sql[pos] == '"') {
				if (pos + 1U < end && sql[pos + 1U] == '"') {
					pos += 2U;
					continue;
				}
				return pos + 1U;
			}
			pos++;
		}
		return start;
	}
	if (!sqlparser_oracle_is_ident_start((unsigned char)sql[start])) {
		return start;
	}
	pos = start + 1U;
	while (pos < end && sqlparser_oracle_is_ident_char((unsigned char)sql[pos])) {
		pos++;
	}
	return pos;
}

static size_t sqlparser_oracle_multipart_identifier_end_bounded(
	const char *sql,
	size_t start,
	size_t end)
{
	size_t pos;
	size_t next;
	size_t part_count;

	pos = sqlparser_oracle_identifier_token_end_bounded(sql, start, end);
	if (pos <= start) {
		return start;
	}
	part_count = 1U;
	while (pos < end && sql[pos] == '.') {
		next = sqlparser_oracle_identifier_token_end_bounded(sql, pos + 1U, end);
		if (next <= pos + 1U) {
			break;
		}
		part_count++;
		pos = next;
		if (part_count >= 3U) {
			break;
		}
	}
	return pos;
}

static int sqlparser_oracle_find_word_bounded(
	const char *sql,
	size_t pos,
	size_t end,
	const char *word,
	size_t *out_pos)
{
	size_t scan;
	size_t skipped;

	if (sql == NULL || word == NULL) {
		return 0;
	}
	scan = pos;
	while (scan < end) {
		skipped = sqlparser_oracle_skip_quoted_or_comment_span(sql, scan);
		if (skipped > scan) {
			scan = skipped > end ? end : skipped;
			continue;
		}
		if (sqlparser_oracle_word_at_bounded(sql, scan, end, word)) {
			if (out_pos != NULL) {
				*out_pos = scan;
			}
			return 1;
		}
		scan++;
	}
	return 0;
}

static int sqlparser_oracle_create_synonym_tail_is_supported(
	const char *sql,
	size_t pos,
	size_t end)
{
	size_t name_start;
	size_t name_end;
	size_t for_pos;
	size_t tail_start;
	size_t target_start;

	name_start = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	name_end = sqlparser_oracle_multipart_identifier_end_bounded(sql, name_start, end);
	if (name_end <= name_start) {
		return 0;
	}
	tail_start = sqlparser_oracle_skip_space_bounded(sql, name_end, end);
	if (!sqlparser_oracle_find_word_bounded(sql, tail_start, end, "for", &for_pos)) {
		return 0;
	}
	if (tail_start < for_pos && !sqlparser_oracle_word_at_bounded(sql, tail_start, for_pos, "sharing")) {
		return 0;
	}
	target_start = sqlparser_oracle_skip_space_bounded(sql, for_pos + strlen("for"), end);
	return target_start < end;
}

static int sqlparser_oracle_drop_synonym_tail_is_supported(
	const char *sql,
	size_t pos,
	size_t end)
{
	size_t name_start;
	size_t name_end;
	size_t tail_start;

	name_start = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	name_end = sqlparser_oracle_multipart_identifier_end_bounded(sql, name_start, end);
	if (name_end <= name_start) {
		return 0;
	}
	tail_start = sqlparser_oracle_skip_space_bounded(sql, name_end, end);
	if (tail_start >= end) {
		return 1;
	}
	if (!sqlparser_oracle_word_at_bounded(sql, tail_start, end, "force")) {
		return 0;
	}
	tail_start = sqlparser_oracle_skip_space_bounded(sql, tail_start + strlen("force"), end);
	return tail_start >= end;
}

static int sqlparser_oracle_explain_plan_tail_is_supported(
	const char *sql,
	size_t pos,
	size_t end)
{
	size_t for_pos;
	size_t statement_start;

	if (!sqlparser_oracle_find_word_bounded(sql, pos, end, "for", &for_pos)) {
		return 0;
	}
	statement_start = sqlparser_oracle_skip_space_bounded(sql, for_pos + strlen("for"), end);
	return statement_start < end;
}

static int sqlparser_oracle_consume_word_bounded(
	const char *sql,
	size_t *pos,
	size_t end,
	const char *word)
{
	size_t scan;

	if (sql == NULL || pos == NULL || word == NULL) {
		return 0;
	}
	scan = sqlparser_oracle_skip_space_bounded(sql, *pos, end);
	if (!sqlparser_oracle_word_at_bounded(sql, scan, end, word)) {
		return 0;
	}
	*pos = scan + strlen(word);
	return 1;
}

static int sqlparser_oracle_tail_words_equal(
	const char *sql,
	size_t pos,
	size_t end,
	const char *const *words,
	size_t word_count)
{
	size_t index;

	for (index = 0U; index < word_count; index++) {
		if (!sqlparser_oracle_consume_word_bounded(sql, &pos, end, words[index])) {
			return 0;
		}
	}
	return sqlparser_oracle_skip_space_bounded(sql, pos, end) == end;
}

static int sqlparser_oracle_session_raw_is_complete(
	const char *sql,
	size_t start,
	size_t end)
{
	size_t pos;
	size_t q_prefix_len;
	size_t skipped;
	size_t depth;

	depth = 0U;
	pos = start;
	while (pos < end) {
		skipped = sqlparser_oracle_skip_quoted_or_comment_span(sql, pos);
		if (skipped > pos) {
			char close_delimiter;
			char open_delimiter;
			size_t delimiter_pos;

			if (skipped > end) {
				return 0;
			}
			if ((sql[pos] == '\'' || sql[pos] == '"') &&
			    (skipped <= pos + 1U || sql[skipped - 1U] != sql[pos])) {
				return 0;
			}
			q_prefix_len = sqlparser_oracle_q_quote_prefix_len(sql + pos);
			if (q_prefix_len > 0U) {
				delimiter_pos = pos + q_prefix_len + 1U;
				if (delimiter_pos >= end) {
					return 0;
				}
				open_delimiter = sql[delimiter_pos];
				close_delimiter = open_delimiter;
				if (open_delimiter == '[') {
					close_delimiter = ']';
				} else if (open_delimiter == '{') {
					close_delimiter = '}';
				} else if (open_delimiter == '(') {
					close_delimiter = ')';
				} else if (open_delimiter == '<') {
					close_delimiter = '>';
				}
				if (skipped < delimiter_pos + 3U ||
				    sql[skipped - 2U] != close_delimiter ||
				    sql[skipped - 1U] != '\'') {
					return 0;
				}
			}
			if (sql[pos] == '/' && sql[pos + 1U] == '*' &&
			    (skipped <= pos + 3U || sql[skipped - 2U] != '*' || sql[skipped - 1U] != '/')) {
				return 0;
			}
			pos = skipped;
			continue;
		}
		if (sql[pos] == '(') {
			depth++;
		} else if (sql[pos] == ')') {
			if (depth == 0U) {
				return 0;
			}
			depth--;
		}
		pos++;
	}
	return depth == 0U;
}

static int sqlparser_oracle_multi_session_assignments_are_supported(
	const char *sql,
	size_t pos,
	size_t end)
{
	size_t assignment_count;
	size_t parameter_end;
	size_t value_end;
	size_t value_start;

	assignment_count = 0U;
	while (pos < end) {
		pos = sqlparser_oracle_skip_space_bounded(sql, pos, end);
		parameter_end = sqlparser_oracle_identifier_token_end_bounded(sql, pos, end);
		if (parameter_end <= pos) {
			return 0;
		}
		pos = sqlparser_oracle_skip_space_bounded(sql, parameter_end, end);
		if (pos >= end || sql[pos] != '=') {
			return 0;
		}
		value_start = sqlparser_oracle_skip_space_bounded(sql, pos + 1U, end);
		value_end = sqlparser_oracle_session_value_token_end(
			sql, value_start, end, NULL);
		if (value_end <= value_start ||
		    (sql[value_start] != '\'' && sql[value_start] != '"' &&
		     sql[value_end - 1U] == ',')) {
			return 0;
		}
		assignment_count++;
		pos = sqlparser_oracle_skip_space_bounded(sql, value_end, end);
	}
	return assignment_count >= 2U;
}

static int sqlparser_oracle_alter_session_raw_tail_is_supported(
	const char *sql,
	size_t pos,
	size_t end)
{
	static const char *const advise_commit[] = {"advise", "commit"};
	static const char *const advise_rollback[] = {"advise", "rollback"};
	static const char *const advise_nothing[] = {"advise", "nothing"};
	static const char *const disable_resumable[] = {"disable", "resumable"};
	static const char *const enable_commit[] = {"enable", "commit", "in", "procedure"};
	static const char *const disable_commit[] = {"disable", "commit", "in", "procedure"};
	static const char *const enable_guard[] = {"enable", "guard"};
	static const char *const disable_guard[] = {"disable", "guard"};
	static const char *const enable_shard_ddl[] = {"enable", "shard", "ddl"};
	static const char *const disable_shard_ddl[] = {"disable", "shard", "ddl"};
	static const char *const sync_primary[] = {"sync", "with", "primary"};
	size_t scan;
	size_t token_end;

	if (!sqlparser_oracle_session_raw_is_complete(sql, pos, end)) {
		return 0;
	}
	scan = pos;
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "set")) {
		size_t value_start;

		value_start = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		if (sqlparser_oracle_word_at_bounded(sql, value_start, end, "current_schema") ||
		    sqlparser_oracle_word_at_bounded(sql, value_start, end, "container")) {
			return 0;
		}
		if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "row") &&
		    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "archival") &&
		    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "visibility")) {
			scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
			if (scan >= end || sql[scan] != '=') {
				return 0;
			}
			scan++;
			return (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "all") ||
			        sqlparser_oracle_consume_word_bounded(sql, &scan, end, "active")) &&
				sqlparser_oracle_skip_space_bounded(sql, scan, end) == end;
		}
		scan = pos;
		if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "set") &&
		    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "default") &&
		    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "collation")) {
			scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
			if (scan >= end || sql[scan] != '=') {
				return 0;
			}
			value_start = sqlparser_oracle_skip_space_bounded(sql, scan + 1U, end);
			token_end = sqlparser_oracle_identifier_token_end_bounded(sql, value_start, end);
			return token_end > value_start &&
				sqlparser_oracle_skip_space_bounded(sql, token_end, end) == end;
		}
		return sqlparser_oracle_multi_session_assignments_are_supported(
			sql, value_start, end);
	}
	if (sqlparser_oracle_tail_words_equal(
		    sql, pos, end, advise_commit, sizeof(advise_commit) / sizeof(advise_commit[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, advise_rollback, sizeof(advise_rollback) / sizeof(advise_rollback[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, advise_nothing, sizeof(advise_nothing) / sizeof(advise_nothing[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, disable_resumable, sizeof(disable_resumable) / sizeof(disable_resumable[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, enable_commit, sizeof(enable_commit) / sizeof(enable_commit[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, disable_commit, sizeof(disable_commit) / sizeof(disable_commit[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, enable_guard, sizeof(enable_guard) / sizeof(enable_guard[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, disable_guard, sizeof(disable_guard) / sizeof(disable_guard[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, enable_shard_ddl, sizeof(enable_shard_ddl) / sizeof(enable_shard_ddl[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, disable_shard_ddl, sizeof(disable_shard_ddl) / sizeof(disable_shard_ddl[0])) ||
	    sqlparser_oracle_tail_words_equal(
		    sql, pos, end, sync_primary, sizeof(sync_primary) / sizeof(sync_primary[0]))) {
		return 1;
	}

	scan = pos;
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "close") &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "database") &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "link")) {
		scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		token_end = sqlparser_oracle_multipart_identifier_end_bounded(sql, scan, end);
		return token_end > scan &&
			sqlparser_oracle_skip_space_bounded(sql, token_end, end) == end;
	}

	scan = pos;
	if ((sqlparser_oracle_consume_word_bounded(sql, &scan, end, "enable") ||
	     sqlparser_oracle_consume_word_bounded(sql, &scan, end, "disable")) &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "parallel") &&
	    (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "dml") ||
	     sqlparser_oracle_consume_word_bounded(sql, &scan, end, "ddl") ||
	     sqlparser_oracle_consume_word_bounded(sql, &scan, end, "query"))) {
		return sqlparser_oracle_skip_space_bounded(sql, scan, end) == end;
	}

	scan = pos;
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "force") &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "parallel") &&
	    (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "dml") ||
	     sqlparser_oracle_consume_word_bounded(sql, &scan, end, "ddl") ||
	     sqlparser_oracle_consume_word_bounded(sql, &scan, end, "query"))) {
		if (sqlparser_oracle_skip_space_bounded(sql, scan, end) == end) {
			return 1;
		}
		if (!sqlparser_oracle_consume_word_bounded(sql, &scan, end, "parallel")) {
			return 0;
		}
		scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		token_end = scan;
		while (token_end < end && isdigit((unsigned char)sql[token_end])) {
			token_end++;
		}
		return token_end > scan &&
			sqlparser_oracle_skip_space_bounded(sql, token_end, end) == end;
	}

	scan = pos;
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "enable") &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "resumable")) {
		if (sqlparser_oracle_skip_space_bounded(sql, scan, end) == end) {
			return 1;
		}
		if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "timeout")) {
			scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
			token_end = scan;
			while (token_end < end && isdigit((unsigned char)sql[token_end])) {
				token_end++;
			}
			if (token_end == scan) {
				return 0;
			}
			scan = token_end;
		}
		if (sqlparser_oracle_skip_space_bounded(sql, scan, end) == end) {
			return 1;
		}
		if (!sqlparser_oracle_consume_word_bounded(sql, &scan, end, "name")) {
			return 0;
		}
		scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		if (scan >= end ||
		    (sql[scan] != '\'' &&
		     sqlparser_oracle_q_quote_prefix_len(sql + scan) == 0U)) {
			return 0;
		}
		token_end = sqlparser_oracle_session_value_token_end(
			sql, scan, end, NULL);
		return token_end > scan && token_end <= end &&
			sqlparser_oracle_skip_space_bounded(sql, token_end, end) == end;
	}

	return 0;
}

static sqlparser_status_t sqlparser_oracle_build_internal_raw_statement(
	const char *internal_name,
	const char *input_sql,
	size_t start,
	size_t end,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	sqlparser_status_t status;

	if (internal_name == NULL || input_sql == NULL || out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "internal statement arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	memset(&out, 0, sizeof(out));

	status = sqlparser_oracle_buffer_append_cstr(&out, "SET ", out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, internal_name, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, " TO ", out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_append_internal_string_literal(&out, input_sql, start, end, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}
	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_preprocess_raw_statement(
	const char *input_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	size_t start;
	size_t end;
	size_t pos;
	const char *internal_name;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (input_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	start = sqlparser_oracle_trim_left(input_sql, 0U, strlen(input_sql));
	end = sqlparser_oracle_trim_right(input_sql, start, strlen(input_sql));
	if (end > start && input_sql[end - 1U] == ';') {
		end--;
		end = sqlparser_oracle_trim_right(input_sql, start, end);
	}
	if (start >= end) {
		return SQLPARSER_STATUS_OK;
	}

	internal_name = NULL;
	if (sqlparser_oracle_word_at_bounded(input_sql, start, end, "create")) {
		pos = sqlparser_oracle_skip_space_bounded(input_sql, start + strlen("create"), end);
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "or")) {
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("or"), end);
			if (!sqlparser_oracle_word_at_bounded(input_sql, pos, end, "replace")) {
				return SQLPARSER_STATUS_OK;
			}
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("replace"), end);
		}
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "editionable") ||
		    sqlparser_oracle_word_at_bounded(input_sql, pos, end, "noneditionable")) {
			pos = sqlparser_oracle_skip_space_bounded(
				input_sql,
				pos + (tolower((unsigned char)input_sql[pos]) == 'n' ?
					strlen("noneditionable") :
					strlen("editionable")),
				end);
		}
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "public")) {
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("public"), end);
		}
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "synonym")) {
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("synonym"), end);
			if (sqlparser_oracle_create_synonym_tail_is_supported(input_sql, pos, end)) {
				internal_name = SQLPARSER_INTERNAL_ORACLE_CREATE_SYNONYM;
			}
		}
	} else if (sqlparser_oracle_word_at_bounded(input_sql, start, end, "drop")) {
		pos = sqlparser_oracle_skip_space_bounded(input_sql, start + strlen("drop"), end);
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "public")) {
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("public"), end);
		}
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "synonym")) {
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("synonym"), end);
			if (sqlparser_oracle_drop_synonym_tail_is_supported(input_sql, pos, end)) {
				internal_name = SQLPARSER_INTERNAL_ORACLE_DROP_SYNONYM;
			}
		}
	} else if (sqlparser_oracle_word_at_bounded(input_sql, start, end, "explain")) {
		pos = sqlparser_oracle_skip_space_bounded(input_sql, start + strlen("explain"), end);
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "plan")) {
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("plan"), end);
			if (sqlparser_oracle_explain_plan_tail_is_supported(input_sql, pos, end)) {
				internal_name = SQLPARSER_INTERNAL_ORACLE_EXPLAIN_PLAN;
			}
		}
	} else if (sqlparser_oracle_word_at_bounded(input_sql, start, end, "alter")) {
		pos = sqlparser_oracle_skip_space_bounded(input_sql, start + strlen("alter"), end);
		if (sqlparser_oracle_word_at_bounded(input_sql, pos, end, "session")) {
			pos = sqlparser_oracle_skip_space_bounded(input_sql, pos + strlen("session"), end);
			if (sqlparser_oracle_alter_session_raw_tail_is_supported(input_sql, pos, end)) {
				internal_name = SQLPARSER_INTERNAL_ORACLE_SESSION_STATEMENT;
			}
		}
	}
	if (internal_name == NULL) {
		return SQLPARSER_STATUS_OK;
	}

	return sqlparser_oracle_build_internal_raw_statement(
		internal_name,
		input_sql,
		start,
		end,
		out_sql,
		out_error);
}

static sqlparser_status_t sqlparser_oracle_rewrite_alter_session_switches(
	const char *input_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	char *statement_sql;
	char *rewritten_sql;
	sqlparser_status_t status;
	size_t len;
	size_t segment_start;
	size_t statement_end;
	size_t copy_start;
	size_t leading_end;
	int rewritten;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (input_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	len = strlen(input_sql);
	segment_start = 0U;
	copy_start = 0U;
	rewritten = 0;
	memset(&out, 0, sizeof(out));
	while (segment_start < len) {
		statement_end = sqlparser_oracle_statement_end(input_sql, segment_start);
		leading_end = sqlparser_oracle_skip_leading_trivia(
			input_sql, segment_start, statement_end, 0);
		statement_sql = sqlparser_strndup(
			input_sql + leading_end, statement_end - leading_end);
		if (statement_sql == NULL) {
			sqlparser_oracle_buffer_release(&out);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		rewritten_sql = NULL;
		status = sqlparser_oracle_preprocess_raw_statement(statement_sql, &rewritten_sql, out_error);
		if (status == SQLPARSER_STATUS_OK && rewritten_sql == NULL) {
			status = sqlparser_oracle_preprocess_alter_session_switch(statement_sql, &rewritten_sql, out_error);
		}
		if (status == SQLPARSER_STATUS_OK && rewritten_sql == NULL) {
			status = sqlparser_oracle_preprocess_execute_immediate(statement_sql, &rewritten_sql, out_error);
		}
		free(statement_sql);
		if (status != SQLPARSER_STATUS_OK) {
			free(rewritten_sql);
			sqlparser_oracle_buffer_release(&out);
			return status;
		}
		if (rewritten_sql != NULL) {
			if (!rewritten) {
				status = sqlparser_oracle_buffer_reserve_input(&out, input_sql, out_error);
				if (status != SQLPARSER_STATUS_OK) {
					free(rewritten_sql);
					return status;
				}
				rewritten = 1;
			}
			status = sqlparser_oracle_buffer_append_mem(&out, input_sql + copy_start, leading_end - copy_start, out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_cstr(&out, rewritten_sql, out_error);
			}
			free(rewritten_sql);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			copy_start = statement_end;
		}
		if (statement_end >= len) {
			break;
		}
		segment_start = statement_end + 1U;
	}

	if (!rewritten) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_oracle_buffer_append_mem(&out, input_sql + copy_start, len - copy_start, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}
	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_append_pg_string_char(
	sqlparser_oracle_buffer_t *out,
	char value,
	sqlparser_error_t *out_error)
{
	if (value == '\'') {
		return sqlparser_oracle_buffer_append_cstr(out, "''", out_error);
	}

	return sqlparser_oracle_buffer_append_char(out, value, out_error);
}

static sqlparser_status_t sqlparser_oracle_copy_q_string_literal(
	const char *input,
	size_t *index,
	sqlparser_oracle_buffer_t *out,
	sqlparser_error_t *out_error)
{
	char open_delim;
	char close_delim;
	size_t prefix_len;
	size_t pos;
	sqlparser_status_t status;

	prefix_len = sqlparser_oracle_q_quote_prefix_len(input + *index);
	if (prefix_len == 0U) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_PARSE_ERROR,
			"invalid Oracle q-quoted string literal");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	open_delim = input[*index + prefix_len + 1U];
	if (open_delim == '\0') {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_PARSE_ERROR,
			"unterminated Oracle q-quoted string literal");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	close_delim = open_delim;
	if (open_delim == '[') {
		close_delim = ']';
	} else if (open_delim == '{') {
		close_delim = '}';
	} else if (open_delim == '(') {
		close_delim = ')';
	} else if (open_delim == '<') {
		close_delim = '>';
	}

	status = sqlparser_oracle_buffer_append_char(out, '\'', out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	pos = *index + prefix_len + 2U;
	while (input[pos] != '\0') {
		if (input[pos] == close_delim && input[pos + 1U] == '\'') {
			status = sqlparser_oracle_buffer_append_char(out, '\'', out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			*index = pos + 2U;
			return SQLPARSER_STATUS_OK;
		}

		status = sqlparser_oracle_append_pg_string_char(out, input[pos], out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		pos++;
	}

	sqlparser_error_set_message(
		out_error,
		SQLPARSER_STATUS_PARSE_ERROR,
		"unterminated Oracle q-quoted string literal");
	return SQLPARSER_STATUS_PARSE_ERROR;
}

static sqlparser_status_t sqlparser_oracle_state_find_or_add_bind(
	sqlparser_oracle_state_t *state,
	const char *name,
	size_t len,
	size_t *out_param_index,
	sqlparser_error_t *out_error)
{
	char *name_copy;
	char **next;
	size_t index;
	size_t next_capacity;

	if (state == NULL || name == NULL || out_param_index == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"bind state arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	for (index = 0U; index < state->bind_count; index++) {
		if (strlen(state->bind_names[index]) == len &&
		    strncmp(state->bind_names[index], name, len) == 0) {
			*out_param_index = index + 1U;
			return SQLPARSER_STATUS_OK;
		}
	}

	if (state->bind_count == state->bind_capacity) {
		next_capacity = state->bind_capacity == 0U ? 8U : state->bind_capacity * 2U;
		if (next_capacity < state->bind_capacity) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		next = (char **)realloc(state->bind_names, next_capacity * sizeof(*next));
		if (next == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		state->bind_names = next;
		state->bind_capacity = next_capacity;
	}

	name_copy = sqlparser_strndup(name, len);
	if (name_copy == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	state->bind_names[state->bind_count] = name_copy;
	state->bind_count++;
	*out_param_index = state->bind_count;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_state_append_bind(
	sqlparser_oracle_state_t *state,
	const char *name,
	size_t len,
	size_t *out_param_index,
	sqlparser_error_t *out_error)
{
	char *name_copy;
	char **next;
	size_t next_capacity;

	if (state == NULL || name == NULL || out_param_index == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"bind state arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	if (state->bind_count == state->bind_capacity) {
		next_capacity = state->bind_capacity == 0U ? 8U : state->bind_capacity * 2U;
		if (next_capacity < state->bind_capacity) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		next = (char **)realloc(state->bind_names, next_capacity * sizeof(*next));
		if (next == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		state->bind_names = next;
		state->bind_capacity = next_capacity;
	}

	name_copy = sqlparser_strndup(name, len);
	if (name_copy == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	state->bind_names[state->bind_count] = name_copy;
	state->bind_count++;
	*out_param_index = state->bind_count;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_append_pg_param(
	sqlparser_oracle_buffer_t *out,
	size_t param_index,
	sqlparser_error_t *out_error)
{
	char text[32];

	(void)snprintf(text, sizeof(text), "$%lu", (unsigned long)param_index);
	return sqlparser_oracle_buffer_append_cstr(out, text, out_error);
}

static sqlparser_status_t sqlparser_oracle_copy_bind_placeholder(
	const char *input,
	size_t *index,
	sqlparser_oracle_buffer_t *out,
	sqlparser_oracle_state_t *state,
	sqlparser_error_t *out_error)
{
	size_t start;
	size_t end;
	size_t param_index;
	sqlparser_status_t status;

	start = *index;
	end = start + 1U;
	if (isdigit((unsigned char)input[end])) {
		while (isdigit((unsigned char)input[end])) {
			end++;
		}
	} else if (sqlparser_oracle_is_ident_start((unsigned char)input[end])) {
		end++;
		while (sqlparser_oracle_is_ident_char((unsigned char)input[end])) {
			end++;
		}
		while (input[end] == '.' &&
		       sqlparser_oracle_is_ident_start((unsigned char)input[end + 1U])) {
			end += 2U;
			while (sqlparser_oracle_is_ident_char((unsigned char)input[end])) {
				end++;
			}
		}
	} else {
		return sqlparser_oracle_buffer_append_char(out, input[(*index)++], out_error);
	}

	status = sqlparser_oracle_state_find_or_add_bind(
		state,
		input + start,
		end - start,
		&param_index,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	status = sqlparser_oracle_append_pg_param(out, param_index, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	state->bind_occurrence_count++;
	*index = end;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_copy_question_placeholder(
	size_t *index,
	sqlparser_oracle_buffer_t *out,
	sqlparser_oracle_state_t *state,
	sqlparser_error_t *out_error)
{
	size_t param_index;
	sqlparser_status_t status;

	status = sqlparser_oracle_state_append_bind(state, "?", 1U, &param_index, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	status = sqlparser_oracle_append_pg_param(out, param_index, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	state->bind_occurrence_count++;
	(*index)++;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_preprocess_text_with_span_proof(
	const char *input_sql,
	sqlparser_oracle_state_t *state,
	char **out_sql,
	int *span_safe,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	sqlparser_dialect_returning_into_clause_t returning_into;
	sqlparser_status_t status;
	size_t index;
	int has_returning_into;

	memset(&out, 0, sizeof(out));
	memset(&returning_into, 0, sizeof(returning_into));
	status = sqlparser_oracle_buffer_reserve_input(&out, input_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	index = 0U;
	has_returning_into = 0;
	while (input_sql[index] != '\0') {
		int copied;
		size_t q_prefix_len;
		size_t unicode_end;

		unicode_end = (input_sql[index] == 'U' || input_sql[index] == 'u') ?
			sqlparser_dialect_unicode_literal_end(input_sql, index) : index;
		if (unicode_end > index) {
			if (span_safe != NULL) *span_safe = 0;
			status = sqlparser_oracle_buffer_append_mem(
				&out, input_sql + index, unicode_end - index, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			if (input_sql[index + 2U] == '\'') state->national_literals.literal_count++;
			index = unicode_end;
			continue;
		}

		/* Every one-byte step is observed. Every opaque jump below declines
		 * the proof; only the fixed ASCII EXCEPT token may skip safe bytes. */
		if (span_safe != NULL && ((unsigned char)input_sql[index] >= 0x80U ||
		    strchr(";'\"$`\\[]{}", input_sql[index]) != NULL)) *span_safe = 0;
		q_prefix_len = sqlparser_oracle_q_quote_prefix_len(input_sql + index);
		if (q_prefix_len > 0U) {
			size_t literal_start;

			if (span_safe != NULL) *span_safe = 0;
			literal_start = out.len;
			status = sqlparser_oracle_copy_q_string_literal(input_sql, &index, &out, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			if (q_prefix_len == 2U) {
				status = sqlparser_oracle_store_national_literal(
					state,
					out.data + literal_start,
					out.len - literal_start,
					state->national_literals.literal_count,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					sqlparser_oracle_buffer_release(&out);
					return status;
				}
			}
			state->national_literals.literal_count++;
			continue;
		}

		if (sqlparser_oracle_is_prefixed_string_literal(input_sql + index)) {
			size_t literal_start;
			int unicode_prefix = input_sql[index] == 'u' || input_sql[index] == 'U';

			if (span_safe != NULL) *span_safe = 0;
			literal_start = out.len;
			status = sqlparser_oracle_copy_prefixed_string_literal(input_sql, &index, &out, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			status = unicode_prefix ?
				sqlparser_dialect_national_literals_append_surface(
					&state->national_literals, out.data + literal_start,
					out.len - literal_start, "U", 1U,
					state->national_literals.literal_count, out_error) :
				sqlparser_oracle_store_national_literal(
					state, out.data + literal_start, out.len - literal_start,
					state->national_literals.literal_count, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			state->national_literals.literal_count++;
			continue;
		}

		if (sqlparser_oracle_is_ident_start((unsigned char)input_sql[index])) {
			const char *internal_keyword;
			size_t source_length;

			internal_keyword =
				sqlparser_oracle_hierarchy_internal_keyword(
					input_sql,
					index,
					&source_length);
			if (internal_keyword != NULL) {
				if (span_safe != NULL) *span_safe = 0;
				status = sqlparser_oracle_buffer_append_cstr(
					&out,
					internal_keyword,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					sqlparser_oracle_buffer_release(&out);
					return status;
				}
				index += source_length;
				continue;
			}
		}

		if (sqlparser_oracle_is_ident_start((unsigned char)input_sql[index]) || input_sql[index] == '"') {
			size_t before;

			before = index;
			status = sqlparser_oracle_try_copy_database_link_relation(input_sql, &index, &out, state, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			if (index != before) {
				if (span_safe != NULL) *span_safe = 0;
				continue;
			}
		}

		{
			size_t quoted_start;

			quoted_start = index;
			copied = sqlparser_oracle_copy_quoted_or_comment(input_sql, &index, &out, out_error);
			if (copied > 0 &&
			    (input_sql[quoted_start] == '\'' ||
			     input_sql[quoted_start] == '$')) {
				state->national_literals.literal_count++;
			}
		}
		if (copied < 0) {
			sqlparser_oracle_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			if (span_safe != NULL) *span_safe = 0;
			continue;
		}

		if (has_returning_into && index == returning_into.into_start) {
			if (span_safe != NULL) *span_safe = 0;
			status = sqlparser_oracle_buffer_append_mem(
				&out, ",   ", strlen("into"), out_error);
			if (status == SQLPARSER_STATUS_OK) {
				index += strlen("into");
				has_returning_into = 0;
			}
		} else if (sqlparser_oracle_ascii_word_equal(
			   input_sql, index, "returning") &&
			   sqlparser_dialect_returning_into_clause_at(
				   SQLPARSER_DIALECT_ORACLE,
				   input_sql,
				   index,
				   0,
				   &returning_into)) {
			if (span_safe != NULL) *span_safe = 0;
			status = sqlparser_dialect_returning_into_state_append(
				&state->returning_into,
				returning_into.statement_index,
				input_sql + index,
				returning_into.keyword_end - index,
				input_sql + returning_into.into_start,
				returning_into.pair_count,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_mem(
					&out,
					input_sql + index,
					returning_into.keyword_end - index,
					out_error);
			}
			if (status == SQLPARSER_STATUS_OK) {
				index = returning_into.keyword_end;
				has_returning_into = 1;
			}
		} else if (input_sql[index] == '?') {
			if (span_safe != NULL) *span_safe = 0;
			status = sqlparser_oracle_copy_question_placeholder(&index, &out, state, out_error);
		} else if (input_sql[index] == ':' && input_sql[index + 1U] != '=' &&
		    input_sql[index + 1U] != ':' && input_sql[index + 1U] != '\0') {
			if (span_safe != NULL) *span_safe = 0;
			status = sqlparser_oracle_copy_bind_placeholder(input_sql, &index, &out, state, out_error);
		} else if (sqlparser_oracle_ascii_word_equal(input_sql, index, "minus")) {
			if (span_safe != NULL) *span_safe = 0;
			status = sqlparser_dialect_minuses_append(
				&state->minuses,
				state->minuses.except_count,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_cstr(
					&out, "EXCEPT", out_error);
			}
			if (status == SQLPARSER_STATUS_OK) {
				state->minuses.except_count++;
				index += 5U;
			}
		} else if (sqlparser_oracle_ascii_word_equal(input_sql, index, "except")) {
			status = sqlparser_oracle_buffer_append_mem(
				&out, input_sql + index, 6U, out_error);
			if (status == SQLPARSER_STATUS_OK) {
				state->minuses.except_count++;
				index += 6U;
			}
		} else {
			status = sqlparser_oracle_buffer_append_char(&out, input_sql[index], out_error);
			if (status == SQLPARSER_STATUS_OK) {
				index++;
			}
		}

		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return status;
		}
	}

	status = sqlparser_oracle_buffer_finish(&out, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}

	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_preprocess_text(
	const char *input_sql, sqlparser_oracle_state_t *state,
	char **out_sql, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_text_with_span_proof(
		input_sql, state, out_sql, NULL, out_error);
}

static sqlparser_status_t sqlparser_oracle_trimmed_slice_dup(
	const char *sql,
	size_t start,
	size_t end,
	char **out_text,
	sqlparser_error_t *out_error)
{
	if (out_text == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "slice output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_text = NULL;
	start = sqlparser_oracle_trim_left(sql, start, end);
	end = sqlparser_oracle_trim_right(sql, start, end);
	*out_text = sqlparser_strndup(sql + start, end - start);
	if (*out_text == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

enum {
	SQLPARSER_ORACLE_LIST_BOUND_CAPACITY = 32,
	SQLPARSER_ORACLE_LIST_COLUMNS = 1,
	SQLPARSER_ORACLE_LIST_VALUES = 2
};

/* Branch-local, optional scan facts. The terminal close is an item boundary,
 * including an empty VALUES item. Only a completed table may be consumed. */
typedef struct {
	size_t ends[SQLPARSER_ORACLE_LIST_BOUND_CAPACITY];
	size_t count;
	size_t start;
	size_t close;
	int complete;
	int kind;
} sqlparser_oracle_list_bounds_t;

/* Parse-local exact-key facts. Semantic sources borrow independently owned
 * text from the first successfully published eligible branch, never its
 * relocatable branch/relation structure. No pointer here escapes parsing. */
typedef struct {
	const char *header;
	size_t header_length;
	size_t columns_open;
	size_t columns_close;
	sqlparser_oracle_list_bounds_t column_bounds;
	size_t source_branch_index;
	const char *text[6U + 2U * SQLPARSER_ORACLE_LIST_BOUND_CAPACITY];
	size_t text_size[6U + 2U * SQLPARSER_ORACLE_LIST_BOUND_CAPACITY];
	size_t text_bytes;
	int text_ready;
} sqlparser_oracle_multi_insert_header_cache_t;

static int sqlparser_oracle_list_bounds_append(
	sqlparser_oracle_list_bounds_t *bounds, size_t end)
{
	if (bounds->count >= SQLPARSER_ORACLE_LIST_BOUND_CAPACITY ||
	    end < bounds->start ||
	    (bounds->count != 0U && end <= bounds->ends[bounds->count - 1U])) {
		bounds->count = 0U;
		return 0;
	}
	bounds->ends[bounds->count++] = end;
	return 1;
}

static int sqlparser_oracle_list_bounds_usable(
	const sqlparser_oracle_list_bounds_t *bounds,
	int kind, size_t start, size_t close)
{
	return bounds != NULL && bounds->complete && bounds->kind == kind &&
		bounds->start == start && bounds->close == close &&
		bounds->count != 0U &&
		bounds->count <= SQLPARSER_ORACLE_LIST_BOUND_CAPACITY &&
		bounds->ends[bounds->count - 1U] == close;
}

/* The caller separately proves every relation byte safe. Completed column
 * bounds come only from the strict ASCII column scanner. Capture before the
 * same scratch bounds are reused for VALUES, but publish only after add. */
static int sqlparser_oracle_multi_insert_header_cache_prepare(
	sqlparser_oracle_multi_insert_header_cache_t *candidate,
	const char *sql,
	size_t relation_start,
	size_t columns_open,
	size_t columns_close,
	size_t end,
	const sqlparser_oracle_list_bounds_t *bounds)
{
	size_t index;

	if (candidate == NULL || sql == NULL || relation_start >= columns_open ||
	    columns_open >= columns_close || columns_close >= end ||
	    !sqlparser_oracle_list_bounds_usable(bounds, SQLPARSER_ORACLE_LIST_COLUMNS,
		columns_open + 1U, columns_close)) return 0;
	for (index = 0U; index < bounds->count; index++) {
		if (bounds->ends[index] < bounds->start || bounds->ends[index] > columns_close ||
		    (index != 0U && bounds->ends[index] <= bounds->ends[index - 1U])) return 0;
	}
	memset(candidate, 0, sizeof(*candidate));
	candidate->header_length = columns_close - relation_start + 1U;
	candidate->columns_open = columns_open - relation_start;
	candidate->columns_close = columns_close - relation_start;
	candidate->column_bounds.count = bounds->count;
	candidate->column_bounds.start = bounds->start - relation_start;
	candidate->column_bounds.close = columns_close - relation_start;
	candidate->column_bounds.complete = 1;
	candidate->column_bounds.kind = SQLPARSER_ORACLE_LIST_COLUMNS;
	for (index = 0U; index < bounds->count; index++)
		candidate->column_bounds.ends[index] = bounds->ends[index] - relation_start;
	candidate->header = sql + relation_start;
	return 1;
}

static int sqlparser_oracle_multi_insert_header_cache_match(
	const sqlparser_oracle_multi_insert_header_cache_t *cache,
	const char *sql,
	size_t relation_start,
	size_t end,
	size_t *out_columns_open,
	size_t *out_columns_close,
	sqlparser_oracle_list_bounds_t *bounds)
{
	size_t index;

	if (cache == NULL || cache->header == NULL || relation_start > end ||
	    cache->header_length > end - relation_start ||
	    memcmp(sql + relation_start, cache->header, cache->header_length) != 0) return 0;
	/* prepare proved every relative offset is below header_length. The
	 * subtraction guard above therefore also proves each addition safe. */
	*out_columns_open = relation_start + cache->columns_open;
	*out_columns_close = relation_start + cache->columns_close;
	bounds->count = cache->column_bounds.count;
	bounds->start = relation_start + cache->column_bounds.start;
	bounds->close = relation_start + cache->column_bounds.close;
	bounds->complete = 1;
	bounds->kind = SQLPARSER_ORACLE_LIST_COLUMNS;
	for (index = 0U; index < bounds->count; index++)
		bounds->ends[index] = relation_start + cache->column_bounds.ends[index];
	return 1;
}

/* Only called for a fresh-native exact header hit. Every resulting branch
 * owns distinct NUL-terminated fields within its own block, plus its own
 * columns array. A first hit measures legacy semantic strings once. */
static sqlparser_status_t sqlparser_oracle_header_block_from_cache(
	sqlparser_oracle_multi_insert_header_cache_t *cache,
	const sqlparser_dialect_multi_insert_t *multi,
	sqlparser_dialect_multi_insert_branch_t *branch,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_column_t *columns;
	sqlparser_dialect_multi_insert_relation_t relation;
	char *block;
	char *cursor;
	char **slots[6U + 2U * SQLPARSER_ORACLE_LIST_BOUND_CAPACITY];
	size_t count = cache->column_bounds.count;
	size_t fields = 6U + count * 2U;
	size_t index;

	if (!cache->text_ready) {
		const sqlparser_dialect_multi_insert_branch_t *source =
			&multi->branches[cache->source_branch_index];
		size_t bytes = 0U;
		cache->text[0] = source->relation.database_name;
		cache->text[1] = source->relation.schema_name;
		cache->text[2] = source->relation.table_name;
		cache->text[3] = source->relation.link_name;
		cache->text[4] = source->relation.link_sql;
		cache->text[5] = source->relation.sql;
		for (index = 0U; index < count; index++) {
			cache->text[6U + index * 2U] = source->columns[index].name;
			cache->text[7U + index * 2U] = source->columns[index].sql;
		}
		for (index = 0U; index < fields; index++) {
			size_t length = cache->text[index] != NULL ? strlen(cache->text[index]) : 0U;
			if (cache->text[index] != NULL && length == SIZE_MAX) goto no_memory;
			cache->text_size[index] = cache->text[index] != NULL ? length + 1U : 0U;
			if (cache->text_size[index] > SIZE_MAX - bytes) goto no_memory;
			bytes += cache->text_size[index];
		}
		cache->text_bytes = bytes;
		cache->text_ready = 1;
	}
	if (count > SIZE_MAX / sizeof(*columns)) goto no_memory;
	columns = (sqlparser_dialect_multi_insert_column_t *)calloc(count, sizeof(*columns));
	if (columns == NULL) goto no_memory;
	block = (char *)malloc(cache->text_bytes);
	if (block == NULL) {
		free(columns);
		goto no_memory;
	}
	memset(&relation, 0, sizeof(relation));
	slots[0] = &relation.database_name;
	slots[1] = &relation.schema_name;
	slots[2] = &relation.table_name;
	slots[3] = &relation.link_name;
	slots[4] = &relation.link_sql;
	slots[5] = &relation.sql;
	for (index = 0U; index < count; index++) {
		slots[6U + index * 2U] = &columns[index].name;
		slots[7U + index * 2U] = &columns[index].sql;
	}
	cursor = block;
	for (index = 0U; index < fields; index++) {
		if (cache->text_size[index] != 0U) {
			memcpy(cursor, cache->text[index], cache->text_size[index]);
			*slots[index] = cursor;
			cursor += cache->text_size[index];
		}
	}
	branch->relation = relation;
	branch->columns = columns;
	branch->column_count = count;
	branch->oracle_header_text_block = block;
	return SQLPARSER_STATUS_OK;

no_memory:
	sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
	return SQLPARSER_STATUS_NO_MEMORY;
}

static int sqlparser_oracle_find_matching_paren_with_bounds(
	const char *sql,
	size_t open_pos,
	size_t end,
	size_t *out_close,
	int kind,
	sqlparser_oracle_list_bounds_t *bounds)
{
	size_t pos;
	size_t depth;
	int collect;
	int name_state = 0;

	if (bounds != NULL) {
		bounds->complete = 0;
		bounds->count = 0U;
		bounds->start = 0U;
		bounds->close = 0U;
		bounds->kind = kind;
	}
	if (sql == NULL || out_close == NULL || open_pos >= end || sql[open_pos] != '(') {
		return 0;
	}
	collect = bounds != NULL &&
		(kind == SQLPARSER_ORACLE_LIST_COLUMNS || kind == SQLPARSER_ORACLE_LIST_VALUES);
	pos = open_pos + 1U;
	if (bounds != NULL) bounds->start = pos;
	depth = 1U;
	while (pos < end) {
		size_t skipped;

		skipped = sqlparser_oracle_quote_or_comment_may_start((unsigned char)sql[pos]) ?
			sqlparser_oracle_skip_quoted_or_comment_span(sql, pos) : pos;
		if (skipped > pos) {
			/* Keep every original helper jump, even when it crosses end.
			 * Only ordinary quoted VALUES text is admitted by this cache. */
			if (collect && (kind == SQLPARSER_ORACLE_LIST_COLUMNS ||
			    sql[pos] != '\'' || skipped > end)) {
				collect = 0;
				bounds->count = 0U;
			}
			pos = skipped;
			continue;
		}
		if (sql[pos] == '(') {
			depth++;
		} else if (sql[pos] == ')') {
			depth--;
			if (depth == 0U) {
				*out_close = pos;
				if (collect && kind == SQLPARSER_ORACLE_LIST_COLUMNS && name_state == 0) {
					collect = 0;
					bounds->count = 0U;
				}
				if (collect && sqlparser_oracle_list_bounds_append(bounds, pos)) {
					bounds->close = pos;
					bounds->complete = 1;
				}
				return 1;
			}
		}
		if (collect && kind == SQLPARSER_ORACLE_LIST_COLUMNS) {
			/* The legacy column splitter has no parenthesis-depth condition.
			 * Admit only wholly safe names, so its proof would stay unchanged. */
			if (sql[pos] == ',') {
				if (name_state == 0 || !sqlparser_oracle_list_bounds_append(bounds, pos))
					collect = 0;
				name_state = 0;
			} else if (!sqlparser_oracle_span_name_byte((unsigned char)sql[pos], 0, &name_state)) {
				collect = 0;
			}
			if (!collect) bounds->count = 0U;
		} else if (collect) {
			unsigned char ch = (unsigned char)sql[pos];
			/* Complex quote/comment forms and locale-sensitive unquoted text
			 * retain the complete original second scan. Round depth is shared. */
			if (ch >= 0x80U || ch == '$' || ch == '[' || ch == ']' ||
			    ch == '{' || ch == '}' || ch == '\\' || ch == '`' || ch == '"') {
				collect = 0;
				bounds->count = 0U;
			} else if (ch == ',' && depth == 1U) {
				collect = sqlparser_oracle_list_bounds_append(bounds, pos);
			}
		}
		pos++;
	}
	if (bounds != NULL) bounds->count = 0U;
	return 0;
}

static int sqlparser_oracle_find_matching_paren(
	const char *sql, size_t open_pos, size_t end, size_t *out_close)
{
	return sqlparser_oracle_find_matching_paren_with_bounds(
		sql, open_pos, end, out_close, 0, NULL);
}

static int sqlparser_oracle_find_top_level_word(
	const char *sql,
	size_t start,
	size_t end,
	const char *word,
	size_t *out_pos)
{
	size_t pos;
	size_t depth;

	if (sql == NULL || word == NULL || out_pos == NULL) {
		return 0;
	}
	pos = start;
	depth = 0U;
	while (pos < end) {
		size_t skipped;

		skipped = sqlparser_oracle_skip_quoted_or_comment_span(sql, pos);
		if (skipped > pos) {
			pos = skipped;
			continue;
		}
		if (sql[pos] == '(') {
			depth++;
			pos++;
			continue;
		}
		if (sql[pos] == ')') {
			if (depth > 0U) {
				depth--;
			}
			pos++;
			continue;
		}
		if (depth == 0U && sqlparser_oracle_ascii_word_equal(sql, pos, word)) {
			*out_pos = pos;
			return 1;
		}
		pos++;
	}
	return 0;
}

static sqlparser_status_t sqlparser_oracle_identifier_from_sql(
	const char *sql,
	size_t start,
	size_t end,
	char **out_name,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	size_t pos;

	if (out_name == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "identifier output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_name = NULL;
	start = sqlparser_oracle_trim_left(sql, start, end);
	end = sqlparser_oracle_trim_right(sql, start, end);
	if (start >= end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "identifier must not be empty");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	if (sql[start] != '"') {
		return sqlparser_oracle_trimmed_slice_dup(sql, start, end, out_name, out_error);
	}

	memset(&out, 0, sizeof(out));
	pos = start + 1U;
	while (pos < end) {
		if (sql[pos] == '"') {
			if (pos + 1U < end && sql[pos + 1U] == '"') {
				if (sqlparser_oracle_buffer_append_char(&out, '"', out_error) != SQLPARSER_STATUS_OK) {
					sqlparser_oracle_buffer_release(&out);
					return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
				}
				pos += 2U;
				continue;
			}
			break;
		}
		if (sqlparser_oracle_buffer_append_char(&out, sql[pos], out_error) != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		pos++;
	}
	if (sqlparser_oracle_buffer_finish(&out, out_error) != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
	}
	*out_name = sqlparser_oracle_buffer_take(&out);
	return *out_name != NULL ? SQLPARSER_STATUS_OK : SQLPARSER_STATUS_NO_MEMORY;
}

static sqlparser_status_t sqlparser_oracle_relation_from_sql(
	const char *sql,
	size_t start,
	size_t end,
	sqlparser_dialect_multi_insert_relation_t *relation,
	sqlparser_error_t *out_error)
{
	size_t part_start[3];
	size_t part_end[3];
	size_t count;
	size_t pos;
	size_t object_end;
	size_t link_start;
	size_t link_end;
	int has_link;
	sqlparser_status_t status;

	if (relation == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "relation must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(relation, 0, sizeof(*relation));
	start = sqlparser_oracle_trim_left(sql, start, end);
	end = sqlparser_oracle_trim_right(sql, start, end);
	if (start >= end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "INSERT target relation must not be empty");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	if (sqlparser_oracle_trimmed_slice_dup(sql, start, end, &relation->sql, out_error) != SQLPARSER_STATUS_OK) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
	}

	object_end = end;
	link_start = 0U;
	link_end = 0U;
	has_link = 0;
	count = 0U;
	part_start[count] = start;
	pos = start;
	while (pos < end) {
		size_t skipped;

		skipped = sqlparser_oracle_skip_quoted_or_comment_span(sql, pos);
		if (skipped > pos) {
			pos = skipped;
			continue;
		}
		if (sql[pos] == '@') {
			object_end = sqlparser_oracle_trim_right(sql, start, pos);
			link_start = sqlparser_oracle_trim_left(sql, pos + 1U, end);
			link_end = sqlparser_oracle_identifier_token_end(sql, link_start);
			if (object_end <= start || link_end <= link_start ||
			    link_end != end ||
			    sqlparser_oracle_public_identifier_is_empty(
				    sql, link_start, link_end)) {
				sqlparser_oracle_relation_clear(relation);
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "invalid Oracle database link name");
				return SQLPARSER_STATUS_PARSE_ERROR;
			}
			has_link = 1;
			break;
		}
		if (sql[pos] == '.') {
			if (count >= 2U) {
				sqlparser_oracle_relation_clear(relation);
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "Oracle relation has too many name parts");
				return SQLPARSER_STATUS_UNSUPPORTED;
			}
			part_end[count] = pos;
			count++;
			part_start[count] = pos + 1U;
		}
		pos++;
	}
	part_end[count] = object_end;
	count++;

	status = SQLPARSER_STATUS_OK;
	if (count == 1U) {
		status = sqlparser_oracle_identifier_from_sql(
			sql, part_start[0], part_end[0],
			&relation->table_name, out_error);
	} else if (count == 2U) {
		status = sqlparser_oracle_identifier_from_sql(
			sql, part_start[0], part_end[0],
			&relation->schema_name, out_error);
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_identifier_from_sql(
				sql, part_start[1], part_end[1],
				&relation->table_name, out_error);
		}
	} else {
		status = sqlparser_oracle_identifier_from_sql(
			sql, part_start[0], part_end[0],
			&relation->database_name, out_error);
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_identifier_from_sql(
				sql, part_start[1], part_end[1],
				&relation->schema_name, out_error);
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_identifier_from_sql(
				sql, part_start[2], part_end[2],
				&relation->table_name, out_error);
		}
	}
	if (status == SQLPARSER_STATUS_OK && has_link) {
		status = sqlparser_oracle_identifier_unquote(
			sql, link_start, link_end, &relation->link_name, out_error);
		if (status == SQLPARSER_STATUS_OK) {
			relation->link_sql = sqlparser_strndup(
				sql + link_start, link_end - link_start);
			if (relation->link_sql == NULL) {
				sqlparser_error_set_message(
					out_error, SQLPARSER_STATUS_NO_MEMORY,
					"out of memory");
				status = SQLPARSER_STATUS_NO_MEMORY;
			}
		}
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_relation_clear(relation);
		return status;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_parse_column_list_with_bounds(
	const char *sql,
	size_t start,
	size_t end,
	sqlparser_dialect_multi_insert_column_t **out_columns,
	size_t *out_count,
	int *span_safe,
	const sqlparser_oracle_list_bounds_t *bounds,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_column_t *columns;
	size_t count;
	size_t capacity;
	size_t item_start;
	size_t pos;
	size_t boundary_index = 0U;
	int use_bounds;
	int name_state = 0;

	if (out_columns == NULL || out_count == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "column list outputs must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_columns = NULL;
	*out_count = 0U;
	columns = NULL;
	count = 0U;
	capacity = 0U;
	item_start = start;
	pos = start;
	use_bounds = sqlparser_oracle_list_bounds_usable(
		bounds, SQLPARSER_ORACLE_LIST_COLUMNS, start, end);
	while (pos <= end) {
		int at_end;
		size_t skipped;

		if (use_bounds) {
			pos = bounds->ends[boundary_index++];
			at_end = pos == end;
		} else {
			at_end = pos == end;
			skipped = !at_end ? sqlparser_oracle_skip_quoted_or_comment_span(sql, pos) : pos;
			if (skipped > pos) {
				*span_safe = 0;
				pos = skipped;
				continue;
			}
			if (!at_end && sql[pos] != ',' &&
			    !sqlparser_oracle_span_name_byte((unsigned char)sql[pos], 0, &name_state)) *span_safe = 0;
		}
		if (at_end || sql[pos] == ',') {
			size_t item_end;
			sqlparser_dialect_multi_insert_column_t *next;

			/* A cached column list proved every original name check safe.
			 * Never promote an already-false caller proof. */
			if (!use_bounds && name_state == 0) *span_safe = 0;
			name_state = 0;
			if (count == capacity) {
				size_t next_capacity;

				next_capacity = capacity == 0U ? 4U : capacity * 2U;
				if (next_capacity < capacity) {
					sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
					goto fail;
				}
				next = (sqlparser_dialect_multi_insert_column_t *)realloc(columns, next_capacity * sizeof(*next));
				if (next == NULL) {
					sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
					goto fail;
				}
				columns = next;
				capacity = next_capacity;
			}
			memset(&columns[count], 0, sizeof(columns[count]));
			item_end = sqlparser_oracle_trim_right(sql, item_start, pos);
			item_start = sqlparser_oracle_trim_left(sql, item_start, item_end);
			if (item_start >= item_end) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "column list contains an empty item");
				goto fail;
			}
			if (sqlparser_oracle_trimmed_slice_dup(sql, item_start, item_end, &columns[count].sql, out_error) != SQLPARSER_STATUS_OK ||
			    sqlparser_oracle_identifier_from_sql(sql, item_start, item_end, &columns[count].name, out_error) != SQLPARSER_STATUS_OK) {
				free(columns[count].name);
				free(columns[count].sql);
				goto fail;
			}
			count++;
			item_start = pos + 1U;
		}
		pos++;
	}

	*out_columns = columns;
	*out_count = count;
	return SQLPARSER_STATUS_OK;

fail:
	if (columns != NULL) {
		size_t index;

		for (index = 0U; index < count; index++) {
			free(columns[index].name);
			free(columns[index].sql);
		}
		free(columns);
	}
	return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
}

static inline sqlparser_status_t sqlparser_oracle_parse_column_list(
	const char *sql, size_t start, size_t end,
	sqlparser_dialect_multi_insert_column_t **out_columns, size_t *out_count,
	int *span_safe, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_parse_column_list_with_bounds(
		sql, start, end, out_columns, out_count, span_safe, NULL, out_error);
}

static int sqlparser_oracle_text_is_integer_literal(const char *text)
{
	size_t pos;

	if (text == NULL || text[0] == '\0') {
		return 0;
	}
	pos = (text[0] == '+' || text[0] == '-') ? 1U : 0U;
	if (!isdigit((unsigned char)text[pos])) {
		return 0;
	}
	while (isdigit((unsigned char)text[pos])) {
		pos++;
	}
	return text[pos] == '\0';
}

static int sqlparser_oracle_text_is_float_literal(const char *text)
{
	size_t pos;
	int saw_digit;
	int saw_dot;

	if (text == NULL || text[0] == '\0') {
		return 0;
	}
	pos = (text[0] == '+' || text[0] == '-') ? 1U : 0U;
	saw_digit = 0;
	saw_dot = 0;
	while (text[pos] != '\0') {
		if (isdigit((unsigned char)text[pos])) {
			saw_digit = 1;
			pos++;
			continue;
		}
		if (text[pos] == '.' && !saw_dot) {
			saw_dot = 1;
			pos++;
			continue;
		}
		return 0;
	}
	return saw_digit && saw_dot;
}

static int sqlparser_oracle_ascii_text_equal(const char *left, const char *right)
{
	size_t index;

	if (left == NULL || right == NULL) {
		return 0;
	}
	for (index = 0U; left[index] != '\0' && right[index] != '\0'; index++) {
		if (tolower((unsigned char)left[index]) != tolower((unsigned char)right[index])) {
			return 0;
		}
	}
	return left[index] == '\0' && right[index] == '\0';
}

typedef enum {
	SQLPARSER_ORACLE_VALUE_FACT_UNKNOWN = 0,
	SQLPARSER_ORACLE_VALUE_FACT_STRING,
	SQLPARSER_ORACLE_VALUE_FACT_INTEGER,
	SQLPARSER_ORACLE_VALUE_FACT_FLOAT,
	SQLPARSER_ORACLE_VALUE_FACT_NULL,
	SQLPARSER_ORACLE_VALUE_FACT_SQLVALUE
} sqlparser_oracle_value_fact_class_t;

/* Issued for one complete token and consumed within its constructor call.
 * No borrowed pointer or fact is retained in dialect/handle state. */
typedef struct {
	size_t length;
	int identity_kind;
	sqlparser_oracle_value_fact_class_t literal_class;
} sqlparser_oracle_value_facts_t;

static sqlparser_status_t sqlparser_oracle_unquote_string_literal_with_length(
	const char *text,
	size_t len,
	char **out_value,
	uint32_t *out_lexical_flags,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	size_t pos;
	int ordinary = 1;

	if (out_value == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "literal output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_value = NULL;
	if (len < 2U || text[0] != '\'' || text[len - 1U] != '\'') {
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	memset(&out, 0, sizeof(out));
	pos = 1U;
	while (pos + 1U < len) {
		char value = text[pos];
		int doubled = value == '\'' && pos + 1U < len - 1U && text[pos + 1U] == '\'';
		/* Record exactly the legacy decoder's fact: a doubled quote bypasses
		 * the ordinary-character check, but every other quote/control does not. */
		if (!doubled && (value == '\'' || value == '\\' ||
		    (unsigned char)value < 32U || (unsigned char)value == 127U))
			ordinary = 0;
		/* This local buffer starts empty and only grows by decoded bytes.
		 * Reserve at exactly the old append_char capacity crossings, including
		 * its initial 256-byte allocation and subsequent doubling. Preserve the
		 * same byte/NUL stores and failure cleanup; empty strings still finish
		 * below and allocate there. No ownership or allocation schedule changes. */
		if (out.capacity == 0U || out.len >= out.capacity - 1U) {
			if (sqlparser_oracle_buffer_reserve(&out, 1U, out_error) != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
			}
		}
		out.data[out.len++] = value;
		out.data[out.len] = '\0';
		pos += doubled ? 2U : 1U;
	}
	if (sqlparser_oracle_buffer_finish(&out, out_error) != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
	}
	*out_value = sqlparser_oracle_buffer_take(&out);
	if (*out_value != NULL && ordinary && out_lexical_flags != NULL)
		*out_lexical_flags |= SQLPARSER_ORACLE_CELL_ORDINARY_STRING;
	return *out_value != NULL ? SQLPARSER_STATUS_OK : SQLPARSER_STATUS_NO_MEMORY;
}

static sqlparser_status_t sqlparser_oracle_unquote_string_literal(
	const char *text, char **out_value, uint32_t *out_lexical_flags,
	sqlparser_error_t *out_error)
{
	/* The old NULL-output error must still precede any read of text. */
	size_t length = out_value != NULL && text != NULL ? strlen(text) : 0U;
	return sqlparser_oracle_unquote_string_literal_with_length(
		text, length, out_value, out_lexical_flags, out_error);
}

static sqlparser_status_t sqlparser_oracle_value_fill_literal_with_facts(
	sqlparser_dialect_multi_insert_value_t *value,
	uint32_t *out_lexical_flags,
	const sqlparser_oracle_value_facts_t *facts,
	sqlparser_error_t *out_error)
{
	long long integer_value;
	char *endptr;
	sqlparser_oracle_value_fact_class_t literal_class;
	const char *literal_sql;
	int prefixed_string;

	if (value == NULL || value->public_sql == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	literal_class = facts != NULL && facts->identity_kind != 0 ?
		facts->literal_class : SQLPARSER_ORACLE_VALUE_FACT_UNKNOWN;
	prefixed_string = literal_class == SQLPARSER_ORACLE_VALUE_FACT_UNKNOWN &&
		sqlparser_oracle_is_prefixed_string_literal(value->public_sql) &&
		value->parser_sql != NULL && value->parser_sql[0] == '\'' &&
		value->parser_sql[sqlparser_oracle_skip_quoted_or_comment_span(value->parser_sql, 0U)] == '\0';
	literal_sql = prefixed_string ? value->parser_sql : value->public_sql;
	if (literal_class == SQLPARSER_ORACLE_VALUE_FACT_NULL ||
	    (literal_class == SQLPARSER_ORACLE_VALUE_FACT_UNKNOWN &&
	     sqlparser_oracle_ascii_text_equal(value->public_sql, "null"))) {
		value->has_literal = 1;
		value->literal.kind = SQLPARSER_LITERAL_KIND_NULL;
		return SQLPARSER_STATUS_OK;
	}
	if (literal_class == SQLPARSER_ORACLE_VALUE_FACT_STRING ||
	    prefixed_string ||
	    (literal_class == SQLPARSER_ORACLE_VALUE_FACT_UNKNOWN && value->public_sql[0] == '\'')) {
		sqlparser_status_t status = literal_class == SQLPARSER_ORACLE_VALUE_FACT_STRING ?
			sqlparser_oracle_unquote_string_literal_with_length(value->public_sql,
				facts->length, &value->literal_string_value, out_lexical_flags, out_error) :
			sqlparser_oracle_unquote_string_literal(literal_sql,
				&value->literal_string_value, prefixed_string ? NULL : out_lexical_flags, out_error);
		/* Keep the existing non-OK decoder behavior, including retained error. */
		if (status != SQLPARSER_STATUS_OK) {
			return SQLPARSER_STATUS_OK;
		}
		value->has_literal = 1;
		value->literal.kind = SQLPARSER_LITERAL_KIND_STRING;
		value->literal.string_type = value->public_sql[0] == '\'' ? SQLPARSER_STRING_TYPE_PLAIN :
			sqlparser_dialect_string_type(value->public_sql, strlen(value->public_sql));
		value->literal.string_value = value->literal_string_value;
		return SQLPARSER_STATUS_OK;
	}
	if (literal_class == SQLPARSER_ORACLE_VALUE_FACT_INTEGER ||
	    (literal_class == SQLPARSER_ORACLE_VALUE_FACT_UNKNOWN &&
	     sqlparser_oracle_text_is_integer_literal(value->public_sql))) {
		endptr = NULL;
		integer_value = strtoll(value->public_sql, &endptr, 10);
		if (endptr != NULL && *endptr == '\0') {
			value->has_literal = 1;
			value->literal.kind = SQLPARSER_LITERAL_KIND_INTEGER;
			value->literal.integer_value = integer_value;
		}
		return SQLPARSER_STATUS_OK;
	}
	if (literal_class == SQLPARSER_ORACLE_VALUE_FACT_FLOAT ||
	    (literal_class == SQLPARSER_ORACLE_VALUE_FACT_UNKNOWN &&
	     sqlparser_oracle_text_is_float_literal(value->public_sql))) {
		value->literal_float_value = sqlparser_strdup(value->public_sql);
		if (value->literal_float_value == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		value->has_literal = 1;
		value->literal.kind = SQLPARSER_LITERAL_KIND_FLOAT;
		value->literal.float_value = value->literal_float_value;
	}
	return SQLPARSER_STATUS_OK;
}

static inline sqlparser_status_t sqlparser_oracle_value_fill_literal(
	sqlparser_dialect_multi_insert_value_t *value,
	uint32_t *out_lexical_flags, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_value_fill_literal_with_facts(value, out_lexical_flags, NULL, out_error);
}

/* One complete-token identity proof can also carry the literal category it
 * already established. Unknown syntax keeps preprocessing and classification,
 * including prefixed/alternative strings, binds, comments and expressions. */
static int sqlparser_oracle_value_identity_facts(
	const char *text, sqlparser_oracle_value_facts_t *facts)
{
	static const char *const sqlvalue_keywords[] = {
		"current_date", "current_time", "current_timestamp",
		"localtime", "localtimestamp", "current_role", "current_user",
		"session_user", "user", "current_catalog", "current_schema"
	};
	size_t pos, index;
	int saw_digit, saw_dot;

	memset(facts, 0, sizeof(*facts));
	if (text == NULL || text[0] == '\0') return 0;
	if (text[0] == '\'') {
		for (pos = 1U; text[pos] != '\0'; pos++) {
			unsigned char c = (unsigned char)text[pos];
			if (c < 32U || c == 127U || c == '\\') return 0;
			if (c != '\'') continue;
			if (text[pos + 1U] == '\'') {
				pos++;
				continue;
			}
			if (text[pos + 1U] != '\0') return 0;
			facts->length = pos + 1U;
			facts->identity_kind = 1;
			facts->literal_class = SQLPARSER_ORACLE_VALUE_FACT_STRING;
			return 1; /* Exactly one ordinary String token. */
		}
		return 0;
	}
	if ((text[0] >= '0' && text[0] <= '9') ||
	    text[0] == '+' || text[0] == '-' || text[0] == '.') {
		pos = (text[0] == '+' || text[0] == '-') ? 1U : 0U;
		saw_digit = saw_dot = 0;
		for (; text[pos] != '\0'; pos++) {
			if (text[pos] >= '0' && text[pos] <= '9') saw_digit = 1;
			else if (text[pos] == '.' && !saw_dot) saw_dot = 1;
			else return 0;
		}
		if (!saw_digit) return 0;
		facts->length = pos;
		facts->identity_kind = 2;
		facts->literal_class = saw_dot ? SQLPARSER_ORACLE_VALUE_FACT_FLOAT :
			SQLPARSER_ORACLE_VALUE_FACT_INTEGER;
		return 2;
	}
	if (sqlparser_oracle_ascii_text_equal(text, "null")) {
		facts->length = 4U;
		facts->identity_kind = 2;
		facts->literal_class = SQLPARSER_ORACLE_VALUE_FACT_NULL;
		return 2;
	}
	/* These are the complete bare SQLValueFunction token alternatives in the
 * native grammar. Precision arguments and other function forms still use the
 * legacy path. None contains a rewrite keyword, bind, quote or DB-link. */
	for (index = 0U; index < sizeof(sqlvalue_keywords) / sizeof(sqlvalue_keywords[0]); index++) {
		if (sqlparser_oracle_ascii_text_equal(text, sqlvalue_keywords[index])) {
			facts->length = strlen(sqlvalue_keywords[index]);
			facts->identity_kind = 2;
			/* Keep locale-folded high-byte spellings on the old literal
			 * classifier, while retaining the original identity/length fact. */
			for (pos = 0U; pos < facts->length; pos++)
				if ((unsigned char)text[pos] >= 0x80U) break;
			if (pos == facts->length)
				facts->literal_class = SQLPARSER_ORACLE_VALUE_FACT_SQLVALUE;
			return 2;
		}
	}
	return 0;
}

static inline int sqlparser_oracle_value_identity_kind(const char *text, size_t *out_length)
{
	sqlparser_oracle_value_facts_t facts;
	int kind = sqlparser_oracle_value_identity_facts(text, &facts);
	if (kind != 0) *out_length = facts.length;
	return kind;
}

static sqlparser_status_t sqlparser_oracle_preprocess_value_text_with_facts(
	const char *input_sql,
	sqlparser_oracle_state_t *state,
	char **out_sql,
	int *out_span_safe,
	sqlparser_oracle_value_facts_t *out_facts,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	sqlparser_status_t status;
	sqlparser_oracle_value_facts_t facts;
	int identity_kind = sqlparser_oracle_value_identity_facts(input_sql, &facts);

	if (out_facts != NULL) memset(out_facts, 0, sizeof(*out_facts));
	if (out_span_safe != NULL) *out_span_safe = identity_kind != 0;
	if (identity_kind == 0)
		return sqlparser_oracle_preprocess_text(input_sql, state, out_sql, out_error);
	memset(&out, 0, sizeof(out));
	/* Preserve the legacy first allocation (realloc(NULL, strlen + 1)), its
 * error, and its position before any state update. The complete identity
 * proof establishes that the old append/finish calls cannot allocate again. */
	status = sqlparser_oracle_buffer_reserve_input_length(&out, facts.length, out_error);
	if (status != SQLPARSER_STATUS_OK) return status;
	memcpy(out.data, input_sql, facts.length + 1U);
	out.len = facts.length;
	if (identity_kind == 1) state->national_literals.literal_count++;
	*out_sql = sqlparser_oracle_buffer_take(&out);
	/* Consumers receive identity only after the original byte copy succeeds. */
	if (out_facts != NULL) *out_facts = facts;
	return SQLPARSER_STATUS_OK;
}

static inline sqlparser_status_t sqlparser_oracle_preprocess_value_text(
	const char *input_sql, sqlparser_oracle_state_t *state, char **out_sql,
	int *out_span_safe, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_value_text_with_facts(
		input_sql, state, out_sql, out_span_safe, NULL, out_error);
}

static sqlparser_status_t sqlparser_oracle_parse_value_item_with_span_proof(
	const char *sql,
	size_t start,
	size_t end,
	sqlparser_oracle_state_t *state,
	sqlparser_dialect_multi_insert_value_t *out_value,
	uint32_t *out_lexical_flags,
	int *out_span_safe,
	sqlparser_error_t *out_error)
{
	sqlparser_bind_token_t bind_token;
	const char *key_start;
	size_t key_len;
	size_t sql_len;
	sqlparser_bind_kind_t bind_kind;
	size_t occurrence_before;
	sqlparser_status_t status;
	sqlparser_oracle_value_facts_t facts;

	if (out_value == NULL || state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "value arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(out_value, 0, sizeof(*out_value));
	if (out_lexical_flags != NULL) *out_lexical_flags = 0U;
	status = sqlparser_oracle_trimmed_slice_dup(sql, start, end, &out_value->public_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	occurrence_before = state->bind_occurrence_count;
	status = sqlparser_oracle_preprocess_value_text_with_facts(out_value->public_sql,
		state, &out_value->parser_sql, out_span_safe, &facts, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_value_clear(out_value);
		return status;
	}
	sql_len = facts.identity_kind != 0 ? facts.length : strlen(out_value->public_sql);
	/* Identity preprocessing never increments bind_occurrence_count, so the
	 * original exact-token/count predicate would necessarily be false. */
	if (facts.identity_kind == 0 && sqlparser_bind_token_exact(
		    SQLPARSER_DIALECT_ORACLE,
		    out_value->public_sql,
		    sql_len,
		    0U,
		    sql_len,
		    &bind_token) &&
	    state->bind_occurrence_count == occurrence_before + 1U) {
		bind_kind = bind_token.kind;
		key_start = bind_token.key_length > 0U ?
			out_value->public_sql + bind_token.key_start :
			NULL;
		key_len = bind_token.key_length;
		out_value->has_bind = 1;
		out_value->bind_kind = bind_kind;
		if (bind_kind == SQLPARSER_BIND_KIND_POSITIONAL && key_start == NULL) {
			(void)snprintf(out_value->bind, sizeof(out_value->bind), "%lu", (unsigned long)(occurrence_before + 1U));
		} else {
			if (key_len >= sizeof(out_value->bind)) {
				sqlparser_oracle_value_clear(out_value);
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "bind key is too long");
				return SQLPARSER_STATUS_RESOURCE_LIMIT;
			}
			memcpy(out_value->bind, key_start, key_len);
			out_value->bind[key_len] = '\0';
		}
		if (sql_len >= sizeof(out_value->bind_sql)) {
			sqlparser_oracle_value_clear(out_value);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "bind SQL is too long");
			return SQLPARSER_STATUS_RESOURCE_LIMIT;
		}
		memcpy(out_value->bind_sql, out_value->public_sql, sql_len);
		out_value->bind_sql[sql_len] = '\0';
		out_value->bind_position = occurrence_before + 1U;
		out_value->has_bind_position = 1;
	} else {
		status = sqlparser_oracle_value_fill_literal_with_facts(
			out_value, out_lexical_flags, &facts, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_value_clear(out_value);
			return status;
		}
	}
	if (out_lexical_flags != NULL && (facts.identity_kind != 0 ||
	    strcmp(out_value->public_sql, out_value->parser_sql) == 0))
		*out_lexical_flags |= SQLPARSER_ORACLE_CELL_IDENTITY;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_parse_value_item(
	const char *sql, size_t start, size_t end, sqlparser_oracle_state_t *state,
	sqlparser_dialect_multi_insert_value_t *out_value,
	uint32_t *out_lexical_flags, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_parse_value_item_with_span_proof(
		sql, start, end, state, out_value, out_lexical_flags, NULL, out_error);
}

static void sqlparser_oracle_discard_cell_spans(sqlparser_dialect_multi_insert_t *multi)
{
	free(multi->oracle_spans);
	multi->oracle_spans = NULL;
	multi->oracle_span_count = multi->oracle_span_capacity = 0U;
	multi->oracle_spans_complete = 0;
	multi->oracle_generic_spans_equivalent = 0;
}

/* Optional facts are emitted at the constructor's existing cell boundary.
 * Allocation/range misses discard the whole partial proof, not the parse. */
static void sqlparser_oracle_record_cell_span(sqlparser_dialect_multi_insert_t *multi,
	const char *sql, size_t start, size_t end, uint32_t flags, int *span_safe)
{
	sqlparser_oracle_cell_span_t *next;
	size_t capacity;
	if (!multi->oracle_spans_complete) return;
	start = sqlparser_oracle_span_trim_left(sql, start, end, span_safe);
	end = sqlparser_oracle_span_trim_right(sql, start, end, span_safe);
	if (start > UINT32_MAX || end > UINT32_MAX || end < start ||
	    multi->oracle_span_count >= UINT32_MAX) goto disable;
	if (multi->oracle_span_count == multi->oracle_span_capacity) {
		capacity = multi->oracle_span_capacity == 0U ? 64U : multi->oracle_span_capacity * 2U;
		if (capacity < multi->oracle_span_capacity || capacity > UINT32_MAX ||
		    capacity > SIZE_MAX / sizeof(*next)) goto disable;
		next = (sqlparser_oracle_cell_span_t *)realloc(multi->oracle_spans, capacity * sizeof(*next));
		if (next == NULL) goto disable;
		multi->oracle_spans = next;
		multi->oracle_span_capacity = capacity;
	}
	next = &multi->oracle_spans[multi->oracle_span_count++];
	next->source_start = (uint32_t)start;
	next->source_length = (uint32_t)(end - start);
	next->lexical_flags = flags;
	if ((flags & SQLPARSER_ORACLE_CELL_IDENTITY) == 0U) multi->oracle_spans_identity = 0;
	return;
disable:
	sqlparser_oracle_discard_cell_spans(multi);
}

typedef struct {
	size_t start;
	size_t length;
	size_t decoded_length;
	sqlparser_oracle_value_fact_class_t literal_class;
} sqlparser_oracle_compact_value_facts_t;

static int sqlparser_oracle_compact_ascii_space(unsigned char ch)
{
	return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
}

/* A complete, bounded semantic pass precedes every owning allocation. Bounds
 * alone prove only delimiters. High bytes are permitted only inside strings. */
static int sqlparser_oracle_try_compact_value_facts(
	const char *sql, const sqlparser_oracle_list_bounds_t *bounds,
	sqlparser_oracle_compact_value_facts_t *facts)
{
	static const char *const keywords[] = {
		"null", "current_date", "current_time", "current_timestamp",
		"localtime", "localtimestamp", "current_role", "current_user",
		"session_user", "user", "current_catalog", "current_schema"
	};
	size_t index, start = bounds->start;
	for (index = 0U; index < bounds->count; index++) {
		size_t end = bounds->ends[index], pos, key;
		sqlparser_oracle_compact_value_facts_t *fact = &facts[index];
		int saw_digit = 0, saw_dot = 0, found = 0;
		if (end < start || end > bounds->close) return 0;
		while (start < end && sqlparser_oracle_compact_ascii_space((unsigned char)sql[start])) start++;
		while (end > start && sqlparser_oracle_compact_ascii_space((unsigned char)sql[end - 1U])) end--;
		if (start == end) return 0;
		fact->start = start;
		fact->length = end - start;
		fact->decoded_length = 0U;
		if (sql[start] == '\'') {
			pos = start + 1U;
			while (pos < end) {
				unsigned char ch = (unsigned char)sql[pos++];
				if (ch < 32U || ch == 127U || ch == '\\') return 0;
				if (ch == '\'') {
					if (pos == end) { found = 1; break; }
					if (sql[pos] != '\'') return 0;
					pos++;
				}
				fact->decoded_length++;
			}
			if (!found) return 0;
			fact->literal_class = SQLPARSER_ORACLE_VALUE_FACT_STRING;
		} else if ((sql[start] >= '0' && sql[start] <= '9') ||
		           sql[start] == '+' || sql[start] == '-' || sql[start] == '.') {
			pos = start + ((sql[start] == '+' || sql[start] == '-') ? 1U : 0U);
			for (; pos < end; pos++) {
				if (sql[pos] >= '0' && sql[pos] <= '9') saw_digit = 1;
				else if (sql[pos] == '.' && !saw_dot) saw_dot = 1;
				else return 0;
			}
			if (!saw_digit) return 0;
			fact->literal_class = saw_dot ? SQLPARSER_ORACLE_VALUE_FACT_FLOAT :
				SQLPARSER_ORACLE_VALUE_FACT_INTEGER;
		} else {
			for (key = 0U; key < sizeof(keywords) / sizeof(keywords[0]); key++) {
				if (strlen(keywords[key]) != fact->length) continue;
				for (pos = 0U; pos < fact->length; pos++) {
					unsigned char ch = (unsigned char)sql[start + pos];
					if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
					if (ch != (unsigned char)keywords[key][pos]) break;
				}
				if (pos == fact->length) { found = 1; break; }
			}
			if (!found) return 0;
			fact->literal_class = key == 0U ? SQLPARSER_ORACLE_VALUE_FACT_NULL :
				SQLPARSER_ORACLE_VALUE_FACT_SQLVALUE;
		}
		start = bounds->ends[index] + 1U;
	}
	return 1;
}

/* Fresh-native simple VALUES trial only. One bounded pass establishes both
 * delimiters and the same compact semantic facts. All scratch is unpublished
 * until the complete branch is proved. A miss leaves the original scanner,
 * diagnostics, bounds fallback and constructor wholly responsible. */
static int sqlparser_oracle_try_scan_compact_values(
	const char *sql, size_t open, size_t end, size_t *out_close,
	sqlparser_oracle_list_bounds_t *out_bounds,
	sqlparser_oracle_compact_value_facts_t *out_facts)
{
	static const struct { const char *text; size_t length; } keywords[] = {
		{"null", sizeof("null") - 1U},
		{"current_date", sizeof("current_date") - 1U},
		{"current_time", sizeof("current_time") - 1U},
		{"current_timestamp", sizeof("current_timestamp") - 1U},
		{"localtime", sizeof("localtime") - 1U},
		{"localtimestamp", sizeof("localtimestamp") - 1U},
		{"current_role", sizeof("current_role") - 1U},
		{"current_user", sizeof("current_user") - 1U},
		{"session_user", sizeof("session_user") - 1U},
		{"user", sizeof("user") - 1U},
		{"current_catalog", sizeof("current_catalog") - 1U},
		{"current_schema", sizeof("current_schema") - 1U}
	};
	sqlparser_oracle_list_bounds_t bounds;
	sqlparser_oracle_compact_value_facts_t facts[SQLPARSER_ORACLE_LIST_BOUND_CAPACITY];
	size_t pos = open + 1U, count = 0U;

	/* Caller already checked this delimiter; retain an explicit local guard. */
	if (open >= end || sql[open] != '(') return 0;
	memset(&bounds, 0, sizeof(bounds));
	bounds.start = pos;
	bounds.kind = SQLPARSER_ORACLE_LIST_VALUES;
	for (;;) {
		sqlparser_oracle_compact_value_facts_t *fact;
		size_t token_end;
		if (count == SQLPARSER_ORACLE_LIST_BOUND_CAPACITY) return 0;
		while (pos < end && sqlparser_oracle_compact_ascii_space((unsigned char)sql[pos])) pos++;
		if (pos == end) return 0;
		fact = &facts[count];
		fact->start = pos;
		fact->decoded_length = 0U;
		if (sql[pos] == '\'') {
			int closed = 0;
			pos++;
			while (pos < end) {
				unsigned char ch = (unsigned char)sql[pos++];
				if (ch < 32U || ch == 127U || ch == '\\') return 0;
				if (ch == '\'') {
					if (pos < end && sql[pos] == '\'') pos++;
					else { closed = 1; break; }
				}
				fact->decoded_length++;
			}
			if (!closed) return 0;
			fact->literal_class = SQLPARSER_ORACLE_VALUE_FACT_STRING;
		} else if ((sql[pos] >= '0' && sql[pos] <= '9') ||
		           sql[pos] == '+' || sql[pos] == '-' || sql[pos] == '.') {
			int saw_digit = 0, saw_dot = 0;
			if (sql[pos] == '+' || sql[pos] == '-') pos++;
			while (pos < end) {
				unsigned char ch = (unsigned char)sql[pos];
				if (ch >= '0' && ch <= '9') saw_digit = 1;
				else if (ch == '.' && !saw_dot) saw_dot = 1;
				else break;
				pos++;
			}
			if (!saw_digit) return 0;
			fact->literal_class = saw_dot ? SQLPARSER_ORACLE_VALUE_FACT_FLOAT :
				SQLPARSER_ORACLE_VALUE_FACT_INTEGER;
		} else {
			char folded[sizeof("current_timestamp") - 1U];
			size_t length = 0U, key;
			while (pos < end) {
				unsigned char ch = (unsigned char)sql[pos];
				if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
				if (!((ch >= 'a' && ch <= 'z') || ch == '_')) break;
				if (length == sizeof(folded)) return 0;
				folded[length++] = (char)ch;
				pos++;
			}
			for (key = 0U; key < sizeof(keywords) / sizeof(keywords[0]); key++) {
				if (length == keywords[key].length &&
				    memcmp(folded, keywords[key].text, length) == 0) break;
			}
			if (key == sizeof(keywords) / sizeof(keywords[0])) return 0;
			fact->literal_class = key == 0U ? SQLPARSER_ORACLE_VALUE_FACT_NULL :
				SQLPARSER_ORACLE_VALUE_FACT_SQLVALUE;
		}
		token_end = pos;
		while (pos < end && sqlparser_oracle_compact_ascii_space((unsigned char)sql[pos])) pos++;
		if (pos == end || (sql[pos] != ',' && sql[pos] != ')')) return 0;
		fact->length = token_end - fact->start;
		bounds.ends[count++] = pos;
		if (sql[pos] == ')') {
			bounds.count = count;
			bounds.close = pos;
			bounds.complete = 1;
			*out_close = pos;
			*out_bounds = bounds;
			memcpy(out_facts, facts, count * sizeof(*facts));
			return 1;
		}
		pos++;
	}
}

/* Exactly one owning block. All three slices, when present, are disjoint. */
static sqlparser_status_t sqlparser_oracle_compact_text_block(
	const char *text, size_t length, size_t literal_bytes,
	sqlparser_oracle_compact_value_t *value, char **out_literal,
	sqlparser_error_t *out_error)
{
	size_t text_bytes, total;
	char *block;
	if (length == SIZE_MAX) goto no_memory;
	text_bytes = length + 1U;
	if (text_bytes > SIZE_MAX / 2U || literal_bytes > SIZE_MAX - 2U * text_bytes)
		goto no_memory;
	total = 2U * text_bytes + literal_bytes;
	block = (char *)malloc(total);
	if (block == NULL) goto no_memory;
	memcpy(block, text, length);
	block[length] = '\0';
	memcpy(block + text_bytes, block, text_bytes);
	value->public_sql = block;
	value->parser_sql = block + text_bytes;
	*out_literal = literal_bytes != 0U ? block + 2U * text_bytes : NULL;
	return SQLPARSER_STATUS_OK;
no_memory:
	sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
	return SQLPARSER_STATUS_NO_MEMORY;
}

static sqlparser_status_t sqlparser_oracle_construct_compact_value_list(
	const char *sql, const sqlparser_oracle_list_bounds_t *bounds,
	const sqlparser_oracle_compact_value_facts_t *facts,
	sqlparser_oracle_state_t *state, sqlparser_dialect_multi_insert_t *multi,
	sqlparser_dialect_multi_insert_branch_t *branch, int *span_safe,
	sqlparser_error_t *out_error)
{
	size_t index, item_start = bounds->start;
	branch->cell_storage = SQLPARSER_ORACLE_CELL_STORAGE_COMPACT;
	if (bounds->count > SIZE_MAX / sizeof(*branch->oracle_compact_cells)) goto no_memory;
	branch->oracle_compact_cells = (sqlparser_oracle_compact_value_t *)calloc(
		bounds->count, sizeof(*branch->oracle_compact_cells));
	if (branch->oracle_compact_cells == NULL) goto no_memory;
	for (index = 0U; index < bounds->count; index++) {
		const sqlparser_oracle_compact_value_facts_t *fact = &facts[index];
		sqlparser_oracle_compact_value_t *value = &branch->oracle_compact_cells[index];
		size_t literal_bytes = 0U;
		char *literal_text;
		uint32_t flags = SQLPARSER_ORACLE_CELL_IDENTITY;
		if (fact->literal_class == SQLPARSER_ORACLE_VALUE_FACT_STRING)
			literal_bytes = fact->decoded_length + 1U;
		else if (fact->literal_class == SQLPARSER_ORACLE_VALUE_FACT_FLOAT) {
			if (fact->length == SIZE_MAX) goto no_memory;
			literal_bytes = fact->length + 1U;
		}
		if (sqlparser_oracle_compact_text_block(sql + fact->start, fact->length,
			literal_bytes, value, &literal_text, out_error) != SQLPARSER_STATUS_OK)
			return SQLPARSER_STATUS_NO_MEMORY;
		if (fact->literal_class == SQLPARSER_ORACLE_VALUE_FACT_STRING) {
			size_t read, write = 0U;
			/* The bounded pass proved exactly the old decoder's ordinary form. */
			for (read = 1U; read + 1U < fact->length; read++) {
				char ch = value->public_sql[read];
				literal_text[write++] = ch;
				if (ch == '\'') read++;
			}
			literal_text[write] = '\0';
			value->has_literal = 1;
			value->literal.kind = SQLPARSER_LITERAL_KIND_STRING;
			value->literal.string_type = SQLPARSER_STRING_TYPE_PLAIN;
			value->literal.string_value = literal_text;
			state->national_literals.literal_count++;
			flags |= SQLPARSER_ORACLE_CELL_ORDINARY_STRING;
		} else if (fact->literal_class == SQLPARSER_ORACLE_VALUE_FACT_INTEGER) {
			char *endptr = NULL;
			long long integer = strtoll(value->public_sql, &endptr, 10);
			if (endptr != NULL && *endptr == '\0') {
				value->has_literal = 1;
				value->literal.kind = SQLPARSER_LITERAL_KIND_INTEGER;
				value->literal.integer_value = integer;
			}
		} else if (fact->literal_class == SQLPARSER_ORACLE_VALUE_FACT_FLOAT) {
			memcpy(literal_text, value->public_sql, fact->length + 1U);
			value->has_literal = 1;
			value->literal.kind = SQLPARSER_LITERAL_KIND_FLOAT;
			value->literal.float_value = literal_text;
		} else if (fact->literal_class == SQLPARSER_ORACLE_VALUE_FACT_NULL) {
			value->has_literal = 1;
			value->literal.kind = SQLPARSER_LITERAL_KIND_NULL;
		}
		/* Partial cleanup sees only fully prepared owning records. */
		branch->cell_count++;
		sqlparser_oracle_record_cell_span(multi, sql, item_start, bounds->ends[index], flags, span_safe);
		item_start = bounds->ends[index] + 1U;
	}
	return SQLPARSER_STATUS_OK;
no_memory:
	sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
	return SQLPARSER_STATUS_NO_MEMORY;
}

static sqlparser_status_t sqlparser_oracle_parse_value_list_with_bounds(
	const char *sql,
	size_t start,
	size_t end,
	sqlparser_oracle_state_t *state,
	sqlparser_dialect_multi_insert_t *multi,
	sqlparser_dialect_multi_insert_value_t **out_values,
	size_t *out_count,
	int *span_safe,
	const sqlparser_oracle_list_bounds_t *bounds,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_value_t *values;
	size_t count;
	size_t capacity;
	size_t item_start;
	size_t pos;
	size_t depth;
	size_t boundary_index = 0U;
	int use_bounds;

	if (out_values == NULL || out_count == NULL || state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "value list arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_values = NULL;
	*out_count = 0U;
	values = NULL;
	count = 0U;
	capacity = 0U;
	item_start = start;
	pos = start;
	depth = 0U;
	use_bounds = sqlparser_oracle_list_bounds_usable(
		bounds, SQLPARSER_ORACLE_LIST_VALUES, start, end);
	while (pos <= end) {
		int at_end;
		size_t skipped;

		if (use_bounds) {
			pos = bounds->ends[boundary_index++];
			at_end = pos == end;
		} else {
			at_end = pos == end;
			skipped = !at_end ? sqlparser_oracle_skip_quoted_or_comment_span(sql, pos) : pos;
			if (skipped > pos) {
				pos = skipped;
				continue;
			}
			if (!at_end && sql[pos] == '(') {
				depth++;
				pos++;
				continue;
			}
			if (!at_end && sql[pos] == ')') {
				if (depth > 0U) {
					depth--;
				}
				pos++;
				continue;
			}
		}
		if (at_end || (depth == 0U && sql[pos] == ',')) {
			sqlparser_dialect_multi_insert_value_t *next;
			uint32_t lexical_flags = 0U;
			int cell_span_safe = 0;

			if (count == capacity) {
				size_t next_capacity;

				next_capacity = capacity == 0U ? 4U : capacity * 2U;
				if (next_capacity < capacity) {
					sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
					goto fail;
				}
				next = (sqlparser_dialect_multi_insert_value_t *)realloc(values, next_capacity * sizeof(*next));
				if (next == NULL) {
					sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
					goto fail;
				}
				values = next;
				capacity = next_capacity;
			}
			if (sqlparser_oracle_parse_value_item_with_span_proof(sql, item_start, pos, state, &values[count],
				multi->oracle_spans_complete ? &lexical_flags : NULL, &cell_span_safe, out_error) != SQLPARSER_STATUS_OK) {
				goto fail;
			}
			if (!cell_span_safe) *span_safe = 0;
			sqlparser_oracle_record_cell_span(multi, sql, item_start, pos, lexical_flags, span_safe);
			count++;
			item_start = pos + 1U;
		}
		pos++;
	}

	*out_values = values;
	*out_count = count;
	return SQLPARSER_STATUS_OK;

fail:
	if (values != NULL) {
		size_t index;

		for (index = 0U; index < count; index++) {
			sqlparser_oracle_value_clear(&values[index]);
		}
		free(values);
	}
	return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
}

static inline sqlparser_status_t sqlparser_oracle_parse_value_list(
	const char *sql, size_t start, size_t end, sqlparser_oracle_state_t *state,
	sqlparser_dialect_multi_insert_t *multi,
	sqlparser_dialect_multi_insert_value_t **out_values, size_t *out_count,
	int *span_safe, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_parse_value_list_with_bounds(
		sql, start, end, state, multi, out_values, out_count, span_safe, NULL, out_error);
}

static sqlparser_status_t sqlparser_oracle_multi_insert_add_branch(
	sqlparser_dialect_multi_insert_t *multi,
	const sqlparser_dialect_multi_insert_branch_t *source,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_branch_t *next;
	size_t capacity;
	size_t maximum = SIZE_MAX / sizeof(*next);

	if (multi == NULL || source == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "multi insert branch arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (multi->branch_count >= maximum) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "too many INSERT branches");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	if (multi->branch_count == multi->branch_capacity) {
		capacity = multi->branch_capacity == 0U ? 4U :
			(multi->branch_capacity > maximum / 2U ? maximum :
			 multi->branch_capacity * 2U);
		if (capacity > maximum) capacity = maximum;
		next = (sqlparser_dialect_multi_insert_branch_t *)realloc(
			multi->branches, capacity * sizeof(*next));
		if (next == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		multi->branches = next;
		multi->branch_capacity = capacity;
	}
	multi->branches[multi->branch_count] = *source;
	multi->branches[multi->branch_count].ordinal = multi->branch_count;
	multi->branch_count++;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_parse_multi_insert_into_with_compact(
	const char *sql,
	size_t *io_pos,
	size_t end,
	sqlparser_oracle_state_t *state,
	sqlparser_dialect_multi_insert_t *multi,
	const char *condition_public_sql,
	const char *condition_parser_sql,
	int is_else,
	size_t condition_group_id,
	int *span_safe,
	sqlparser_oracle_multi_insert_header_cache_t *header_cache,
	int *all_headers_simple,
	int allow_compact,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_branch_t branch;
	size_t pos;
	size_t relation_start;
	size_t relation_end;
	size_t columns_open;
	size_t columns_close;
	size_t values_pos;
	size_t values_open;
	size_t values_close;
	sqlparser_status_t status;
	int relation_name_state = 0;
	int local_header_safe = 1;
	int header_hit;
	int compact_allowed;
	int compact_ready;
	int header_candidate_ready = 0;
	int header_simple = 0;
	sqlparser_oracle_multi_insert_header_cache_t header_candidate;
	sqlparser_oracle_list_bounds_t list_bounds;
	sqlparser_oracle_compact_value_facts_t compact_facts[SQLPARSER_ORACLE_LIST_BOUND_CAPACITY];

	memset(&branch, 0, sizeof(branch));
	pos = sqlparser_oracle_span_trim_left(sql, *io_pos, end, span_safe);
	if (!sqlparser_oracle_ascii_word_equal(sql, pos, "into")) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT expected INTO");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	pos = sqlparser_oracle_span_trim_left(sql, pos + strlen("into"), end, span_safe);
	relation_start = pos;
	columns_open = end;
	values_pos = end;
	header_hit = sqlparser_oracle_multi_insert_header_cache_match(
		header_cache, sql, relation_start, end, &columns_open, &columns_close, &list_bounds);
	if (!header_hit) {
		while (pos < end) {
			size_t skipped;

			skipped = sqlparser_oracle_quote_or_comment_may_start((unsigned char)sql[pos]) ?
				sqlparser_oracle_skip_quoted_or_comment_span(sql, pos) : pos;
			if (skipped > pos) {
				*span_safe = 0;
				local_header_safe = 0;
				pos = skipped;
				continue;
			}
			if (sql[pos] == '(') {
				columns_open = pos;
				break;
			}
			if (sqlparser_oracle_ascii_word_equal(sql, pos, "values")) {
				values_pos = pos;
				break;
			}
			if (!sqlparser_oracle_span_name_byte((unsigned char)sql[pos], 1, &relation_name_state)) {
				*span_safe = 0;
				local_header_safe = 0;
			}
			pos++;
		}
		if (relation_name_state == 0) {
			*span_safe = 0;
			local_header_safe = 0;
		}
	}
	if (columns_open == end && values_pos == end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT expected VALUES");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	relation_end = columns_open != end ? columns_open : values_pos;
	if (allow_compact && header_hit) {
		status = sqlparser_oracle_header_block_from_cache(header_cache, multi, &branch, out_error);
	} else {
		status = sqlparser_oracle_relation_from_sql(sql, relation_start, relation_end, &branch.relation, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (columns_open != end) {
		if (!header_hit && !sqlparser_oracle_find_matching_paren_with_bounds(sql, columns_open, end, &columns_close,
			SQLPARSER_ORACLE_LIST_COLUMNS, &list_bounds)) {
			sqlparser_oracle_multi_insert_branch_clear(&branch);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT column list is not closed");
			return SQLPARSER_STATUS_PARSE_ERROR;
		}
		if (branch.oracle_header_text_block == NULL) {
			status = sqlparser_oracle_parse_column_list_with_bounds(
				sql,
				columns_open + 1U,
				columns_close,
				&branch.columns,
				&branch.column_count,
				span_safe,
				&list_bounds,
				out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_multi_insert_branch_clear(&branch);
			return status;
		}
		if (header_cache != NULL && header_cache->header == NULL && local_header_safe) {
			header_candidate_ready = sqlparser_oracle_multi_insert_header_cache_prepare(
				&header_candidate, sql, relation_start, columns_open, columns_close, end, &list_bounds);
		}
		/* Capture the completed strict ASCII column proof before VALUES
		 * reuses these bounds. A cache hit carries the same header proof. */
		header_simple = local_header_safe && sqlparser_oracle_list_bounds_usable(
			&list_bounds, SQLPARSER_ORACLE_LIST_COLUMNS, columns_open + 1U, columns_close);
		pos = sqlparser_oracle_span_trim_left(sql, columns_close + 1U, end, span_safe);
	} else {
		pos = values_pos;
	}
	if (!sqlparser_oracle_ascii_word_equal(sql, pos, "values")) {
		sqlparser_oracle_multi_insert_branch_clear(&branch);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT expected VALUES");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	if (pos <= UINT32_MAX) branch.oracle_values_position = (uint32_t)pos;
	else *span_safe = 0;
	pos = sqlparser_oracle_span_trim_left(sql, pos + strlen("values"), end, span_safe);
	if (pos >= end || sql[pos] != '(') {
		sqlparser_oracle_multi_insert_branch_clear(&branch);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT VALUES list expected '('");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	values_open = pos;
	compact_allowed = allow_compact && multi->mode == SQLPARSER_DIALECT_MULTI_INSERT_ALL &&
		condition_public_sql == NULL && condition_parser_sql == NULL && !is_else &&
		condition_group_id == 0U;
	compact_ready = compact_allowed && sqlparser_oracle_try_scan_compact_values(
		sql, values_open, end, &values_close, &list_bounds, compact_facts);
	if (!compact_ready && !sqlparser_oracle_find_matching_paren_with_bounds(
		sql, values_open, end, &values_close, SQLPARSER_ORACLE_LIST_VALUES, &list_bounds)) {
		sqlparser_oracle_multi_insert_branch_clear(&branch);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT VALUES list is not closed");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	if (multi->oracle_spans_complete && multi->oracle_span_count < UINT32_MAX)
		branch.oracle_span_base = (uint32_t)multi->oracle_span_count;
	if (compact_ready || (compact_allowed &&
	    sqlparser_oracle_list_bounds_usable(&list_bounds, SQLPARSER_ORACLE_LIST_VALUES,
		values_open + 1U, values_close) &&
	    sqlparser_oracle_try_compact_value_facts(sql, &list_bounds, compact_facts))) {
		status = sqlparser_oracle_construct_compact_value_list(sql, &list_bounds, compact_facts,
			state, multi, &branch, span_safe, out_error);
	} else {
		status = sqlparser_oracle_parse_value_list_with_bounds(
		sql,
		values_open + 1U,
		values_close,
		state,
		multi,
		&branch.cells,
		&branch.cell_count,
		span_safe,
		&list_bounds,
		out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_multi_insert_branch_clear(&branch);
		return status;
	}
	if (condition_public_sql != NULL) {
		branch.condition_public_sql = sqlparser_strdup(condition_public_sql);
		branch.condition_parser_sql = sqlparser_strdup(condition_parser_sql != NULL ? condition_parser_sql : condition_public_sql);
		if (branch.condition_public_sql == NULL || branch.condition_parser_sql == NULL) {
			sqlparser_oracle_multi_insert_branch_clear(&branch);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		branch.has_condition = 1;
	}
	branch.is_else = is_else;
	branch.condition_group_id = condition_group_id;
	if (condition_public_sql != NULL || is_else || condition_group_id != 0U) {
		multi->oracle_spans_identity = 0;
		*span_safe = 0;
	}
	status = sqlparser_oracle_multi_insert_add_branch(multi, &branch, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_multi_insert_branch_clear(&branch);
		return status;
	}
	if (header_candidate_ready) {
		header_candidate.source_branch_index = multi->branch_count - 1U;
		*header_cache = header_candidate;
	}
	if (all_headers_simple != NULL) *all_headers_simple &= header_simple;
	*io_pos = values_close + 1U;
	return SQLPARSER_STATUS_OK;
}

static inline sqlparser_status_t sqlparser_oracle_parse_multi_insert_into_with_header_cache(
	const char *sql, size_t *io_pos, size_t end, sqlparser_oracle_state_t *state,
	sqlparser_dialect_multi_insert_t *multi, const char *condition_public_sql,
	const char *condition_parser_sql, int is_else, size_t condition_group_id,
	int *span_safe, sqlparser_oracle_multi_insert_header_cache_t *header_cache,
	int *all_headers_simple, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_parse_multi_insert_into_with_compact(
		sql, io_pos, end, state, multi, condition_public_sql, condition_parser_sql,
		is_else, condition_group_id, span_safe, header_cache, all_headers_simple, 0, out_error);
}

/* Preserve the private entry used by existing scanner tests and all
 * conditional/FIRST call sites. */
static sqlparser_status_t sqlparser_oracle_parse_multi_insert_into(
	const char *sql,
	size_t *io_pos,
	size_t end,
	sqlparser_oracle_state_t *state,
	sqlparser_dialect_multi_insert_t *multi,
	const char *condition_public_sql,
	const char *condition_parser_sql,
	int is_else,
	size_t condition_group_id,
	int *span_safe,
	sqlparser_error_t *out_error)
{
	return sqlparser_oracle_parse_multi_insert_into_with_header_cache(
		sql, io_pos, end, state, multi, condition_public_sql, condition_parser_sql,
		is_else, condition_group_id, span_safe, NULL, NULL, out_error);
}

static int sqlparser_oracle_is_multi_insert_start(
	const char *sql,
	sqlparser_dialect_multi_insert_mode_t *out_mode,
	int nested_block_comments)
{
	size_t len;
	size_t pos;

	if (out_mode != NULL) {
		*out_mode = SQLPARSER_DIALECT_MULTI_INSERT_NONE;
	}
	if (sql == NULL) {
		return 0;
	}
	len = strlen(sql);
	pos = sqlparser_oracle_skip_leading_trivia(sql, 0U, len, nested_block_comments);
	if (!sqlparser_oracle_ascii_word_equal(sql, pos, "insert")) {
		return 0;
	}
	pos = sqlparser_oracle_skip_leading_trivia(
		sql, pos + strlen("insert"), len, nested_block_comments);
	if (sqlparser_oracle_ascii_word_equal(sql, pos, "all")) {
		if (out_mode != NULL) {
			*out_mode = SQLPARSER_DIALECT_MULTI_INSERT_ALL;
		}
		return 1;
	}
	if (sqlparser_oracle_ascii_word_equal(sql, pos, "first")) {
		if (out_mode != NULL) {
			*out_mode = SQLPARSER_DIALECT_MULTI_INSERT_FIRST;
		}
		return 1;
	}
	return 0;
}

static sqlparser_status_t sqlparser_oracle_parse_multi_insert_with_compact(
	const char *input_sql,
	sqlparser_oracle_state_t *state,
	char **out_parser_sql,
	int nested_block_comments,
	int allow_compact,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_t *multi;
	sqlparser_dialect_multi_insert_mode_t mode;
	sqlparser_oracle_buffer_t parser;
	size_t len;
	size_t end;
	size_t pos;
	size_t condition_group_id;
	sqlparser_status_t status;
	int span_safe;
	int ascii_ctype;
	int all_headers_simple;
	sqlparser_oracle_multi_insert_header_cache_t header_cache;

	if (out_parser_sql == NULL || state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "multi insert parser arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_parser_sql = NULL;
	if (!sqlparser_oracle_is_multi_insert_start(input_sql, &mode, nested_block_comments)) {
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	span_safe = mode == SQLPARSER_DIALECT_MULTI_INSERT_ALL;
	/* This proof and its borrowed template last only for this synchronous
	 * parse, under the existing immutable-input/unchanged-locale contract. */
	ascii_ctype = sqlparser_oracle_span_ascii_ctype();
	all_headers_simple = mode == SQLPARSER_DIALECT_MULTI_INSERT_ALL && ascii_ctype;
	memset(&header_cache, 0, sizeof(header_cache));
	len = strlen(input_sql);
	pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(input_sql, 0U, len, nested_block_comments, &span_safe);
	end = sqlparser_oracle_span_trim_right(input_sql, pos, len, &span_safe);
	if (end > pos && input_sql[end - 1U] == ';') {
		end = sqlparser_oracle_span_trim_right(input_sql, pos, end - 1U, &span_safe);
	}
	pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(
		input_sql, pos + strlen("insert"), end, nested_block_comments, &span_safe);
	pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(
		input_sql,
		pos + (mode == SQLPARSER_DIALECT_MULTI_INSERT_ALL ? strlen("all") : strlen("first")),
		end,
		nested_block_comments, &span_safe);

	multi = (sqlparser_dialect_multi_insert_t *)calloc(1U, sizeof(*multi));
	if (multi == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	multi->mode = mode;
	multi->oracle_spans_complete = len <= UINT32_MAX;
	multi->oracle_spans_identity = mode == SQLPARSER_DIALECT_MULTI_INSERT_ALL;
	multi->oracle_outer_identity = 1;
	condition_group_id = 0U;

	while (pos < end) {
		pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(input_sql, pos, end, nested_block_comments, &span_safe);
		if (pos >= end) {
			break;
		}
		if (sqlparser_oracle_ascii_word_equal(input_sql, pos, "select")) {
			break;
		}
		if (sqlparser_oracle_ascii_word_equal(input_sql, pos, "when")) {
			size_t condition_start;
			size_t then_pos;
			char *condition_public;
			char *condition_parser;

			all_headers_simple = 0;
			condition_start = sqlparser_oracle_skip_leading_trivia_with_span_proof(
				input_sql, pos + strlen("when"), end, nested_block_comments, &span_safe);
			if (!sqlparser_oracle_find_top_level_word(input_sql, condition_start, end, "then", &then_pos)) {
				sqlparser_oracle_multi_insert_destroy(multi);
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT WHEN is missing THEN");
				return SQLPARSER_STATUS_PARSE_ERROR;
			}
			condition_public = NULL;
			condition_parser = NULL;
			status = sqlparser_oracle_trimmed_slice_dup(
				input_sql,
				condition_start,
				then_pos,
				&condition_public,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_preprocess_text(condition_public, state, &condition_parser, out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				free(condition_public);
				free(condition_parser);
				sqlparser_oracle_multi_insert_destroy(multi);
				return status;
			}
			pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(
				input_sql, then_pos + strlen("then"), end, nested_block_comments, &span_safe);
			condition_group_id++;
			do {
				status = sqlparser_oracle_parse_multi_insert_into(
					input_sql,
					&pos,
					end,
					state,
					multi,
					condition_public,
					condition_parser,
					0,
					condition_group_id,
					&span_safe,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					free(condition_public);
					free(condition_parser);
					sqlparser_oracle_multi_insert_destroy(multi);
					return status;
				}
				pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(input_sql, pos, end, nested_block_comments, &span_safe);
			} while (pos < end &&
			         sqlparser_oracle_ascii_word_equal(input_sql, pos, "into"));
			free(condition_public);
			free(condition_parser);
			continue;
		}
		if (sqlparser_oracle_ascii_word_equal(input_sql, pos, "else")) {
			all_headers_simple = 0;
			pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(
				input_sql, pos + strlen("else"), end, nested_block_comments, &span_safe);
			condition_group_id++;
			while (pos < end && sqlparser_oracle_ascii_word_equal(input_sql, pos, "into")) {
				status = sqlparser_oracle_parse_multi_insert_into(
					input_sql,
					&pos,
					end,
					state,
					multi,
					NULL,
					NULL,
					1,
					condition_group_id,
					&span_safe,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					sqlparser_oracle_multi_insert_destroy(multi);
					return status;
				}
				pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(input_sql, pos, end, nested_block_comments, &span_safe);
			}
			continue;
		}
		if (sqlparser_oracle_ascii_word_equal(input_sql, pos, "into")) {
			status = sqlparser_oracle_parse_multi_insert_into_with_compact(
				input_sql,
				&pos,
				end,
				state,
				multi,
				NULL,
				NULL,
				0,
				0U,
				&span_safe,
				mode == SQLPARSER_DIALECT_MULTI_INSERT_ALL && ascii_ctype ? &header_cache : NULL,
				&all_headers_simple,
				allow_compact && ascii_ctype,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_multi_insert_destroy(multi);
				return status;
			}
			continue;
		}
		sqlparser_oracle_multi_insert_destroy(multi);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT expected INTO, WHEN, ELSE, or SELECT");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	pos = sqlparser_oracle_skip_leading_trivia_with_span_proof(input_sql, pos, end, nested_block_comments, &span_safe);
	if (multi->branch_count == 0U || pos >= end || !sqlparser_oracle_ascii_word_equal(input_sql, pos, "select")) {
		sqlparser_oracle_multi_insert_destroy(multi);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "Oracle multi-table INSERT requires branches and a source SELECT");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	/* Branch cells/conditions retain their public SQL outside the source AST.
	 * Only source SELECT literals participate in that AST's owner ordinals. */
	sqlparser_dialect_national_literals_clear(&state->national_literals);
	status = sqlparser_oracle_trimmed_slice_dup(input_sql, pos, end, &multi->source_public_sql, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_preprocess_text_with_span_proof(multi->source_public_sql, state, &multi->source_parser_sql, &span_safe, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_multi_insert_destroy(multi);
		return status;
	}
	if (multi->oracle_spans_complete) {
		/* Full constructor input was bounded before any uint32 conversion. */
		multi->oracle_source_start = (uint32_t)pos;
		multi->oracle_source_length = (uint32_t)(end - pos);
		if (strcmp(multi->source_public_sql, multi->source_parser_sql) != 0)
			multi->oracle_spans_identity = 0;
	}

	memset(&parser, 0, sizeof(parser));
	status = sqlparser_oracle_buffer_append_cstr(&parser, "INSERT INTO sqlparser_oracle_multi_insert_source ", out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&parser, multi->source_parser_sql, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&parser, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&parser);
		sqlparser_oracle_multi_insert_destroy(multi);
		return status;
	}

	/* Publish only a complete proof. Optional span OOM never changes parsing. */
	if (all_headers_simple)
		multi->oracle_graph_header_flags = SQLPARSER_ORACLE_GRAPH_HEADER_SIMPLE_ASCII_ALL;
	multi->oracle_generic_spans_equivalent = span_safe &&
		multi->oracle_spans_complete && multi->oracle_spans_identity &&
		ascii_ctype;
	sqlparser_oracle_multi_insert_destroy(state->multi_insert);
	state->multi_insert = multi;
	*out_parser_sql = sqlparser_oracle_buffer_take(&parser);
	return *out_parser_sql != NULL ? SQLPARSER_STATUS_OK : SQLPARSER_STATUS_NO_MEMORY;
}

static inline sqlparser_status_t sqlparser_oracle_parse_multi_insert(
	const char *input_sql, sqlparser_oracle_state_t *state, char **out_parser_sql,
	int nested_block_comments, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_parse_multi_insert_with_compact(
		input_sql, state, out_parser_sql, nested_block_comments, 0, out_error);
}

static sqlparser_status_t sqlparser_oracle_param_to_bind(
	const char *sql,
	size_t *index,
	const sqlparser_oracle_state_t *state,
	sqlparser_oracle_buffer_t *out,
	sqlparser_error_t *out_error)
{
	unsigned long value;
	size_t pos;

	pos = *index + 1U;
	if (!isdigit((unsigned char)sql[pos])) {
		return sqlparser_oracle_buffer_append_char(out, sql[(*index)++], out_error);
	}

	value = 0UL;
	while (isdigit((unsigned char)sql[pos])) {
		unsigned int digit;

		digit = (unsigned int)(sql[pos] - '0');
		if (value > (((unsigned long)-1) - digit) / 10UL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "parameter index overflow");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		value = value * 10UL + digit;
		pos++;
	}

	if (state != NULL && value > 0UL && (size_t)value <= state->bind_count) {
		*index = pos;
		return sqlparser_oracle_buffer_append_cstr(out, state->bind_names[value - 1UL], out_error);
	}

	return sqlparser_oracle_buffer_append_char(out, sql[(*index)++], out_error);
}

static size_t sqlparser_oracle_quoted_literal_end(const char *sql, size_t start)
{
	size_t pos;

	if (sql == NULL || sql[start] != '\'') {
		return 0U;
	}

	pos = start + 1U;
	while (sql[pos] != '\0') {
		if (sql[pos] == '\'' && sql[pos + 1U] == '\'') {
			pos += 2U;
			continue;
		}
		if (sql[pos] == '\'') {
			return pos + 1U;
		}
		pos++;
	}

	return 0U;
}

static size_t sqlparser_oracle_skip_optional_timestamp_zone(const char *sql, size_t pos)
{
	size_t scan;
	size_t word_pos;

	scan = pos;
	while (isspace((unsigned char)sql[scan])) {
		scan++;
	}

	if (sqlparser_oracle_ascii_word_equal(sql, scan, "without") ||
	    sqlparser_oracle_ascii_word_equal(sql, scan, "with")) {
		word_pos = scan;
		while (sqlparser_oracle_is_ident_char((unsigned char)sql[word_pos])) {
			word_pos++;
		}
		while (isspace((unsigned char)sql[word_pos])) {
			word_pos++;
		}
		if (sqlparser_oracle_ascii_word_equal(sql, word_pos, "time")) {
			while (sqlparser_oracle_is_ident_char((unsigned char)sql[word_pos])) {
				word_pos++;
			}
			while (isspace((unsigned char)sql[word_pos])) {
				word_pos++;
			}
			if (sqlparser_oracle_ascii_word_equal(sql, word_pos, "zone")) {
				while (sqlparser_oracle_is_ident_char((unsigned char)sql[word_pos])) {
					word_pos++;
				}
				return word_pos;
			}
		}
	}

	return pos;
}

static int sqlparser_oracle_copy_cast_literal(
	const char *sql,
	size_t *index,
	sqlparser_oracle_buffer_t *out,
	sqlparser_error_t *out_error)
{
	const char *prefix;
	size_t literal_end;
	size_t cast_name_pos;
	size_t cast_end;
	sqlparser_status_t status;

	if (sql == NULL || index == NULL || out == NULL || sql[*index] != '\'') {
		return 0;
	}

	literal_end = sqlparser_oracle_quoted_literal_end(sql, *index);
	if (literal_end == 0U || sql[literal_end] != ':' || sql[literal_end + 1U] != ':') {
		return 0;
	}

	prefix = NULL;
	cast_name_pos = literal_end + 2U;
	cast_end = cast_name_pos;
	if (sqlparser_oracle_ascii_word_equal(sql, cast_name_pos, "date")) {
		prefix = "DATE ";
		cast_end += strlen("date");
	} else if (sqlparser_oracle_ascii_word_equal(sql, cast_name_pos, "timestamp")) {
		prefix = "TIMESTAMP ";
		cast_end += strlen("timestamp");
		cast_end = sqlparser_oracle_skip_optional_timestamp_zone(sql, cast_end);
	}
	if (prefix == NULL) {
		return 0;
	}

	status = sqlparser_oracle_buffer_append_cstr(out, prefix, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return -1;
	}
	status = sqlparser_oracle_buffer_append_mem(out, sql + *index, literal_end - *index, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return -1;
	}

	*index = cast_end;
	return 1;
}

static int sqlparser_oracle_marker_token_matches(
	const char *sql,
	size_t pos,
	const char *marker)
{
	size_t len;

	if (sql == NULL || marker == NULL || marker[0] == '\0') {
		return 0;
	}
	len = strlen(marker);
	if (strncmp(sql + pos, marker, len) != 0) {
		return 0;
	}
	if (pos > 0U && sqlparser_oracle_is_ident_char((unsigned char)sql[pos - 1U])) {
		return 0;
	}
	return !sqlparser_oracle_is_ident_char((unsigned char)sql[pos + len]);
}

static const sqlparser_oracle_dblink_relation_t *sqlparser_oracle_state_find_dblink_marker_at(
	const sqlparser_oracle_state_t *state,
	const char *sql,
	size_t pos)
{
	size_t index;

	if (state == NULL || sql == NULL) {
		return NULL;
	}
	for (index = 0U; index < state->dblink_count; index++) {
		if (sqlparser_oracle_marker_token_matches(sql, pos, state->dblink_relations[index].parser_object_name)) {
			return &state->dblink_relations[index];
		}
	}
	return NULL;
}

static sqlparser_status_t sqlparser_oracle_restore_database_links(
	char **io_sql,
	const sqlparser_oracle_state_t *state,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	const char *sql;
	size_t index;
	sqlparser_status_t status;

	if (io_sql == NULL || *io_sql == NULL || state == NULL || state->dblink_count == 0U) {
		return SQLPARSER_STATUS_OK;
	}

	sql = *io_sql;
	memset(&out, 0, sizeof(out));
	status = sqlparser_oracle_buffer_reserve_input(&out, sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	index = 0U;
	while (sql[index] != '\0') {
		const sqlparser_oracle_dblink_relation_t *relation;
		int copied;

		copied = sqlparser_oracle_copy_quoted_or_comment(sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_oracle_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			continue;
		}

		relation = sqlparser_oracle_state_find_dblink_marker_at(state, sql, index);
		if (relation != NULL) {
			status = sqlparser_oracle_buffer_append_cstr(&out, relation->public_object_sql, out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_char(&out, '@', out_error);
			}
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_cstr(&out, relation->public_link_sql, out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			index += strlen(relation->parser_object_name);
			continue;
		}

		status = sqlparser_oracle_buffer_append_char(&out, sql[index], out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return status;
		}
		index++;
	}

	status = sqlparser_oracle_buffer_finish(&out, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}
	free(*io_sql);
	*io_sql = sqlparser_oracle_buffer_take(&out);
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_postprocess_text(
	const char *core_sql,
	const sqlparser_oracle_state_t *state,
	const sqlparser_dialect_national_literal_view_t *fragment_literals,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	sqlparser_status_t status;
	size_t index;
	size_t literal_ordinal;
	size_t except_ordinal;

	memset(&out, 0, sizeof(out));
	status = sqlparser_oracle_buffer_reserve_input(&out, core_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	index = 0U;
	literal_ordinal = 0U;
	except_ordinal = 0U;
	while (core_sql[index] != '\0') {
		int copied;

		copied = sqlparser_oracle_copy_cast_literal(core_sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_oracle_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			literal_ordinal++;
			continue;
		}

		if (core_sql[index] == '\'') {
			size_t literal_end;
			const sqlparser_dialect_national_literal_t *literal;

			literal_end = sqlparser_oracle_quoted_literal_end(core_sql, index);
			literal = fragment_literals != NULL ?
				sqlparser_dialect_national_literal_view_find(
					fragment_literals, literal_ordinal, core_sql, index, literal_end) :
				sqlparser_oracle_national_literal_find(
					state, literal_ordinal, core_sql, index, literal_end);
			if (literal != NULL) {
				status = sqlparser_oracle_buffer_append_char(
					&out, literal->surface_sql != NULL ? literal->surface_sql[0] : 'N', out_error);
				if (status != SQLPARSER_STATUS_OK) {
					sqlparser_oracle_buffer_release(&out);
					return status;
				}
			}
			copied = sqlparser_oracle_copy_quoted_or_comment(core_sql, &index, &out, out_error);
			if (copied < 0) {
				sqlparser_oracle_buffer_release(&out);
				return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
			}
			if (copied > 0) {
				literal_ordinal++;
				continue;
			}
		} else {
			size_t quoted_start;

			quoted_start = index;
			copied = sqlparser_oracle_copy_quoted_or_comment(core_sql, &index, &out, out_error);
			if (copied < 0) {
				sqlparser_oracle_buffer_release(&out);
				return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
			}
			if (copied > 0) {
				if (core_sql[quoted_start] == '$') {
					literal_ordinal++;
				}
				continue;
			}
		}

		if (core_sql[index] == '$') {
			status = sqlparser_oracle_param_to_bind(core_sql, &index, state, &out, out_error);
		} else if (sqlparser_oracle_ascii_word_equal(core_sql, index, "except")) {
			status = sqlparser_oracle_buffer_append_cstr(
				&out,
				sqlparser_dialect_minuses_match(
					state != NULL ? &state->minuses : NULL,
					except_ordinal) ? "MINUS" : "EXCEPT",
				out_error);
			except_ordinal++;
			index += 6U;
		} else if (sqlparser_oracle_ascii_word_equal(core_sql, index, "truncate")) {
			status = sqlparser_oracle_buffer_append_cstr(&out, "TRUNCATE TABLE ", out_error);
			index += 8U;
			while (isspace((unsigned char)core_sql[index])) {
				index++;
			}
			if (sqlparser_oracle_ascii_word_equal(core_sql, index, "table")) {
				index += 5U;
				while (isspace((unsigned char)core_sql[index])) {
					index++;
				}
			}
		} else {
			status = sqlparser_oracle_buffer_append_char(&out, core_sql[index], out_error);
			if (status == SQLPARSER_STATUS_OK) {
				index++;
			}
		}

		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return status;
		}
	}

	status = sqlparser_oracle_buffer_finish(&out, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}

	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_render_multi_insert(
	const sqlparser_dialect_multi_insert_t *multi,
	const char *postprocessed_core_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	size_t source_pos;
	size_t core_len;
	size_t branch_index;
	sqlparser_status_t status;

	if (multi == NULL || out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "multi insert render arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	core_len = postprocessed_core_sql != NULL ? strlen(postprocessed_core_sql) : 0U;
	if (postprocessed_core_sql == NULL ||
	    !sqlparser_oracle_find_top_level_word(postprocessed_core_sql, 0U, core_len, "select", &source_pos)) {
		postprocessed_core_sql = multi->source_public_sql;
		source_pos = 0U;
	}

	memset(&out, 0, sizeof(out));
	status = sqlparser_oracle_buffer_append_cstr(&out, "INSERT ", out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(
			&out,
			multi->mode == SQLPARSER_DIALECT_MULTI_INSERT_FIRST ? "FIRST" : "ALL",
			out_error);
	}
	for (branch_index = 0U; status == SQLPARSER_STATUS_OK && branch_index < multi->branch_count; branch_index++) {
		const sqlparser_dialect_multi_insert_branch_t *branch;
		const sqlparser_dialect_multi_insert_branch_t *previous_branch;
		int starts_group;
		size_t index;

		branch = &multi->branches[branch_index];
		previous_branch = branch_index > 0U ? &multi->branches[branch_index - 1U] : NULL;
		starts_group = previous_branch == NULL ||
			previous_branch->condition_group_id != branch->condition_group_id ||
			previous_branch->has_condition != branch->has_condition ||
			previous_branch->is_else != branch->is_else;
		status = sqlparser_oracle_buffer_append_char(&out, ' ', out_error);
		if (status == SQLPARSER_STATUS_OK && branch->has_condition && starts_group) {
			status = sqlparser_oracle_buffer_append_cstr(&out, "WHEN ", out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_cstr(&out, branch->condition_public_sql, out_error);
			}
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_cstr(&out, " THEN ", out_error);
			}
		} else if (status == SQLPARSER_STATUS_OK && branch->is_else && starts_group) {
			status = sqlparser_oracle_buffer_append_cstr(&out, "ELSE ", out_error);
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_append_cstr(&out, "INTO ", out_error);
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_append_cstr(&out, branch->relation.sql, out_error);
		}
		if (status == SQLPARSER_STATUS_OK && branch->column_count > 0U) {
			status = sqlparser_oracle_buffer_append_cstr(&out, " (", out_error);
			for (index = 0U; status == SQLPARSER_STATUS_OK && index < branch->column_count; index++) {
				if (index > 0U) {
					status = sqlparser_oracle_buffer_append_cstr(&out, ", ", out_error);
				}
				if (status == SQLPARSER_STATUS_OK) {
					status = sqlparser_oracle_buffer_append_cstr(&out, branch->columns[index].sql, out_error);
				}
			}
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_char(&out, ')', out_error);
			}
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_append_cstr(&out, " VALUES (", out_error);
		}
		for (index = 0U; status == SQLPARSER_STATUS_OK && index < branch->cell_count; index++) {
			if (index > 0U) {
				status = sqlparser_oracle_buffer_append_cstr(&out, ", ", out_error);
			}
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_cstr(&out,
					sqlparser_oracle_cell_public_sql(branch, index), out_error);
			}
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_append_char(&out, ')', out_error);
		}
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_char(&out, ' ', out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, postprocessed_core_sql + source_pos, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}
	*out_sql = sqlparser_oracle_buffer_take(&out);
	return *out_sql != NULL ? SQLPARSER_STATUS_OK : SQLPARSER_STATUS_NO_MEMORY;
}

static const char *sqlparser_oracle_find_top_level_comma(const char *start, const char *end)
{
	const char *pos;
	char quote;

	pos = start;
	while (pos < end) {
		if (*pos == '\'' || *pos == '"') {
			quote = *pos++;
			while (pos < end) {
				if (*pos == quote) {
					if (pos + 1 < end && *(pos + 1) == quote) {
						pos += 2;
						continue;
					}
					pos++;
					break;
				}
				pos++;
			}
			continue;
		}
		if (*pos == ',') {
			return pos;
		}
		pos++;
	}
	return NULL;
}

static sqlparser_status_t sqlparser_oracle_buffer_append_session_value(
	sqlparser_oracle_buffer_t *out,
	const char *value_start,
	const char *value_end,
	sqlparser_error_t *out_error)
{
	const char *pos;
	int can_unquote;
	int first_char;
	sqlparser_status_t status;

	if (value_start < value_end && *value_start == '"' && *(value_end - 1) == '"') {
		can_unquote = 1;
		first_char = 1;
		pos = value_start + 1;
		while (pos < value_end - 1) {
			if (*pos == '"' && pos + 1 < value_end - 1 && *(pos + 1) == '"') {
				can_unquote = 0;
				break;
			}
			if (isupper((unsigned char)*pos) ||
			    (first_char && !sqlparser_oracle_is_ident_start((unsigned char)*pos)) ||
			    (!first_char && !sqlparser_oracle_is_ident_char((unsigned char)*pos))) {
				can_unquote = 0;
				break;
			}
			first_char = 0;
			pos++;
		}
		if (can_unquote && !first_char) {
			return sqlparser_oracle_buffer_append_mem(
				out,
				value_start + 1,
				(size_t)(value_end - value_start - 2),
				out_error);
		}
	}

	status = sqlparser_oracle_buffer_append_mem(
		out,
		value_start,
		(size_t)(value_end - value_start),
		out_error);
	return status;
}

static sqlparser_status_t sqlparser_oracle_buffer_append_session_parameter_value(
	sqlparser_oracle_buffer_t *out,
	const char *value_start,
	const char *value_end,
	sqlparser_error_t *out_error)
{
	const char *pos;
	sqlparser_status_t status;

	if (value_start < value_end && *value_start == '"' && *(value_end - 1) == '"') {
		status = sqlparser_oracle_buffer_append_char(out, '\'', out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		pos = value_start + 1;
		while (pos < value_end - 1) {
			if (*pos == '"' && pos + 1 < value_end - 1 && *(pos + 1) == '"') {
				status = sqlparser_oracle_buffer_append_char(out, '"', out_error);
				pos += 2;
			} else if (*pos == '\'') {
				status = sqlparser_oracle_buffer_append_cstr(out, "''", out_error);
				pos++;
			} else {
				status = sqlparser_oracle_buffer_append_char(out, *pos, out_error);
				pos++;
			}
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
		}
		return sqlparser_oracle_buffer_append_char(out, '\'', out_error);
	}

	return sqlparser_oracle_buffer_append_session_value(out, value_start, value_end, out_error);
}

static sqlparser_status_t sqlparser_oracle_postprocess_session_switch(
	const char *core_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	const char *parameter_name;
	const char *prefix;
	const char *name_start;
	const char *name_end;
	const char *value_start;
	const char *value_end;
	const char *service_start;
	const char *service_end;
	const char *comma;
	size_t start;
	size_t end;
	size_t prefix_len;
	size_t pos;
	size_t parameter_name_len;
	int has_service;
	int is_generic_session_param;
	int requires_unquoted_value;
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (core_sql == NULL) {
		return SQLPARSER_STATUS_OK;
	}

	start = sqlparser_oracle_trim_left(core_sql, 0U, strlen(core_sql));
	end = sqlparser_oracle_trim_right(core_sql, start, strlen(core_sql));
	parameter_name = NULL;
	parameter_name_len = 0U;
	is_generic_session_param = 0;
	prefix = "SET " SQLPARSER_INTERNAL_CURRENT_SCHEMA " TO ";
	prefix_len = strlen(prefix);
	if (end - start >= prefix_len && strncmp(core_sql + start, prefix, prefix_len) == 0) {
		parameter_name = "CURRENT_SCHEMA";
		parameter_name_len = strlen(parameter_name);
		value_start = core_sql + start + prefix_len;
	} else {
		prefix = "SET " SQLPARSER_INTERNAL_CURRENT_DATABASE " TO ";
		prefix_len = strlen(prefix);
		if (end - start >= prefix_len && strncmp(core_sql + start, prefix, prefix_len) == 0) {
			parameter_name = "CONTAINER";
			parameter_name_len = strlen(parameter_name);
			value_start = core_sql + start + prefix_len;
		} else {
			prefix = "SET ";
			prefix_len = strlen(prefix);
			if (end - start < prefix_len || strncmp(core_sql + start, prefix, prefix_len) != 0) {
				return SQLPARSER_STATUS_OK;
			}
			pos = sqlparser_oracle_trim_left(core_sql, start + prefix_len, end);
			if (pos >= end) {
				return SQLPARSER_STATUS_OK;
			}
			if (core_sql[pos] == '"') {
				name_start = core_sql + pos + 1U;
				pos++;
				while (pos < end) {
					if (core_sql[pos] == '"') {
						if (pos + 1U < end && core_sql[pos + 1U] == '"') {
							pos += 2U;
							continue;
						}
						break;
					}
					pos++;
				}
				if (pos >= end) {
					return SQLPARSER_STATUS_OK;
				}
				name_end = core_sql + pos;
				pos++;
			} else {
				name_start = core_sql + pos;
				while (pos < end && !isspace((unsigned char)core_sql[pos])) {
					pos++;
				}
				name_end = core_sql + pos;
			}
			prefix = SQLPARSER_INTERNAL_ORACLE_SESSION_PARAM_PREFIX;
			prefix_len = strlen(prefix);
			if ((size_t)(name_end - name_start) <= prefix_len ||
			    strncmp(name_start, prefix, prefix_len) != 0) {
				return SQLPARSER_STATUS_OK;
			}
			pos = sqlparser_oracle_trim_left(core_sql, pos, end);
			if (!sqlparser_oracle_ascii_word_equal(core_sql, pos, "to")) {
				return SQLPARSER_STATUS_OK;
			}
			pos = sqlparser_oracle_trim_left(core_sql, pos + strlen("to"), end);
			if (pos >= end) {
				return SQLPARSER_STATUS_OK;
			}
			parameter_name = name_start + prefix_len;
			parameter_name_len = (size_t)(name_end - parameter_name);
			value_start = core_sql + pos;
			is_generic_session_param = 1;
		}
	}

	value_end = core_sql + end;
	if (value_start >= value_end) {
		return SQLPARSER_STATUS_OK;
	}
	has_service = 0;
	service_start = NULL;
	service_end = NULL;
	if (strcmp(parameter_name, "CONTAINER") == 0) {
		comma = sqlparser_oracle_find_top_level_comma(value_start, value_end);
		if (comma != NULL) {
			value_end = core_sql + sqlparser_oracle_trim_right(core_sql, (size_t)(value_start - core_sql), (size_t)(comma - core_sql));
			service_start = core_sql + sqlparser_oracle_trim_left(core_sql, (size_t)(comma + 1 - core_sql), end);
			service_end = core_sql + end;
			if (service_start < service_end) {
				has_service = 1;
			}
		}
	}
	requires_unquoted_value =
		is_generic_session_param &&
		(sqlparser_oracle_ascii_word_equal(parameter_name, 0U, "edition") ||
		 sqlparser_oracle_ascii_word_equal(parameter_name, 0U, "standby_max_data_delay"));

	memset(&out, 0, sizeof(out));
	status = sqlparser_oracle_buffer_append_cstr(&out, "ALTER SESSION SET ", out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_mem(&out, parameter_name, parameter_name_len, out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, " = ", out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = is_generic_session_param && !requires_unquoted_value ?
			sqlparser_oracle_buffer_append_session_parameter_value(
				&out,
				value_start,
				value_end,
				out_error) :
			sqlparser_oracle_buffer_append_session_value(
				&out,
				value_start,
				value_end,
				out_error);
	}
	if (status == SQLPARSER_STATUS_OK && has_service) {
		status = sqlparser_oracle_buffer_append_cstr(&out, " SERVICE = ", out_error);
	}
	if (status == SQLPARSER_STATUS_OK && has_service) {
		status = sqlparser_oracle_buffer_append_session_value(
			&out,
			service_start,
			service_end,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}

	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_read_internal_string_arg(
	const char *sql,
	size_t *index,
	char **out_value,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	size_t pos;
	size_t len;
	size_t token_start;
	size_t token_end;
	char quote;
	sqlparser_status_t status;

	if (sql == NULL || index == NULL || out_value == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "internal argument output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_value = NULL;
	len = strlen(sql);
	pos = sqlparser_oracle_trim_left(sql, *index, len);
	if (sql[pos] == '\'' || sql[pos] == '"') {
		quote = sql[pos];
		pos++;
		memset(&out, 0, sizeof(out));
		while (sql[pos] != '\0') {
			if (sql[pos] == quote) {
				if (sql[pos + 1U] == quote) {
					status = sqlparser_oracle_buffer_append_char(&out, quote, out_error);
					if (status != SQLPARSER_STATUS_OK) {
						sqlparser_oracle_buffer_release(&out);
						return status;
					}
					pos += 2U;
					continue;
				}
				pos++;
				*index = pos;
				*out_value = sqlparser_oracle_buffer_take(&out);
				if (*out_value == NULL) {
					*out_value = sqlparser_strdup("");
					if (*out_value == NULL) {
						sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
						return SQLPARSER_STATUS_NO_MEMORY;
					}
				}
				return SQLPARSER_STATUS_OK;
			}
			status = sqlparser_oracle_buffer_append_char(&out, sql[pos], out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			pos++;
		}
		sqlparser_oracle_buffer_release(&out);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "unterminated internal Oracle prepared argument");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}

	token_start = pos;
	while (sql[pos] != '\0' && sql[pos] != ',') {
		pos++;
	}
	token_end = sqlparser_oracle_trim_right(sql, token_start, pos);
	if (token_start >= token_end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_PARSE_ERROR, "missing internal Oracle prepared argument");
		return SQLPARSER_STATUS_PARSE_ERROR;
	}
	*out_value = sqlparser_strndup(sql + token_start, token_end - token_start);
	if (*out_value == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	*index = pos;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_postprocess_execute_immediate(
	const char *core_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	const char *prefix;
	char *value;
	size_t start;
	size_t end;
	size_t prefix_len;
	size_t index;
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (core_sql == NULL) {
		return SQLPARSER_STATUS_OK;
	}

	start = sqlparser_oracle_trim_left(core_sql, 0U, strlen(core_sql));
	end = sqlparser_oracle_trim_right(core_sql, start, strlen(core_sql));
	prefix = "SET " SQLPARSER_INTERNAL_ORACLE_EXECUTE_IMMEDIATE " TO ";
	prefix_len = strlen(prefix);
	if (end - start < prefix_len || strncmp(core_sql + start, prefix, prefix_len) != 0) {
		return SQLPARSER_STATUS_OK;
	}
	index = start + prefix_len;
	value = NULL;
	status = sqlparser_oracle_read_internal_string_arg(core_sql, &index, &value, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(value);
		return status;
	}
	index = sqlparser_oracle_trim_left(core_sql, index, end);
	if (index != end) {
		free(value);
		return SQLPARSER_STATUS_OK;
	}
	memset(&out, 0, sizeof(out));
	status = sqlparser_oracle_buffer_append_cstr(&out, "EXECUTE IMMEDIATE ", out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_append_cstr(&out, value, out_error);
	}
	free(value);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}
	*out_sql = sqlparser_oracle_buffer_take(&out);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_postprocess_raw_statement(
	const char *core_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	static const char *const internal_names[] = {
		SQLPARSER_INTERNAL_ORACLE_CREATE_SYNONYM,
		SQLPARSER_INTERNAL_ORACLE_DROP_SYNONYM,
		SQLPARSER_INTERNAL_ORACLE_EXPLAIN_PLAN,
		SQLPARSER_INTERNAL_ORACLE_SESSION_STATEMENT
	};
	char *value;
	const char *prefix;
	size_t start;
	size_t end;
	size_t prefix_len;
	size_t index;
	size_t spec_index;
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (core_sql == NULL) {
		return SQLPARSER_STATUS_OK;
	}

	start = sqlparser_oracle_trim_left(core_sql, 0U, strlen(core_sql));
	end = sqlparser_oracle_trim_right(core_sql, start, strlen(core_sql));
	for (spec_index = 0U; spec_index < sizeof(internal_names) / sizeof(internal_names[0]); spec_index++) {
		prefix = "SET ";
		prefix_len = strlen(prefix);
		if (end - start < prefix_len ||
		    strncmp(core_sql + start, prefix, prefix_len) != 0) {
			continue;
		}
		index = start + prefix_len;
		if (end - index < strlen(internal_names[spec_index]) ||
		    strncmp(core_sql + index, internal_names[spec_index], strlen(internal_names[spec_index])) != 0) {
			continue;
		}
		index += strlen(internal_names[spec_index]);
		index = sqlparser_oracle_trim_left(core_sql, index, end);
		if (!sqlparser_oracle_ascii_word_equal(core_sql, index, "to")) {
			continue;
		}
		index = sqlparser_oracle_trim_left(core_sql, index + strlen("to"), end);
		value = NULL;
		status = sqlparser_oracle_read_internal_string_arg(core_sql, &index, &value, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			free(value);
			return status;
		}
		index = sqlparser_oracle_trim_left(core_sql, index, end);
		if (index != end) {
			free(value);
			return SQLPARSER_STATUS_OK;
		}
		*out_sql = value;
		return SQLPARSER_STATUS_OK;
	}

	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_rewrite_session_switches(
	char **io_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	const char *sql;
	char *statement_sql;
	char *rewritten_sql;
	sqlparser_status_t status;
	size_t len;
	size_t segment_start;
	size_t statement_end;
	size_t copy_start;
	size_t leading_end;
	int rewritten;

	if (io_sql == NULL || *io_sql == NULL) {
		return SQLPARSER_STATUS_OK;
	}

	sql = *io_sql;
	len = strlen(sql);
	segment_start = 0U;
	copy_start = 0U;
	rewritten = 0;
	memset(&out, 0, sizeof(out));
	while (segment_start < len) {
		statement_end = sqlparser_oracle_statement_end(sql, segment_start);
		statement_sql = sqlparser_strndup(sql + segment_start, statement_end - segment_start);
		if (statement_sql == NULL) {
			sqlparser_oracle_buffer_release(&out);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		rewritten_sql = NULL;
		status = sqlparser_oracle_postprocess_session_switch(statement_sql, &rewritten_sql, out_error);
		if (status == SQLPARSER_STATUS_OK && rewritten_sql == NULL) {
			status = sqlparser_oracle_postprocess_execute_immediate(statement_sql, &rewritten_sql, out_error);
		}
		if (status == SQLPARSER_STATUS_OK && rewritten_sql == NULL) {
			status = sqlparser_oracle_postprocess_raw_statement(statement_sql, &rewritten_sql, out_error);
		}
		free(statement_sql);
		if (status != SQLPARSER_STATUS_OK) {
			free(rewritten_sql);
			sqlparser_oracle_buffer_release(&out);
			return status;
		}
		if (rewritten_sql != NULL) {
			if (!rewritten) {
				status = sqlparser_oracle_buffer_reserve_input(&out, sql, out_error);
				if (status != SQLPARSER_STATUS_OK) {
					free(rewritten_sql);
					return status;
				}
				rewritten = 1;
			}
			leading_end = sqlparser_oracle_trim_left(sql, segment_start, statement_end);
			status = sqlparser_oracle_buffer_append_mem(&out, sql + copy_start, leading_end - copy_start, out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_oracle_buffer_append_cstr(&out, rewritten_sql, out_error);
			}
			free(rewritten_sql);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_buffer_release(&out);
				return status;
			}
			copy_start = statement_end;
		}
		if (statement_end >= len) {
			break;
		}
		segment_start = statement_end + 1U;
	}

	if (!rewritten) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_oracle_buffer_append_mem(&out, sql + copy_start, len - copy_start, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_buffer_finish(&out, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return status;
	}
	free(*io_sql);
	*io_sql = sqlparser_oracle_buffer_take(&out);
	if (*io_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_origin_error(
	sqlparser_error_t *out_error,
	const char *message)
{
	sqlparser_error_set_message(
		out_error,
		SQLPARSER_STATUS_INTERNAL_ERROR,
		message);
	return SQLPARSER_STATUS_INTERNAL_ERROR;
}

static int sqlparser_oracle_origin_span_equal(
	const char *left,
	size_t left_offset,
	const char *right,
	size_t right_offset,
	size_t length)
{
	return length == 0U ||
		memcmp(left + left_offset, right + right_offset, length) == 0;
}

static sqlparser_status_t sqlparser_oracle_origin_append_rewritten_statement(
	sqlparser_identifier_origin_writer_t *writer,
	const char *source_sql,
	size_t source_offset,
	size_t source_length,
	const char *rewritten_sql,
	sqlparser_error_t *out_error)
{
	size_t rewritten_length;
	size_t rewritten_pos;
	size_t identifier_end;
	size_t source_pos;
	size_t value_start;
	size_t value_end;
	sqlparser_status_t status;

	rewritten_length = strlen(rewritten_sql);
	if (rewritten_length < 4U ||
	    memcmp(rewritten_sql, "SET ", 4U) != 0) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay found an invalid statement rewrite");
	}
	status = sqlparser_identifier_origin_writer_append_unknown(
		writer,
		4U,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	rewritten_pos = 4U;
	identifier_end = sqlparser_oracle_identifier_token_end_bounded(
		rewritten_sql,
		rewritten_pos,
		rewritten_length);
	if (identifier_end == rewritten_pos) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay could not read a generated identifier");
	}
	status = sqlparser_identifier_origin_writer_append_generated_identifier(
		writer,
		identifier_end - rewritten_pos,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	rewritten_pos = identifier_end;
	if (rewritten_length - rewritten_pos < 3U ||
	    memcmp(rewritten_sql + rewritten_pos, " = ", 3U) != 0) {
		return sqlparser_identifier_origin_writer_append_unknown(
			writer,
			rewritten_length - rewritten_pos,
			out_error);
	}
	status = sqlparser_identifier_origin_writer_append_unknown(
		writer,
		3U,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	rewritten_pos += 3U;

	source_pos = 0U;
	while (source_pos < source_length && source_sql[source_pos] != '=') {
		source_pos++;
	}
	if (source_pos >= source_length) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay could not find an ALTER SESSION value");
	}
	value_start = sqlparser_oracle_trim_left(
		source_sql,
		source_pos + 1U,
		source_length);
	value_end = sqlparser_oracle_session_value_token_end(
		source_sql,
		value_start,
		source_length,
		out_error);
	if (value_end <= value_start ||
	    value_end - value_start > rewritten_length - rewritten_pos ||
	    !sqlparser_oracle_origin_span_equal(
		    source_sql,
		    value_start,
		    rewritten_sql,
		    rewritten_pos,
		    value_end - value_start)) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay found a changed ALTER SESSION value");
	}
	status = sqlparser_identifier_origin_writer_append_input(
		writer,
		source_offset + value_start,
		value_end - value_start,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	rewritten_pos += value_end - value_start;
	if (rewritten_pos == rewritten_length) {
		return SQLPARSER_STATUS_OK;
	}
	if (rewritten_length - rewritten_pos < 2U ||
	    memcmp(rewritten_sql + rewritten_pos, ", ", 2U) != 0) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay found an invalid ALTER SESSION suffix");
	}
	status = sqlparser_identifier_origin_writer_append_unknown(
		writer,
		2U,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	rewritten_pos += 2U;

	source_pos = sqlparser_oracle_trim_left(
		source_sql,
		value_end,
		source_length);
	if (!sqlparser_oracle_ascii_word_equal(
		    source_sql,
		    source_pos,
		    "service")) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay could not find ALTER SESSION SERVICE");
	}
	source_pos = sqlparser_oracle_trim_left(
		source_sql,
		source_pos + strlen("service"),
		source_length);
	if (source_pos >= source_length || source_sql[source_pos] != '=') {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay found an invalid ALTER SESSION SERVICE");
	}
	value_start = sqlparser_oracle_trim_left(
		source_sql,
		source_pos + 1U,
		source_length);
	value_end = sqlparser_oracle_session_value_token_end(
		source_sql,
		value_start,
		source_length,
		out_error);
	if (value_end <= value_start ||
	    value_end - value_start != rewritten_length - rewritten_pos ||
	    !sqlparser_oracle_origin_span_equal(
		    source_sql,
		    value_start,
		    rewritten_sql,
		    rewritten_pos,
		    value_end - value_start)) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay found a changed ALTER SESSION SERVICE");
	}
	return sqlparser_identifier_origin_writer_append_input(
		writer,
		source_offset + value_start,
		value_end - value_start,
		out_error);
}

static sqlparser_status_t sqlparser_oracle_replay_statement_rewrites(
	const char *input_sql,
	const char *rewritten_output,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	sqlparser_identifier_origin_writer_t writer;
	char *statement_sql;
	char *statement_rewrite;
	sqlparser_status_t status;
	size_t input_length;
	size_t output_length;
	size_t segment_start;
	size_t statement_end;
	size_t leading_end;
	size_t copy_start;
	size_t output_pos;

	memset(&writer, 0, sizeof(writer));
	input_length = strlen(input_sql);
	output_length = strlen(rewritten_output);
	status = sqlparser_identifier_origin_writer_begin(
		&writer,
		origins,
		input_length,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	segment_start = 0U;
	copy_start = 0U;
	output_pos = 0U;
	while (segment_start < input_length) {
		statement_end = sqlparser_oracle_statement_end(
			input_sql,
			segment_start);
		leading_end = sqlparser_oracle_skip_leading_trivia(
			input_sql,
			segment_start,
			statement_end,
			0);
		statement_sql = sqlparser_strndup(
			input_sql + leading_end,
			statement_end - leading_end);
		if (statement_sql == NULL) {
			sqlparser_identifier_origin_writer_release(&writer);
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_NO_MEMORY,
				"out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		statement_rewrite = NULL;
		status = sqlparser_oracle_preprocess_raw_statement(
			statement_sql,
			&statement_rewrite,
			out_error);
		if (status == SQLPARSER_STATUS_OK && statement_rewrite == NULL) {
			status = sqlparser_oracle_preprocess_alter_session_switch(
				statement_sql,
				&statement_rewrite,
				out_error);
		}
		if (status == SQLPARSER_STATUS_OK && statement_rewrite == NULL) {
			status = sqlparser_oracle_preprocess_execute_immediate(
				statement_sql,
				&statement_rewrite,
				out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			free(statement_rewrite);
			free(statement_sql);
			sqlparser_identifier_origin_writer_release(&writer);
			return status;
		}
		if (statement_rewrite != NULL) {
			size_t copied_length;
			size_t rewrite_length;

			copied_length = leading_end - copy_start;
			rewrite_length = strlen(statement_rewrite);
			if (output_pos > output_length ||
			    copied_length > output_length - output_pos ||
			    !sqlparser_oracle_origin_span_equal(
				    input_sql,
				    copy_start,
				    rewritten_output,
				    output_pos,
				    copied_length) ||
			    rewrite_length >
				    output_length - output_pos - copied_length ||
			    memcmp(
				    rewritten_output + output_pos + copied_length,
				    statement_rewrite,
				    rewrite_length) != 0) {
				free(statement_rewrite);
				free(statement_sql);
				sqlparser_identifier_origin_writer_release(&writer);
				return sqlparser_oracle_origin_error(
					out_error,
					"Oracle identifier origin replay differs from statement rewrite");
			}
			status = sqlparser_identifier_origin_writer_append_input(
				&writer,
				copy_start,
				copied_length,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status =
					sqlparser_oracle_origin_append_rewritten_statement(
						&writer,
						statement_sql,
						leading_end,
						statement_end - leading_end,
						statement_rewrite,
						out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				free(statement_rewrite);
				free(statement_sql);
				sqlparser_identifier_origin_writer_release(&writer);
				return status;
			}
			output_pos += copied_length + rewrite_length;
			copy_start = statement_end;
		}
		free(statement_rewrite);
		free(statement_sql);
		if (statement_end >= input_length) {
			break;
		}
		segment_start = statement_end + 1U;
	}
	if (output_pos > output_length ||
	    input_length - copy_start > output_length - output_pos ||
	    !sqlparser_oracle_origin_span_equal(
		    input_sql,
		    copy_start,
		    rewritten_output,
		    output_pos,
		    input_length - copy_start)) {
		sqlparser_identifier_origin_writer_release(&writer);
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay differs from rewritten SQL");
	}
	status = sqlparser_identifier_origin_writer_append_input(
		&writer,
		copy_start,
		input_length - copy_start,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_identifier_origin_writer_commit(
			&writer,
			output_length,
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_identifier_origin_writer_release(&writer);
	}
	return status;
}

static size_t sqlparser_oracle_origin_q_literal_end(
	const char *sql,
	size_t start)
{
	size_t prefix_length;
	size_t pos;
	char open_delimiter;
	char close_delimiter;

	prefix_length = sqlparser_oracle_q_quote_prefix_len(sql + start);
	if (prefix_length == 0U ||
	    sql[start + prefix_length + 1U] == '\0') {
		return start;
	}
	open_delimiter = sql[start + prefix_length + 1U];
	close_delimiter = open_delimiter;
	if (open_delimiter == '[') {
		close_delimiter = ']';
	} else if (open_delimiter == '{') {
		close_delimiter = '}';
	} else if (open_delimiter == '(') {
		close_delimiter = ')';
	} else if (open_delimiter == '<') {
		close_delimiter = '>';
	}
	pos = start + prefix_length + 2U;
	while (sql[pos] != '\0') {
		if (sql[pos] == close_delimiter && sql[pos + 1U] == '\'') {
			return pos + 2U;
		}
		pos++;
	}
	return start;
}

static int sqlparser_oracle_origin_dblink_span(
	const char *sql,
	size_t start,
	size_t *out_prefix_end,
	size_t *out_end)
{
	size_t pos;
	size_t part_start[4];
	size_t part_count;
	size_t link_start;
	size_t link_end;

	pos = start;
	part_count = 0U;
	for (;;) {
		size_t identifier_end;

		if (part_count >= sizeof(part_start) / sizeof(part_start[0])) {
			return 0;
		}
		part_start[part_count] = pos;
		identifier_end = sqlparser_oracle_identifier_token_end(sql, pos);
		if (identifier_end == pos ||
		    sqlparser_oracle_public_identifier_is_empty(
			    sql,
			    pos,
			    identifier_end)) {
			return 0;
		}
		part_count++;
		pos = identifier_end;
		if (sql[pos] != '.') {
			break;
		}
		pos++;
	}
	if (sql[pos] != '@') {
		return 0;
	}
	link_start = pos + 1U;
	link_end = sqlparser_oracle_identifier_token_end(sql, link_start);
	if (link_end == link_start ||
	    sqlparser_oracle_public_identifier_is_empty(
		    sql,
		    link_start,
		    link_end)) {
		return 0;
	}
	*out_prefix_end = part_start[part_count - 1U];
	*out_end = link_end;
	return 1;
}

static size_t sqlparser_oracle_origin_bind_end(
	const char *sql,
	size_t start)
{
	size_t end;

	end = start + 1U;
	if (isdigit((unsigned char)sql[end])) {
		while (isdigit((unsigned char)sql[end])) {
			end++;
		}
		return end;
	}
	if (!sqlparser_oracle_is_ident_start((unsigned char)sql[end])) {
		return start;
	}
	end++;
	while (sqlparser_oracle_is_ident_char((unsigned char)sql[end])) {
		end++;
	}
	while (sql[end] == '.' &&
	       sqlparser_oracle_is_ident_start((unsigned char)sql[end + 1U])) {
		end += 2U;
		while (sqlparser_oracle_is_ident_char((unsigned char)sql[end])) {
			end++;
		}
	}
	return end;
}

static size_t sqlparser_oracle_origin_pg_parameter_end(
	const char *sql,
	size_t start,
	size_t length)
{
	size_t end;

	if (start + 1U >= length || sql[start] != '$' ||
	    !isdigit((unsigned char)sql[start + 1U])) {
		return start;
	}
	end = start + 2U;
	while (end < length && isdigit((unsigned char)sql[end])) {
		end++;
	}
	return end;
}

static sqlparser_status_t sqlparser_oracle_origin_flush_input(
	sqlparser_identifier_origin_writer_t *writer,
	size_t input_map_offset,
	size_t *input_start,
	size_t *length,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (*length == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_identifier_origin_writer_append_input(
		writer,
		input_map_offset + *input_start,
		*length,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		*input_start = 0U;
		*length = 0U;
	}
	return status;
}

static sqlparser_status_t sqlparser_oracle_replay_preprocess_range(
	sqlparser_identifier_origin_writer_t *writer,
	const char *input_sql,
	size_t input_map_offset,
	const char *parser_sql,
	size_t parser_length,
	sqlparser_error_t *out_error)
{
	size_t input_pos;
	size_t parser_pos;
	size_t pending_start;
	size_t pending_length;

	input_pos = 0U;
	parser_pos = 0U;
	pending_start = 0U;
	pending_length = 0U;
	while (input_sql[input_pos] != '\0') {
		size_t q_prefix_length;
		size_t input_end;
		size_t parser_end;
		size_t prefix_end;
		sqlparser_status_t status;

		q_prefix_length =
			sqlparser_oracle_q_quote_prefix_len(input_sql + input_pos);
		if (q_prefix_length > 0U) {
			input_end = sqlparser_oracle_origin_q_literal_end(
				input_sql,
				input_pos);
			parser_end = parser_pos < parser_length ?
				sqlparser_oracle_skip_quoted_or_comment_span(
					parser_sql,
					parser_pos) :
				parser_pos;
			if (input_end == input_pos || parser_end <= parser_pos ||
			    parser_sql[parser_pos] != '\'' ||
			    parser_end > parser_length) {
				return sqlparser_oracle_origin_error(
					out_error,
					"Oracle identifier origin replay could not match a q-quoted literal");
			}
			status = sqlparser_oracle_origin_flush_input(
				writer,
				input_map_offset,
				&pending_start,
				&pending_length,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status =
					sqlparser_identifier_origin_writer_append_source_identifier(
						writer, input_map_offset + input_pos, input_end - input_pos,
						parser_end - parser_pos,
						out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			input_pos = input_end;
			parser_pos = parser_end;
			continue;
		}

		if (sqlparser_oracle_is_prefixed_string_literal(input_sql + input_pos)) {
			input_end = sqlparser_oracle_skip_quoted_or_comment_span(
				input_sql,
				input_pos + 1U);
			parser_end = parser_pos < parser_length ?
				sqlparser_oracle_skip_quoted_or_comment_span(
					parser_sql,
					parser_pos) :
				parser_pos;
			if (input_end <= input_pos + 1U ||
			    parser_end <= parser_pos ||
			    parser_sql[parser_pos] != '\'' ||
			    parser_end > parser_length) {
				return sqlparser_oracle_origin_error(
					out_error,
					"Oracle identifier origin replay could not match a national literal");
			}
			status = sqlparser_oracle_origin_flush_input(
				writer,
				input_map_offset,
				&pending_start,
				&pending_length,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status =
					sqlparser_identifier_origin_writer_append_source_identifier(
						writer, input_map_offset + input_pos, input_end - input_pos,
						parser_end - parser_pos,
						out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			input_pos = input_end;
			parser_pos = parser_end;
			continue;
		}

		if (sqlparser_oracle_is_ident_start(
			    (unsigned char)input_sql[input_pos])) {
			const char *internal_keyword;
			size_t source_length;
			size_t internal_length;

			internal_keyword =
				sqlparser_oracle_hierarchy_internal_keyword(
					input_sql,
					input_pos,
					&source_length);
			if (internal_keyword != NULL) {
				internal_length = strlen(internal_keyword);
				if (parser_pos > parser_length ||
				    internal_length > parser_length - parser_pos ||
				    memcmp(
					    parser_sql + parser_pos,
					    internal_keyword,
					    internal_length) != 0) {
					return sqlparser_oracle_origin_error(
						out_error,
						"Oracle identifier origin replay could not match a hierarchy keyword");
				}
				status = sqlparser_oracle_origin_flush_input(
					writer,
					input_map_offset,
					&pending_start,
					&pending_length,
					out_error);
				if (status == SQLPARSER_STATUS_OK) {
					status =
						sqlparser_identifier_origin_writer_append_source_identifier(
							writer,
							input_map_offset + input_pos,
							source_length,
							internal_length,
							out_error);
				}
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				input_pos += source_length;
				parser_pos += internal_length;
				continue;
			}
		}

		if (sqlparser_oracle_is_ident_start(
			    (unsigned char)input_sql[input_pos]) ||
		    input_sql[input_pos] == '"') {
			size_t dblink_end;

			if (sqlparser_oracle_origin_dblink_span(
				    input_sql,
				    input_pos,
				    &prefix_end,
				    &dblink_end)) {
				size_t prefix_length;

				prefix_length = prefix_end - input_pos;
				if (parser_pos > parser_length ||
				    prefix_length > parser_length - parser_pos ||
				    !sqlparser_oracle_origin_span_equal(
					    input_sql,
					    input_pos,
					    parser_sql,
					    parser_pos,
					    prefix_length)) {
					return sqlparser_oracle_origin_error(
						out_error,
						"Oracle identifier origin replay found a changed database-link qualifier");
				}
				status = sqlparser_oracle_origin_flush_input(
					writer,
					input_map_offset,
					&pending_start,
					&pending_length,
					out_error);
				if (status == SQLPARSER_STATUS_OK) {
					status =
						sqlparser_identifier_origin_writer_append_input(
							writer,
							input_map_offset +
								input_pos,
							prefix_length,
							out_error);
				}
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				parser_pos += prefix_length;
				parser_end =
					sqlparser_oracle_identifier_token_end_bounded(
						parser_sql,
						parser_pos,
						parser_length);
				if (parser_end == parser_pos ||
				    parser_end - parser_pos <
					    strlen("sqlparser_oracle_dblink_") + 1U ||
				    memcmp(
					    parser_sql + parser_pos,
					    "sqlparser_oracle_dblink_",
					    strlen("sqlparser_oracle_dblink_")) != 0) {
					return sqlparser_oracle_origin_error(
						out_error,
						"Oracle identifier origin replay could not match a database-link marker");
				}
				status =
					sqlparser_identifier_origin_writer_append_generated_identifier(
						writer,
						parser_end - parser_pos,
						out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				input_pos = dblink_end;
				parser_pos = parser_end;
				continue;
			}
		}

		input_end = sqlparser_oracle_skip_quoted_or_comment_span(
			input_sql,
			input_pos);
		if (input_end > input_pos) {
			if (parser_pos > parser_length ||
			    input_end - input_pos > parser_length - parser_pos ||
			    !sqlparser_oracle_origin_span_equal(
				    input_sql,
				    input_pos,
				    parser_sql,
				    parser_pos,
				    input_end - input_pos)) {
				return sqlparser_oracle_origin_error(
					out_error,
					"Oracle identifier origin replay found changed quoted text or comment");
			}
			if (pending_length == 0U) {
				pending_start = input_pos;
			}
			pending_length += input_end - input_pos;
			parser_pos += input_end - input_pos;
			input_pos = input_end;
			continue;
		}

		if (input_sql[input_pos] == '?') {
			parser_end = sqlparser_oracle_origin_pg_parameter_end(
				parser_sql,
				parser_pos,
				parser_length);
			if (parser_end == parser_pos) {
				return sqlparser_oracle_origin_error(
					out_error,
					"Oracle identifier origin replay could not match a question-mark bind");
			}
			status = sqlparser_oracle_origin_flush_input(
				writer,
				input_map_offset,
				&pending_start,
				&pending_length,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status =
					sqlparser_identifier_origin_writer_append_source_identifier(
						writer,
						input_map_offset + input_pos,
						1U,
						parser_end - parser_pos,
						out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			input_pos++;
			parser_pos = parser_end;
			continue;
		}
		if (input_sql[input_pos] == ':' &&
		    input_sql[input_pos + 1U] != '=' &&
		    input_sql[input_pos + 1U] != ':' &&
		    input_sql[input_pos + 1U] != '\0') {
			input_end = sqlparser_oracle_origin_bind_end(
				input_sql,
				input_pos);
			if (input_end > input_pos) {
				parser_end =
					sqlparser_oracle_origin_pg_parameter_end(
						parser_sql,
						parser_pos,
						parser_length);
				if (parser_end == parser_pos) {
					return sqlparser_oracle_origin_error(
						out_error,
						"Oracle identifier origin replay could not match a named bind");
				}
				status = sqlparser_oracle_origin_flush_input(
					writer,
					input_map_offset,
					&pending_start,
					&pending_length,
					out_error);
				if (status == SQLPARSER_STATUS_OK) {
					status =
						sqlparser_identifier_origin_writer_append_source_identifier(
							writer,
							input_map_offset + input_pos,
							input_end - input_pos,
							parser_end - parser_pos,
							out_error);
				}
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				input_pos = input_end;
				parser_pos = parser_end;
				continue;
			}
		}
		if (sqlparser_oracle_ascii_word_equal(
			    input_sql,
			    input_pos,
			    "into") &&
		    parser_pos <= parser_length &&
		    parser_length - parser_pos >= strlen("into") &&
		    parser_sql[parser_pos] == ',' &&
		    parser_sql[parser_pos + 1U] == ' ' &&
		    parser_sql[parser_pos + 2U] == ' ' &&
		    parser_sql[parser_pos + 3U] == ' ') {
			status = sqlparser_oracle_origin_flush_input(
				writer,
				input_map_offset,
				&pending_start,
				&pending_length,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status =
					sqlparser_identifier_origin_writer_append_unknown(
						writer,
						strlen("into"),
						out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			input_pos += strlen("into");
			parser_pos += strlen("into");
			continue;
		}
		if (sqlparser_oracle_ascii_word_equal(
			    input_sql,
			    input_pos,
			    "minus") &&
		    parser_pos <= parser_length &&
		    parser_length - parser_pos >= strlen("EXCEPT") &&
		    memcmp(
			    parser_sql + parser_pos,
			    "EXCEPT",
			    strlen("EXCEPT")) == 0) {
			status = sqlparser_oracle_origin_flush_input(
				writer,
				input_map_offset,
				&pending_start,
				&pending_length,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status =
					sqlparser_identifier_origin_writer_append_unknown(
						writer,
						strlen("EXCEPT"),
						out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			input_pos += strlen("minus");
			parser_pos += strlen("EXCEPT");
			continue;
		}
		if (parser_pos >= parser_length ||
		    input_sql[input_pos] != parser_sql[parser_pos]) {
			return sqlparser_oracle_origin_error(
				out_error,
				"Oracle identifier origin replay differs from lexical preprocess");
		}
		if (pending_length == 0U) {
			pending_start = input_pos;
		}
		pending_length++;
		input_pos++;
		parser_pos++;
	}
	if (parser_pos != parser_length) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay left unmatched parser SQL");
	}
	return sqlparser_oracle_origin_flush_input(
		writer,
		input_map_offset,
		&pending_start,
		&pending_length,
		out_error);
}

static sqlparser_status_t sqlparser_oracle_replay_preprocess_text(
	const char *input_sql,
	const char *parser_sql,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	sqlparser_identifier_origin_writer_t writer;
	sqlparser_status_t status;

	memset(&writer, 0, sizeof(writer));
	status = sqlparser_identifier_origin_writer_begin(
		&writer,
		origins,
		strlen(input_sql),
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_replay_preprocess_range(
			&writer,
			input_sql,
			0U,
			parser_sql,
			strlen(parser_sql),
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_identifier_origin_writer_commit(
			&writer,
			strlen(parser_sql),
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_identifier_origin_writer_release(&writer);
	}
	return status;
}

static sqlparser_status_t sqlparser_oracle_replay_multi_insert(
	const char *input_sql,
	const char *parser_sql,
	const sqlparser_oracle_state_t *state,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	static const char prefix[] =
		"INSERT INTO sqlparser_oracle_multi_insert_source ";
	static const char syntax_prefix[] = "INSERT INTO ";
	static const char generated_name[] =
		"sqlparser_oracle_multi_insert_source";
	const sqlparser_dialect_multi_insert_t *multi;
	sqlparser_identifier_origin_writer_t writer;
	sqlparser_status_t status;
	size_t input_length;
	size_t source_length;
	size_t source_start;
	size_t source_end;
	size_t parser_length;

	multi = state != NULL ? state->multi_insert : NULL;
	if (multi == NULL || multi->source_public_sql == NULL ||
	    multi->source_parser_sql == NULL) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay is missing multi-insert state");
	}
	parser_length = strlen(parser_sql);
	if (parser_length < sizeof(prefix) - 1U ||
	    memcmp(parser_sql, prefix, sizeof(prefix) - 1U) != 0 ||
	    strcmp(
		    parser_sql + sizeof(prefix) - 1U,
		    multi->source_parser_sql) != 0) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay found invalid multi-insert parser SQL");
	}
	input_length = strlen(input_sql);
	source_length = strlen(multi->source_public_sql);
	source_end = sqlparser_oracle_trim_right(
		input_sql,
		0U,
		input_length);
	if (source_end > 0U && input_sql[source_end - 1U] == ';') {
		source_end = sqlparser_oracle_trim_right(
			input_sql,
			0U,
			source_end - 1U);
	}
	if (source_length > source_end) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay could not locate multi-insert source SELECT");
	}
	source_start = source_end - source_length;
	if (memcmp(
		    input_sql + source_start,
		    multi->source_public_sql,
		    source_length) != 0) {
		return sqlparser_oracle_origin_error(
			out_error,
			"Oracle identifier origin replay found a changed multi-insert source SELECT");
	}

	memset(&writer, 0, sizeof(writer));
	status = sqlparser_identifier_origin_writer_begin(
		&writer,
		origins,
		input_length,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_identifier_origin_writer_append_unknown(
			&writer,
			sizeof(syntax_prefix) - 1U,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status =
			sqlparser_identifier_origin_writer_append_generated_identifier(
				&writer,
				sizeof(generated_name) - 1U,
				out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_identifier_origin_writer_append_unknown(
			&writer,
			1U,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_replay_preprocess_range(
			&writer,
			multi->source_public_sql,
			source_start,
			multi->source_parser_sql,
			strlen(multi->source_parser_sql),
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_identifier_origin_writer_commit(
			&writer,
			parser_length,
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_identifier_origin_writer_release(&writer);
	}
	return status;
}

/* Check the registered owner before any Oracle-private state inspection. */
static int sqlparser_oracle_multi_insert_commit_owner(const sqlparser_handle_t *handle)
{
	const sqlparser_dialect_ops_t *owner;
	if (handle == NULL) return 0;
	if (handle->dialect == SQLPARSER_DIALECT_ORACLE) {
		owner = sqlparser_dialect_oracle_ops();
	} else if (handle->dialect == SQLPARSER_DIALECT_KINGBASE_ORACLE) {
		owner = sqlparser_dialect_kingbase_oracle_ops();
	} else if (handle->dialect == SQLPARSER_DIALECT_VASTBASE_ORACLE) {
		owner = sqlparser_dialect_vastbase_oracle_ops();
	} else {
		return 0;
	}
	return handle->dialect_ops == owner &&
		handle->dialect_ops == sqlparser_dialect_get_ops(handle->dialect);
}

static sqlparser_dialect_multi_insert_t *sqlparser_oracle_owned_multi_insert(
	const sqlparser_handle_t *handle)
{
	if (!sqlparser_oracle_multi_insert_commit_owner(handle) ||
	    handle->dialect_state == NULL) return NULL;
	return ((sqlparser_oracle_state_t *)handle->dialect_state)->multi_insert;
}

void sqlparser_oracle_multi_insert_invalidate_source(sqlparser_handle_t *handle)
{
	sqlparser_dialect_multi_insert_t *multi = sqlparser_oracle_owned_multi_insert(handle);
	if (multi != NULL) {
		multi->oracle_generic_spans_equivalent = 0;
		multi->oracle_graph_header_flags = 0U;
		memset(&multi->oracle_source_provenance, 0, sizeof(multi->oracle_source_provenance));
		multi->oracle_pending_count = 0U;
		multi->oracle_pending_disabled = 0;
	}
}

void sqlparser_oracle_multi_insert_discard_initial_span_proof(sqlparser_handle_t *handle)
{
	sqlparser_dialect_multi_insert_t *multi = sqlparser_oracle_owned_multi_insert(handle);
	if (multi != NULL) multi->oracle_generic_spans_equivalent = 0;
}

void sqlparser_oracle_multi_insert_discard_graph_header_proof(sqlparser_handle_t *handle)
{
	sqlparser_dialect_multi_insert_t *multi = sqlparser_oracle_owned_multi_insert(handle);
	if (multi != NULL) multi->oracle_graph_header_flags = 0U;
}

/* Called by the real outer preprocessing flow, never by a dialect tag alone. */
void sqlparser_oracle_multi_insert_record_outer_identity(
	const sqlparser_dialect_ops_t *outer_owner,
	const sqlparser_dialect_ops_t *base_owner, void *state, int identity)
{
	sqlparser_oracle_state_t *oracle;
	if (outer_owner != sqlparser_dialect_vastbase_oracle_ops() ||
	    outer_owner != sqlparser_dialect_get_ops(SQLPARSER_DIALECT_VASTBASE_ORACLE) ||
	    base_owner != sqlparser_dialect_oracle_ops() ||
	    base_owner != sqlparser_dialect_get_ops(SQLPARSER_DIALECT_ORACLE) || state == NULL) return;
	oracle = (sqlparser_oracle_state_t *)state;
	if (oracle->multi_insert != NULL)
		oracle->multi_insert->oracle_outer_identity &= identity != 0;
}

void sqlparser_oracle_multi_insert_certify_source(sqlparser_handle_t *handle)
{
	sqlparser_dialect_multi_insert_t *multi = sqlparser_oracle_owned_multi_insert(handle);
	if (multi == NULL) return;
	multi->oracle_source_provenance.sql = handle->sql;
	multi->oracle_source_provenance.parser_sql = handle->parser_sql;
	multi->oracle_source_provenance.wire = handle->parse_tree.data;
	multi->oracle_source_provenance.state = handle->dialect_state;
	multi->oracle_source_provenance.sql_length = handle->sql_len;
	multi->oracle_source_provenance.parser_sql_length = handle->parser_sql_len;
	multi->oracle_source_provenance.wire_length = handle->parse_tree.len;
	multi->oracle_source_provenance.generation = handle->generation;
}

int sqlparser_oracle_multi_insert_source_is_current(const sqlparser_handle_t *handle)
{
	const sqlparser_dialect_multi_insert_t *multi = sqlparser_oracle_owned_multi_insert(handle);
	if (multi == NULL) return 0;
	return multi->oracle_source_provenance.sql != NULL &&
		multi->oracle_source_provenance.sql == handle->sql &&
		multi->oracle_source_provenance.parser_sql == handle->parser_sql &&
		multi->oracle_source_provenance.wire != NULL &&
		multi->oracle_source_provenance.wire == handle->parse_tree.data &&
		multi->oracle_source_provenance.state == handle->dialect_state &&
		multi->oracle_source_provenance.sql_length == handle->sql_len &&
		multi->oracle_source_provenance.parser_sql_length == handle->parser_sql_len &&
		multi->oracle_source_provenance.wire_length == handle->parse_tree.len &&
		multi->oracle_source_provenance.generation == handle->generation &&
		handle->surface_source_edits.count == 0U &&
		(handle->patch_batch_flags &
		 (SQLPARSER_PATCH_BATCH_AST_DIRTY | SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY)) == 0U;
}

int sqlparser_oracle_multi_insert_graph_headers_simple(
	const sqlparser_handle_t *handle, const sqlparser_dialect_multi_insert_t *multi)
{
	const sqlparser_dialect_multi_insert_t *owned = sqlparser_oracle_owned_multi_insert(handle);
	return owned != NULL && owned == multi &&
		(owned->oracle_graph_header_flags & SQLPARSER_ORACLE_GRAPH_HEADER_SIMPLE_ASCII_ALL) != 0U &&
		handle->control == NULL && handle->statement_count == 1U &&
		sqlparser_oracle_multi_insert_source_is_current(handle) &&
		sqlparser_oracle_span_ascii_ctype();
}

int sqlparser_oracle_multi_insert_certified_cell_span(
	const sqlparser_handle_t *handle, size_t branch_index, size_t column_index,
	size_t *out_start, size_t *out_end)
{
	const sqlparser_dialect_multi_insert_t *multi;
	const sqlparser_dialect_multi_insert_branch_t *branch;
	const sqlparser_oracle_cell_span_t *span;
	size_t id;
	if (out_start == NULL || out_end == NULL ||
	    !sqlparser_oracle_multi_insert_source_is_current(handle)) return 0;
	multi = sqlparser_oracle_owned_multi_insert(handle);
	if (!multi->oracle_spans_complete || !multi->oracle_spans_identity ||
	    !multi->oracle_outer_identity || multi->oracle_spans == NULL ||
	    multi->branches == NULL || branch_index >= multi->branch_count ||
	    multi->oracle_source_start > handle->sql_len) return 0;
	branch = &multi->branches[branch_index];
	if (branch->ordinal != branch_index || !sqlparser_oracle_branch_has_cells(branch) ||
	    column_index >= branch->cell_count ||
	    column_index > SIZE_MAX - branch->oracle_span_base) return 0;
	id = branch->oracle_span_base + column_index;
	if (id >= multi->oracle_span_count) return 0;
	span = &multi->oracle_spans[id];
	if ((span->lexical_flags & SQLPARSER_ORACLE_CELL_IDENTITY) == 0U ||
	    span->source_length == 0U || span->source_start >= multi->oracle_source_start ||
	    span->source_length > multi->oracle_source_start - span->source_start) return 0;
	*out_start = span->source_start;
	*out_end = (size_t)span->source_start + span->source_length;
	return 1;
}

int sqlparser_oracle_multi_insert_initial_cell_span(
	const sqlparser_handle_t *handle, size_t branch_index, size_t column_index,
	size_t *statement_start, size_t *statement_end, size_t *values_position,
	size_t *out_start, size_t *out_end)
{
	const sqlparser_dialect_multi_insert_t *multi;
	const sqlparser_dialect_multi_insert_branch_t *branch;
	size_t start, end, cell_start, cell_end;
	/* Owner/freshness precede Oracle-private reads. This proof is issued only
	 * by complete constructor facts, never by the ordinary identity flag. */
	if (statement_start == NULL || statement_end == NULL || values_position == NULL ||
	    out_start == NULL || out_end == NULL ||
	    !sqlparser_oracle_multi_insert_source_is_current(handle) ||
	    handle->control != NULL || handle->statement_count != 1U) return 0;
	multi = sqlparser_oracle_owned_multi_insert(handle);
	if (!multi->oracle_generic_spans_equivalent ||
	    multi->mode != SQLPARSER_DIALECT_MULTI_INSERT_ALL ||
	    !sqlparser_oracle_span_ascii_ctype() ||
	    multi->source_public_sql == NULL || multi->oracle_source_length == 0U ||
	    multi->oracle_source_start > handle->sql_len ||
	    multi->oracle_source_length > handle->sql_len - multi->oracle_source_start ||
	    !sqlparser_oracle_multi_insert_certified_cell_span(
		    handle, branch_index, column_index, &cell_start, &cell_end)) return 0;
	branch = &multi->branches[branch_index];
	end = (size_t)multi->oracle_source_start + multi->oracle_source_length;
	/* The proof excludes leading comments/empty statements. This is only the
	 * existing leading whitespace prefix, not a statement/source scan. */
	start = sqlparser_oracle_trim_left(handle->sql, 0U, end);
	if (start >= multi->oracle_source_start ||
	    branch->oracle_values_position < start ||
	    branch->oracle_values_position >= cell_start || cell_end > end) return 0;
	*statement_start = start;
	*statement_end = end;
	*values_position = branch->oracle_values_position;
	*out_start = cell_start;
	*out_end = cell_end;
	return 1;
}

sqlparser_status_t sqlparser_oracle_try_replay_certified_multi_insert_origins(
	const sqlparser_handle_t *handle,
	sqlparser_identifier_origin_map_t **out_origins,
	sqlparser_error_t *out_error)
{
	const sqlparser_dialect_multi_insert_t *multi;
	sqlparser_identifier_origin_map_t *origins;
	sqlparser_status_t status;

	if (out_origins != NULL) *out_origins = NULL;
	if (handle == NULL || out_origins == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT,
			"handle and identifier origin output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	/* This gate checks the registered owner before inspecting Oracle state,
	 * then the exact owned source/parser/wire/state, lengths and generation.
	 * The constructor recorded the real Oracle rewrite result and, when
	 * applicable, the real registered Vastbase outer/base rewrite results. */
	if (!sqlparser_oracle_multi_insert_source_is_current(handle))
		return SQLPARSER_STATUS_OK;
	multi = sqlparser_oracle_owned_multi_insert(handle);
	if (!multi->oracle_outer_identity) return SQLPARSER_STATUS_OK;

	origins = NULL;
	status = sqlparser_identifier_origin_map_new_identity(
		handle->sql_len, &origins, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		/* Keep the complete existing writer: generated prefix, exact parser
		 * bytes, retained source SELECT, and every source lexical rewrite.
		 * Only already-proven identity outer scans are omitted. Cell kinds,
		 * widths and targets do not participate in admission. */
		status = sqlparser_oracle_replay_multi_insert(
			handle->sql, handle->parser_sql, handle->dialect_state,
			origins, out_error);
	}
	if (status == SQLPARSER_STATUS_OK &&
	    sqlparser_identifier_origin_map_output_length(origins) != handle->parser_sql_len) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR,
			"identifier origin replay differs from parser input");
		status = SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_identifier_origin_map_destroy(origins);
		return status;
	}
	*out_origins = origins;
	return SQLPARSER_STATUS_OK;
}

/* Called only after the unchanged planner has validated and inserted an edit.
 * Keep IDs privately, without enlarging generic edits or retaining their
 * reallocatable array, payloads, caller selectors, or graph storage. */
void sqlparser_oracle_note_multi_insert_edit(
	sqlparser_handle_t *handle, size_t statement_index,
	size_t branch_index, size_t column_index, size_t start, size_t end)
{
	sqlparser_dialect_multi_insert_t *multi;
	const sqlparser_dialect_multi_insert_branch_t *branch;
	const sqlparser_oracle_cell_span_t *span;
	uint32_t *next;
	size_t id, capacity;
	if (!sqlparser_oracle_multi_insert_source_is_current(handle)) return;
	multi = sqlparser_oracle_owned_multi_insert(handle);
	if (!multi->oracle_spans_complete || !multi->oracle_spans_identity ||
	    !multi->oracle_outer_identity || multi->oracle_pending_disabled ||
	    statement_index != 0U || branch_index >= multi->branch_count) return;
	branch = &multi->branches[branch_index];
	if (column_index >= branch->cell_count || column_index > UINT32_MAX ||
	    column_index > SIZE_MAX - branch->oracle_span_base) return;
	id = branch->oracle_span_base + column_index;
	if (id >= multi->oracle_span_count || id >= UINT32_MAX) return;
	span = &multi->oracle_spans[id];
	if (start != span->source_start || end < start || end - start != span->source_length ||
	    (span->lexical_flags & SQLPARSER_ORACLE_CELL_ORDINARY_STRING) == 0U) return;
	if (multi->oracle_pending_count == multi->oracle_pending_capacity) {
		capacity = multi->oracle_pending_capacity == 0U ? 16U : multi->oracle_pending_capacity * 2U;
		if (capacity < multi->oracle_pending_capacity || capacity > SIZE_MAX / sizeof(*next)) goto disable;
		next = (uint32_t *)realloc(multi->oracle_pending_ids, capacity * sizeof(*next));
		if (next == NULL) goto disable;
		multi->oracle_pending_ids = next;
		multi->oracle_pending_capacity = capacity;
	}
	multi->oracle_pending_ids[multi->oracle_pending_count++] = (uint32_t)id;
	return;
disable:
	/* This metadata is optional. Preserve planner errors/order and let the
	 * established stage-6 certificate/fallback decide this materialization. */
	free(multi->oracle_pending_ids);
	multi->oracle_pending_ids = NULL;
	multi->oracle_pending_count = multi->oracle_pending_capacity = 0U;
	multi->oracle_pending_disabled = 1;
}

typedef struct {
	int cell_storage;
	union {
		sqlparser_dialect_multi_insert_value_t *legacy;
		sqlparser_oracle_compact_value_t *compact;
	} target;
	char *public_sql;
	char *parser_sql;
	char *decoded;
	sqlparser_oracle_compact_value_t compact;
} sqlparser_oracle_string_commit_item_t;

/* Recognize exactly one ordinary token, with byte-exact Oracle decoding.
 * UTF-8 and doubled quotes are ordinary bytes; escape/control spellings are
 * deliberately left to the unchanged reparse path. No has_literal shortcut. */
static int sqlparser_oracle_commit_string_token(
	const char *text, size_t length, const char *expected, char *decoded)
{
	size_t read, write = 0U;
	if (text == NULL || length < 2U || text[0] != '\'' ||
	    text[length - 1U] != '\'') return 0;
	for (read = 1U; read < length - 1U; read++) {
		unsigned char c = (unsigned char)text[read];
		if (c < 32U || c == 127U || c == '\\') return 0;
		if (c == '\'') {
			if (read + 1U >= length - 1U || text[read + 1U] != '\'') return 0;
			read++;
		}
		if (expected != NULL && (unsigned char)expected[write] != c) return 0;
		if (decoded != NULL) decoded[write] = (char)c;
		write++;
	}
	if (expected != NULL && expected[write] != '\0') return 0;
	if (decoded != NULL) decoded[write] = '\0';
	return 1;
}

static const char *sqlparser_oracle_commit_owned_string(
	const sqlparser_dialect_multi_insert_branch_t *branch, size_t column)
{
	const sqlparser_dialect_multi_insert_value_t *legacy = sqlparser_oracle_cell_legacy(branch, column);
	const sqlparser_literal_view_t *literal = sqlparser_oracle_cell_literal(branch, column);
	const char *public_sql = sqlparser_oracle_cell_public_sql(branch, column);
	const char *parser_sql = sqlparser_oracle_cell_parser_sql(branch, column);
	if (!sqlparser_oracle_cell_has_literal(branch, column) ||
	    literal->kind != SQLPARSER_LITERAL_KIND_STRING ||
	    public_sql == NULL || parser_sql == NULL || literal->string_value == NULL) return NULL;
	if (legacy != NULL) {
		if (legacy->has_bind || legacy->has_bind_position || legacy->literal_float_value != NULL ||
		    legacy->literal_string_value == NULL || literal->string_value != legacy->literal_string_value)
			return NULL;
	} else {
		/* Ownership and independent slices are required storage invariants,
		 * not optional lexical proof bits. Also retain exact decoder checking. */
		size_t length = strlen(public_sql);
		if (parser_sql != public_sql + length + 1U || strcmp(public_sql, parser_sql) != 0 ||
		    literal->string_value != parser_sql + length + 1U || literal->float_value != NULL ||
		    !sqlparser_oracle_commit_string_token(public_sql, length, literal->string_value, NULL))
			return NULL;
	}
	return literal->string_value;
}

static void sqlparser_oracle_commit_item_target(
	sqlparser_oracle_string_commit_item_t *item,
	sqlparser_dialect_multi_insert_branch_t *branch, size_t column)
{
	item->cell_storage = branch->cell_storage;
	if (branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT)
		item->target.compact = &branch->oracle_compact_cells[column];
	else item->target.legacy = &branch->cells[column];
}

/* Read-only certification against retained branch ownership. It scans each
 * VALUES list once, never constructs branches or changes caller edit order.
 * A second, identical pass fills only changed-cell pointers after admission. */
static int sqlparser_oracle_certify_string_edits(
	const sqlparser_handle_t *handle,
	sqlparser_dialect_multi_insert_t *multi,
	const sqlparser_surface_source_edits_t *edits,
	sqlparser_oracle_string_commit_item_t *plan)
{
	static const char prefix[] = "INSERT INTO sqlparser_oracle_multi_insert_source ";
	const char *sql = handle->sql;
	size_t end, source_start, source_length, pos, branch_index, edit_index = 0U;
	int nested = handle->dialect == SQLPARSER_DIALECT_KINGBASE_ORACLE;

	if (multi->mode != SQLPARSER_DIALECT_MULTI_INSERT_ALL ||
	    multi->branches == NULL || multi->branch_count == 0U ||
	    multi->source_public_sql == NULL || multi->source_parser_sql == NULL ||
	    strcmp(multi->source_public_sql, multi->source_parser_sql) != 0 ||
	    handle->parser_sql_len < sizeof(prefix) - 1U ||
	    memcmp(handle->parser_sql, prefix, sizeof(prefix) - 1U) != 0 ||
	    strcmp(handle->parser_sql + sizeof(prefix) - 1U, multi->source_parser_sql) != 0)
		return 0;
	end = sqlparser_oracle_trim_right(sql, 0U, handle->sql_len);
	if (end > 0U && sql[end - 1U] == ';') end = sqlparser_oracle_trim_right(sql, 0U, end - 1U);
	source_length = strlen(multi->source_public_sql);
	if (source_length == 0U || source_length > end) return 0;
	source_start = end - source_length;
	if (memcmp(sql + source_start, multi->source_public_sql, source_length) != 0 ||
	    !sqlparser_oracle_ascii_word_equal(sql, source_start, "select")) return 0;
	pos = sqlparser_oracle_skip_leading_trivia(sql, 0U, source_start, nested);
	if (!sqlparser_oracle_ascii_word_equal(sql, pos, "insert")) return 0;
	pos = sqlparser_oracle_skip_leading_trivia(sql, pos + 6U, source_start, nested);
	if (!sqlparser_oracle_ascii_word_equal(sql, pos, "all")) return 0;
	pos += 3U;
	for (branch_index = 0U; branch_index < multi->branch_count; branch_index++) {
		sqlparser_dialect_multi_insert_branch_t *branch = &multi->branches[branch_index];
		size_t close, item_start, column = 0U, depth = 0U;
		if (branch->ordinal != branch_index || !sqlparser_oracle_branch_has_cells(branch) || branch->cell_count == 0U ||
		    branch->has_condition || branch->is_else || branch->condition_group_id != 0U ||
		    branch->condition_public_sql != NULL || branch->condition_parser_sql != NULL) return 0;
		pos = sqlparser_oracle_skip_leading_trivia(sql, pos, source_start, nested);
		if (!sqlparser_oracle_ascii_word_equal(sql, pos, "into") ||
		    !sqlparser_oracle_find_top_level_word(sql, pos + 4U, source_start, "values", &pos)) return 0;
		pos = sqlparser_oracle_trim_left(sql, pos + 6U, source_start);
		if (!sqlparser_oracle_find_matching_paren(sql, pos, source_start, &close)) return 0;
		item_start = ++pos;
		while (pos <= close) {
			size_t skipped = pos < close ? sqlparser_oracle_skip_quoted_or_comment_span(sql, pos) : pos;
			if (skipped > pos) {
				if (skipped > close) return 0;
				pos = skipped;
				continue;
			}
			if (pos < close && sql[pos] == '(') { depth++; pos++; continue; }
			if (pos < close && sql[pos] == ')') {
				if (depth == 0U) return 0;
				depth--; pos++; continue;
			}
			if (pos == close || (depth == 0U && sql[pos] == ',')) {
				size_t start = sqlparser_oracle_trim_left(sql, item_start, pos);
				size_t finish = sqlparser_oracle_trim_right(sql, start, pos);
				const char *public_sql, *parser_sql;
				size_t cell_index;
				if (depth != 0U || start == finish || column >= branch->cell_count) return 0;
				cell_index = column++;
				public_sql = sqlparser_oracle_cell_public_sql(branch, cell_index);
				parser_sql = sqlparser_oracle_cell_parser_sql(branch, cell_index);
				if (public_sql == NULL || parser_sql == NULL ||
				    strlen(public_sql) != finish - start ||
				    memcmp(sql + start, public_sql, finish - start) != 0 ||
				    strcmp(public_sql, parser_sql) != 0) return 0;
				if (edit_index < edits->count && edits->items[edit_index].source_start < finish) {
					const sqlparser_surface_source_edit_t *edit = &edits->items[edit_index];
					const char *decoded = sqlparser_oracle_commit_owned_string(branch, cell_index);
					if (edit->source_start != start || edit->source_end != finish ||
					    decoded == NULL ||
					    !sqlparser_oracle_commit_string_token(sql + start, finish - start,
						decoded, NULL) ||
					    edit->replacement == NULL || strlen(edit->replacement) != edit->replacement_length ||
					    !sqlparser_oracle_commit_string_token(edit->replacement, edit->replacement_length, NULL, NULL))
						return 0;
					if (plan != NULL) sqlparser_oracle_commit_item_target(&plan[edit_index], branch, cell_index);
					edit_index++;
				}
				item_start = pos + 1U;
			}
			pos++;
		}
		if (column != branch->cell_count) return 0;
	}
	pos = sqlparser_oracle_skip_leading_trivia(sql, pos, source_start, nested);
	return pos == source_start && edit_index == edits->count;
}

static int sqlparser_oracle_cell_id_compare(const void *left, const void *right)
{
	uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
	return a < b ? -1 : a > b;
}

/* Only the private IDs are sorted; caller validation and public edit conflict
 * handling have already run in their original order. All source/type facts
 * were issued by the constructor and carried by the current source proof. */
static int sqlparser_oracle_certify_indexed_edits(
	const sqlparser_handle_t *handle, sqlparser_dialect_multi_insert_t *multi,
	const sqlparser_surface_source_edits_t *edits,
	sqlparser_oracle_string_commit_item_t *plan)
{
	size_t index, unique = 0U, branch_index = 0U;
	if (!multi->oracle_spans_complete || !multi->oracle_spans_identity ||
	    !multi->oracle_outer_identity || multi->oracle_pending_disabled ||
	    multi->oracle_pending_count == 0U || multi->oracle_spans == NULL ||
	    multi->branches == NULL || multi->branch_count == 0U ||
	    multi->oracle_source_start > handle->sql_len ||
	    multi->oracle_source_length > handle->sql_len - multi->oracle_source_start) return 0;
	if (plan == NULL) {
		qsort(multi->oracle_pending_ids, multi->oracle_pending_count,
			sizeof(*multi->oracle_pending_ids), sqlparser_oracle_cell_id_compare);
		for (index = 0U; index < multi->oracle_pending_count; index++) {
			uint32_t id = multi->oracle_pending_ids[index];
			if (unique == 0U || multi->oracle_pending_ids[unique - 1U] != id)
				multi->oracle_pending_ids[unique++] = id;
		}
		multi->oracle_pending_count = unique;
	}
	if (multi->oracle_pending_count != edits->count) return 0;
	for (index = 0U; index < edits->count; index++) {
		size_t id = multi->oracle_pending_ids[index], column;
		const sqlparser_surface_source_edit_t *edit = &edits->items[index];
		const sqlparser_oracle_cell_span_t *span;
		sqlparser_dialect_multi_insert_branch_t *branch;
		if (id >= multi->oracle_span_count) return 0;
		span = &multi->oracle_spans[id];
		while (branch_index + 1U < multi->branch_count &&
		       multi->branches[branch_index + 1U].oracle_span_base <= id) branch_index++;
		branch = &multi->branches[branch_index];
		if (branch->oracle_span_base > id || branch->ordinal != branch_index || !sqlparser_oracle_branch_has_cells(branch))
			return 0;
		column = id - branch->oracle_span_base;
		if (column >= branch->cell_count) return 0;
		if (edit->source_start != span->source_start || edit->source_end < edit->source_start ||
		    edit->source_end - edit->source_start != span->source_length ||
		    edit->source_end > multi->oracle_source_start ||
		    (span->lexical_flags & (SQLPARSER_ORACLE_CELL_ORDINARY_STRING | SQLPARSER_ORACLE_CELL_IDENTITY)) !=
			(SQLPARSER_ORACLE_CELL_ORDINARY_STRING | SQLPARSER_ORACLE_CELL_IDENTITY) ||
		    sqlparser_oracle_commit_owned_string(branch, column) == NULL ||
		    edit->replacement == NULL || edit->replacement_length > UINT32_MAX ||
		    strlen(edit->replacement) != edit->replacement_length ||
		    !sqlparser_oracle_commit_string_token(edit->replacement, edit->replacement_length, NULL, NULL)) return 0;
		if (plan != NULL) sqlparser_oracle_commit_item_target(&plan[index], branch, column);
	}
	return 1;
}

/* Integer-only maintenance reads no cell text and allocates nothing. The
 * validated edits bound every shifted offset by the final SQL length; keep
 * explicit narrowing guards too, discarding optional facts on any miss. */
static void sqlparser_oracle_shift_cell_spans(sqlparser_dialect_multi_insert_t *multi,
	const sqlparser_surface_source_edits_t *edits, size_t new_length)
{
	size_t index, edit_index = 0U;
	int64_t delta = 0;
	for (index = 0U; index < multi->oracle_span_count; index++) {
		sqlparser_oracle_cell_span_t *span = &multi->oracle_spans[index];
		int64_t shifted = (int64_t)span->source_start + delta;
		size_t length = span->source_length;
		if (shifted < 0 || (uint64_t)shifted > UINT32_MAX || (uint64_t)shifted > new_length)
			goto disable;
		if (edit_index < edits->count && multi->oracle_pending_ids[edit_index] == index) {
			length = edits->items[edit_index].replacement_length;
			delta += (int64_t)length - span->source_length;
			edit_index++;
		}
		if (length > UINT32_MAX || length > new_length - (size_t)shifted) goto disable;
		span->source_start = (uint32_t)shifted;
		span->source_length = (uint32_t)length;
	}
	{
		int64_t shifted = (int64_t)multi->oracle_source_start + delta;
		if (edit_index != edits->count || shifted < 0 || (uint64_t)shifted > UINT32_MAX ||
		    (uint64_t)shifted > new_length || multi->oracle_source_length > new_length - (size_t)shifted)
			goto disable;
		multi->oracle_source_start = (uint32_t)shifted;
	}
	return;
disable:
	sqlparser_oracle_discard_cell_spans(multi);
}

sqlparser_status_t sqlparser_oracle_try_commit_multi_insert_strings(
	sqlparser_handle_t *handle,
	const sqlparser_surface_source_edits_t *edits,
	char **owned_sql,
	int *out_handled,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_state_t *state;
	sqlparser_oracle_string_commit_item_t *plan = NULL;
	sqlparser_identifier_origin_map_t *origins = NULL;
	sqlparser_status_t status = SQLPARSER_STATUS_OK;
	size_t index;
	size_t new_length;
	int identity, indexed;

	*out_handled = 0;
	/* The owner/source/generation certificate is invalidated by every generic
	 * mutation, including a dirty AST later flushed within a mixed batch. */
	if (!sqlparser_oracle_multi_insert_source_is_current(handle) ||
	    edits == NULL || edits->count == 0U || owned_sql == NULL || *owned_sql == NULL ||
	    handle->control != NULL || handle->statement_count != 1U ||
	    handle->sql == handle->parser_sql || handle->identifier_mutation_count != 0U ||
	    (handle->patch_batch_flags & ~(SQLPARSER_PATCH_BATCH_ACTIVE | SQLPARSER_PATCH_BATCH_IN_PLACE)) != 0U)
		return SQLPARSER_STATUS_OK;
	state = (sqlparser_oracle_state_t *)handle->dialect_state;
	if (state->multi_insert == NULL || state->bind_count != 0U || state->bind_occurrence_count != 0U ||
	    state->prepared_binds.count != 0U || state->prepared_binds.occurrence_count != 0U ||
	    state->national_literals.count != 0U || state->national_literals.fragment_start != 0U ||
	    (state->national_literals.fragment_literal_base != 0U &&
	     state->national_literals.fragment_literal_base != state->national_literals.literal_count) ||
	    state->dblink_count != 0U ||
	    state->next_dblink_id != 0U || state->minuses.count != 0U || state->minuses.except_count != 0U ||
	    state->minuses.fragment_start != 0U || state->minuses.fragment_except_base != 0U ||
	    state->returning_into.count != 0U)
		return SQLPARSER_STATUS_OK;
	new_length = strlen(*owned_sql);
	indexed = new_length <= UINT32_MAX &&
		sqlparser_oracle_certify_indexed_edits(handle, state->multi_insert, edits, NULL);
	if (!indexed && !sqlparser_oracle_certify_string_edits(handle, state->multi_insert, edits, NULL))
		return SQLPARSER_STATUS_OK;
	if (!indexed && handle->dialect == SQLPARSER_DIALECT_VASTBASE_ORACLE) {
		status = sqlparser_vastbase_oracle_multi_insert_identity_input(handle, handle->sql, &identity, out_error);
		if (status != SQLPARSER_STATUS_OK || !identity) goto done;
		status = sqlparser_vastbase_oracle_multi_insert_identity_input(handle, *owned_sql, &identity, out_error);
		if (status != SQLPARSER_STATUS_OK || !identity) goto done;
	}
	if (edits->count > SIZE_MAX / sizeof(*plan)) goto no_memory;
	plan = (sqlparser_oracle_string_commit_item_t *)calloc(edits->count, sizeof(*plan));
	if (plan == NULL) goto no_memory;
	if (!(indexed ? sqlparser_oracle_certify_indexed_edits(handle, state->multi_insert, edits, plan) :
	      sqlparser_oracle_certify_string_edits(handle, state->multi_insert, edits, plan))) goto done;
	for (index = 0U; index < edits->count; index++) {
		const sqlparser_surface_source_edit_t *edit = &edits->items[index];
		if (plan[index].cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
			char *decoded;
			plan[index].compact.literal = plan[index].target.compact->literal;
			plan[index].compact.has_literal = plan[index].target.compact->has_literal;
			status = sqlparser_oracle_compact_text_block(edit->replacement, edit->replacement_length,
				edit->replacement_length - 1U, &plan[index].compact, &decoded, out_error);
			if (status != SQLPARSER_STATUS_OK) goto done;
			(void)sqlparser_oracle_commit_string_token(edit->replacement, edit->replacement_length, NULL, decoded);
			plan[index].compact.literal.string_value = decoded;
		} else {
			plan[index].public_sql = sqlparser_strndup(edit->replacement, edit->replacement_length);
			plan[index].parser_sql = sqlparser_strndup(edit->replacement, edit->replacement_length);
			plan[index].decoded = (char *)malloc(edit->replacement_length - 1U);
			if (plan[index].public_sql == NULL || plan[index].parser_sql == NULL || plan[index].decoded == NULL)
				goto no_memory;
			(void)sqlparser_oracle_commit_string_token(edit->replacement, edit->replacement_length, NULL, plan[index].decoded);
		}
	}
	/* The native parser input is unchanged. Replay only its source SELECT
	 * origins at the new public offset, never reconstruct branch/cell state. */
	status = sqlparser_identifier_origin_map_new_identity(new_length, &origins, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_replay_multi_insert(*owned_sql, handle->parser_sql, state, origins, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) goto done;
	if (sqlparser_identifier_origin_map_output_length(origins) != handle->parser_sql_len) {
		status = SQLPARSER_STATUS_INTERNAL_ERROR;
		sqlparser_error_set_message(out_error, status, "certified multi-insert origin length differs from parser SQL");
		goto done;
	}
	/* All allocations and all borrowed reads finished. Every target retains
	 * its original scalar metadata; one String replaces one String, so global
	 * String, bind and restoration ordinals must not be incremented. */
	if (indexed) sqlparser_oracle_shift_cell_spans(state->multi_insert, edits, new_length);
	else sqlparser_oracle_discard_cell_spans(state->multi_insert);
	sqlparser_handle_invalidate_derived(handle);
	for (index = 0U; index < edits->count; index++) {
		if (plan[index].cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
			sqlparser_oracle_compact_value_t *value = plan[index].target.compact;
			char *old_block = value->public_sql;
			*value = plan[index].compact;
			plan[index].compact.public_sql = NULL;
			free(old_block);
		} else {
			sqlparser_dialect_multi_insert_value_t *value = plan[index].target.legacy;
			free(value->public_sql);
			free(value->parser_sql);
			free(value->literal_string_value);
			value->public_sql = plan[index].public_sql;
			value->parser_sql = plan[index].parser_sql;
			value->literal_string_value = plan[index].decoded;
			value->literal.string_value = plan[index].decoded;
			plan[index].public_sql = plan[index].parser_sql = plan[index].decoded = NULL;
		}
	}
	free(handle->sql);
	handle->sql = *owned_sql;
	*owned_sql = NULL;
	handle->sql_len = new_length;
	sqlparser_identifier_origin_map_destroy(handle->identifier_origins);
	handle->identifier_origins = origins;
	origins = NULL;
	handle->surface_source_complete = 1;
	handle->generation++;
	sqlparser_oracle_multi_insert_certify_source(handle);
	*out_handled = 1;
	goto done;
no_memory:
	status = SQLPARSER_STATUS_NO_MEMORY;
	sqlparser_error_set_message(out_error, status, "out of memory");
done:
	if (plan != NULL) {
		for (index = 0U; index < edits->count; index++) {
			if (plan[index].cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
				free(plan[index].compact.public_sql);
			} else {
				free(plan[index].public_sql);
				free(plan[index].parser_sql);
				free(plan[index].decoded);
			}
		}
	}
	free(plan);
	sqlparser_identifier_origin_map_destroy(origins);
	return status;
}

/* A whole-batch preparation may omit input snapshots only while every retained
 * owner stays immutable. Admission reads the real builtin owner first; its
 * request-local target checks need no additional registry lookup per item. */
int sqlparser_oracle_readonly_batch_begin(
	const sqlparser_handle_t *handle,
	sqlparser_oracle_readonly_batch_t *batch)
{
	sqlparser_oracle_state_t *state;
	sqlparser_dialect_multi_insert_t *multi;
	size_t statement_start, statement_end, values_position, start, end;

	if (batch == NULL) return 0;
	memset(batch, 0, sizeof(*batch));
	if (!sqlparser_oracle_multi_insert_commit_owner(handle) || handle->failed ||
	    handle->generation != 0UL || handle->control != NULL ||
	    handle->statement_count != 1U || handle->patch_batch_flags != 0U ||
	    handle->sql == NULL || handle->parser_sql == NULL ||
	    handle->sql == handle->parser_sql || handle->identifier_mutation_count != 0U ||
	    handle->surface_source_edits.items != NULL ||
	    handle->surface_source_edits.count != 0U ||
	    handle->surface_source_edits.capacity != 0U ||
	    !sqlparser_query_graph_is_current_readonly(handle) ||
	    !sqlparser_oracle_multi_insert_source_is_current(handle)) return 0;
	state = (sqlparser_oracle_state_t *)handle->dialect_state;
	if (state->multi_insert == NULL || state->bind_count != 0U || state->bind_occurrence_count != 0U ||
	    state->prepared_binds.count != 0U || state->prepared_binds.occurrence_count != 0U ||
	    state->national_literals.count != 0U || state->national_literals.fragment_start != 0U ||
	    (state->national_literals.fragment_literal_base != 0U &&
	     state->national_literals.fragment_literal_base != state->national_literals.literal_count) ||
	    state->dblink_count != 0U ||
	    state->next_dblink_id != 0U || state->minuses.count != 0U || state->minuses.except_count != 0U ||
	    state->minuses.fragment_start != 0U || state->minuses.fragment_except_base != 0U ||
	    state->returning_into.count != 0U) return 0;
	multi = state->multi_insert;
	if (multi->mode != SQLPARSER_DIALECT_MULTI_INSERT_ALL ||
	    !multi->oracle_generic_spans_equivalent || !multi->oracle_spans_complete ||
	    !multi->oracle_spans_identity || !multi->oracle_outer_identity ||
	    multi->oracle_spans == NULL || multi->oracle_span_count == 0U ||
	    multi->branches == NULL || multi->branch_count == 0U ||
	    multi->oracle_pending_count != 0U || multi->oracle_pending_disabled ||
	    ((multi->oracle_pending_ids == NULL) != (multi->oracle_pending_capacity == 0U)) ||
	    !sqlparser_oracle_multi_insert_initial_cell_span(handle, 0U, 0U,
		    &statement_start, &statement_end, &values_position, &start, &end)) return 0;
	batch->handle = handle;
	batch->owner = handle->dialect_ops;
	batch->state = handle->dialect_state;
	batch->multi = multi;
	batch->sql = handle->sql;
	batch->parser_sql = handle->parser_sql;
	batch->wire = handle->parse_tree.data;
	batch->sql_length = handle->sql_len;
	batch->parser_sql_length = handle->parser_sql_len;
	batch->wire_length = handle->parse_tree.len;
	batch->generation = handle->generation;
	batch->graph = handle->query_graph;
	batch->admitted = 1;
	return 1;
}

int sqlparser_oracle_readonly_batch_target(
	const sqlparser_oracle_readonly_batch_t *batch,
	size_t statement_index, size_t branch_index, size_t column_index)
{
	const sqlparser_dialect_multi_insert_t *multi;
	const sqlparser_dialect_multi_insert_branch_t *branch;
	const sqlparser_oracle_compact_value_t *cell;
	const sqlparser_oracle_cell_span_t *span;
	size_t id;

	if (batch == NULL || !batch->admitted || statement_index != 0U) return 0;
	multi = batch->multi;
	if (branch_index >= multi->branch_count) return 0;
	branch = &multi->branches[branch_index];
	if (branch->ordinal != branch_index ||
	    branch->cell_storage != SQLPARSER_ORACLE_CELL_STORAGE_COMPACT ||
	    branch->oracle_compact_cells == NULL || column_index >= branch->cell_count ||
	    column_index > SIZE_MAX - branch->oracle_span_base) return 0;
	cell = &branch->oracle_compact_cells[column_index];
	if (!cell->has_literal || cell->literal.kind != SQLPARSER_LITERAL_KIND_STRING ||
	    cell->literal.string_value == NULL) return 0;
	id = branch->oracle_span_base + column_index;
	if (id >= multi->oracle_span_count || id >= UINT32_MAX) return 0;
	span = &multi->oracle_spans[id];
	return (span->lexical_flags & (SQLPARSER_ORACLE_CELL_ORDINARY_STRING | SQLPARSER_ORACLE_CELL_IDENTITY)) ==
		(SQLPARSER_ORACLE_CELL_ORDINARY_STRING | SQLPARSER_ORACLE_CELL_IDENTITY) &&
		span->source_length > 0U && span->source_start < multi->oracle_source_start &&
		span->source_length <= multi->oracle_source_start - span->source_start;
}

void sqlparser_oracle_readonly_batch_note(
	sqlparser_oracle_readonly_batch_t *batch,
	size_t statement_index, size_t branch_index, size_t column_index,
	size_t source_start, size_t source_end)
{
	const sqlparser_oracle_cell_span_t *span;
	uint32_t *next;
	size_t id, capacity;

	if (batch == NULL || batch->disabled ||
	    !sqlparser_oracle_readonly_batch_target(batch, statement_index, branch_index, column_index)) return;
	id = batch->multi->branches[branch_index].oracle_span_base + column_index;
	span = &batch->multi->oracle_spans[id];
	if (source_start != span->source_start || source_end < source_start ||
	    source_end - source_start != span->source_length) return;
	if (batch->count == batch->capacity) {
		capacity = batch->capacity == 0U ? 16U : batch->capacity * 2U;
		if (capacity < batch->capacity || capacity > SIZE_MAX / sizeof(*next)) goto disable;
		next = (uint32_t *)realloc(batch->ids, capacity * sizeof(*next));
		if (next == NULL) goto disable;
		batch->ids = next;
		batch->capacity = capacity;
	}
	batch->ids[batch->count++] = (uint32_t)id;
	return;
disable:
	/* Optional proof allocation never creates a new public failure. The exact
	 * original commit will instead attempt its complete two-pass certificate. */
	free(batch->ids);
	batch->ids = NULL;
	batch->count = batch->capacity = 0U;
	batch->disabled = 1;
}

sqlparser_status_t sqlparser_oracle_readonly_batch_commit(
	sqlparser_handle_t *handle,
	sqlparser_oracle_readonly_batch_t *batch,
	const sqlparser_surface_source_edits_t *edits,
	char **owned_sql, int *out_handled,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_readonly_batch_t current;
	sqlparser_dialect_multi_insert_t *multi;
	uint32_t *old_ids, *scratch_ids;
	size_t old_count, old_capacity;
	int old_disabled;
	sqlparser_status_t status;

	*out_handled = 0;
	/* Revalidate the complete captured owner tuple before the only temporary
	 * owner write. All caller-payload reads have already ended at this point. */
	if (batch == NULL || !batch->admitted || batch->handle != handle ||
	    !sqlparser_oracle_readonly_batch_begin(handle, &current) ||
	    current.owner != batch->owner || current.state != batch->state ||
	    current.multi != batch->multi || current.sql != batch->sql ||
	    current.parser_sql != batch->parser_sql || current.wire != batch->wire ||
	    current.sql_length != batch->sql_length ||
	    current.parser_sql_length != batch->parser_sql_length ||
	    current.wire_length != batch->wire_length ||
	    current.generation != batch->generation || current.graph != batch->graph)
		return SQLPARSER_STATUS_OK;
	multi = batch->multi;
	old_ids = multi->oracle_pending_ids;
	old_count = multi->oracle_pending_count;
	old_capacity = multi->oracle_pending_capacity;
	old_disabled = multi->oracle_pending_disabled;
	multi->oracle_pending_ids = batch->ids;
	multi->oracle_pending_count = batch->count;
	multi->oracle_pending_capacity = batch->capacity;
	multi->oracle_pending_disabled = batch->disabled;
	batch->ids = NULL;
	batch->count = batch->capacity = 0U;
	batch->disabled = 0;
	batch->admitted = 0;
	status = sqlparser_oracle_try_commit_multi_insert_strings(
		handle, edits, owned_sql, out_handled, out_error);
	if (status == SQLPARSER_STATUS_OK && *out_handled) {
		/* Commit keeps the new pending allocation but clears its count/disabled
		 * during invalidation. The detached old allocation is no longer owned. */
		free(old_ids);
		return status;
	}
	/* Both certificates may already have sorted/deduplicated scratch. A MISS
	 * (including typed backslash/control strings) or ERROR must restore all
	 * four fields; the original graph/AST/source owners are still untouched. */
	scratch_ids = multi->oracle_pending_ids;
	multi->oracle_pending_ids = old_ids;
	multi->oracle_pending_count = old_count;
	multi->oracle_pending_capacity = old_capacity;
	multi->oracle_pending_disabled = old_disabled;
	free(scratch_ids);
	return status;
}

void sqlparser_oracle_readonly_batch_release(sqlparser_oracle_readonly_batch_t *batch)
{
	if (batch == NULL) return;
	free(batch->ids);
	memset(batch, 0, sizeof(*batch));
}

static sqlparser_status_t sqlparser_oracle_preprocess_internal_with_compact(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	int allow_plain_returning,
	int allow_compact,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_state_t *state;
	char *rewritten_sql;
	const char *preprocess_input;
	sqlparser_status_t status;

	(void)limits;

	if (out_parser_sql == NULL || out_state == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"dialect preprocess output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_parser_sql = NULL;
	*out_state = NULL;

	if (input_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	state = NULL;
	status = sqlparser_oracle_state_new(&state, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	rewritten_sql = NULL;
	status = sqlparser_oracle_rewrite_alter_session_switches(input_sql, &rewritten_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_state_destroy(state);
		return status;
	}
	preprocess_input = rewritten_sql != NULL ? rewritten_sql : input_sql;
	status = sqlparser_dialect_returning_into_validate(
		SQLPARSER_DIALECT_ORACLE,
		preprocess_input,
		0,
		allow_plain_returning,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(rewritten_sql);
		sqlparser_oracle_state_destroy(state);
		return status;
	}

	if (sqlparser_oracle_is_multi_insert_start(preprocess_input, NULL, allow_plain_returning)) {
		status = sqlparser_oracle_parse_multi_insert_with_compact(
			preprocess_input, state, out_parser_sql, allow_plain_returning, allow_compact, out_error);
		if (status == SQLPARSER_STATUS_OK && state->multi_insert != NULL)
			state->multi_insert->oracle_outer_identity = rewritten_sql == NULL;
		free(rewritten_sql);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_state_destroy(state);
			return status;
		}
		*out_state = state;
		return SQLPARSER_STATUS_OK;
	}

	status = sqlparser_oracle_reject_unsupported(preprocess_input, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(rewritten_sql);
		sqlparser_oracle_state_destroy(state);
		return status;
	}

	status = sqlparser_oracle_preprocess_text(preprocess_input, state, out_parser_sql, out_error);
	free(rewritten_sql);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_state_destroy(state);
		return status;
	}

	*out_state = state;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_preprocess_internal(
	const char *input_sql, const sqlparser_limits_t *limits, char **out_parser_sql,
	void **out_state, int allow_plain_returning, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_internal_with_compact(
		input_sql, limits, out_parser_sql, out_state, allow_plain_returning, 0, out_error);
}

sqlparser_status_t sqlparser_oracle_preprocess_compact_initial(
	const char *input_sql, const sqlparser_limits_t *limits, char **out_parser_sql,
	void **out_state, sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_internal_with_compact(
		input_sql, limits, out_parser_sql, out_state, 0, 1, out_error);
}

sqlparser_status_t sqlparser_kingbase_oracle_preprocess_compact_initial(
	const char *input_sql, const sqlparser_limits_t *limits, char **out_parser_sql,
	void **out_state, sqlparser_error_t *out_error)
{
	/* Keep Kingbase plain RETURNING and nested-comment semantics. */
	return sqlparser_oracle_preprocess_internal_with_compact(
		input_sql, limits, out_parser_sql, out_state, 1, 1, out_error);
}

static sqlparser_status_t sqlparser_oracle_preprocess(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_internal(
		input_sql,
		limits,
		out_parser_sql,
		out_state,
		0,
		out_error);
}

static sqlparser_status_t sqlparser_kingbase_oracle_preprocess(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_internal(
		input_sql,
		limits,
		out_parser_sql,
		out_state,
		1,
		out_error);
}

/* Replay the exact origin writers against an already preprocessed source.
 * The caller must retain the matching original SQL, parser SQL and dialect
 * state. This function neither reparses nor changes that state. */
sqlparser_status_t sqlparser_oracle_replay_identifier_origins(
	const char *input_sql,
	const char *parser_sql,
	const void *dialect_state,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	const sqlparser_oracle_state_t *state = dialect_state;
	char *rewritten_sql;
	const char *preprocess_input;
	sqlparser_status_t status;

	rewritten_sql = NULL;
	status = sqlparser_oracle_rewrite_alter_session_switches(
		input_sql,
		&rewritten_sql,
		out_error);
	preprocess_input = rewritten_sql != NULL ? rewritten_sql : input_sql;
	if (status == SQLPARSER_STATUS_OK && rewritten_sql != NULL) {
		status = sqlparser_oracle_replay_statement_rewrites(
			input_sql,
			rewritten_sql,
			origins,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK && state->multi_insert != NULL) {
		status = sqlparser_oracle_replay_multi_insert(
			preprocess_input,
			parser_sql,
			state,
			origins,
			out_error);
	} else if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_replay_preprocess_text(
			preprocess_input,
			parser_sql,
			origins,
			out_error);
	}
	free(rewritten_sql);
	return status;
}

static sqlparser_status_t sqlparser_oracle_preprocess_identifier_origins_internal(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_identifier_origin_map_t *origins,
	int allow_plain_returning,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (out_parser_sql != NULL) {
		*out_parser_sql = NULL;
	}
	if (out_state != NULL) {
		*out_state = NULL;
	}
	if (input_sql == NULL || out_parser_sql == NULL ||
	    out_state == NULL || origins == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"Oracle identifier origin preprocess arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	status = sqlparser_oracle_preprocess_internal(
		input_sql,
		limits,
		out_parser_sql,
		out_state,
		allow_plain_returning,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_oracle_replay_identifier_origins(
		input_sql,
		*out_parser_sql,
		*out_state,
		origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(*out_parser_sql);
		*out_parser_sql = NULL;
		sqlparser_oracle_state_destroy(*out_state);
		*out_state = NULL;
	}
	return status;
}

sqlparser_status_t sqlparser_oracle_preprocess_identifier_origins(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_identifier_origins_internal(
		input_sql,
		limits,
		out_parser_sql,
		out_state,
		origins,
		0,
		out_error);
}

sqlparser_status_t sqlparser_kingbase_oracle_preprocess_identifier_origins(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	return sqlparser_oracle_preprocess_identifier_origins_internal(
		input_sql,
		limits,
		out_parser_sql,
		out_state,
		origins,
		1,
		out_error);
}

static sqlparser_status_t sqlparser_oracle_postprocess_deparse(
	const char *core_sql,
	const void *state,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	char *public_sql;
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"dialect deparse output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	*out_sql = NULL;
	if (core_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"core SQL must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	public_sql = NULL;
	status = sqlparser_oracle_postprocess_text(
		core_sql,
		(const sqlparser_oracle_state_t *)state,
		NULL,
		&public_sql,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	if (sqlparser_oracle_state_has_multi_insert(state)) {
		char *multi_sql;

		multi_sql = NULL;
		status = sqlparser_oracle_render_multi_insert(
			sqlparser_oracle_state_multi_insert(state),
			public_sql,
			&multi_sql,
			out_error);
		free(public_sql);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		public_sql = multi_sql;
	}

	status = sqlparser_oracle_rewrite_session_switches(&public_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(public_sql);
		return status;
	}
	status = sqlparser_oracle_restore_database_links(&public_sql, (const sqlparser_oracle_state_t *)state, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(public_sql);
		return status;
	}
	status = sqlparser_dialect_returning_into_postprocess(
		SQLPARSER_DIALECT_ORACLE,
		&public_sql,
		sqlparser_oracle_state_returning_into(state),
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(public_sql);
		return status;
	}
	status = sqlparser_dialect_rewrite_like_escape(&public_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(public_sql);
		return status;
	}
	*out_sql = public_sql;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_postprocess_fragment(
	const char *core_sql,
	const void *state,
	size_t statement_index,
	sqlparser_fragment_context_t fragment_context,
	ProtobufCMessage *const *roots,
	size_t root_count,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_national_literal_view_t literal_view;
	int project_literals;
	char *public_sql;
	sqlparser_status_t status;

	(void)statement_index;
	(void)fragment_context;
	if (out_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"dialect fragment output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (core_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"core SQL fragment must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	project_literals = state != NULL && roots != NULL && root_count > 0U &&
		((const sqlparser_oracle_state_t *)state)->national_literals.count > 0U;
	if (project_literals) {
		status = sqlparser_dialect_national_literals_project_fragment(
			&((const sqlparser_oracle_state_t *)state)->national_literals,
			roots, root_count, &literal_view, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
	}
	public_sql = NULL;
	status = sqlparser_oracle_postprocess_text(
		core_sql,
		(const sqlparser_oracle_state_t *)state,
		project_literals ? &literal_view : NULL,
		&public_sql,
		out_error);
	if (project_literals) {
		sqlparser_dialect_national_literal_view_release(&literal_view);
	}
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_oracle_restore_database_links(
		&public_sql,
		(const sqlparser_oracle_state_t *)state,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_dialect_rewrite_like_escape(&public_sql, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		free(public_sql);
		return status;
	}

	*out_sql = public_sql;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_preprocess_fragment(
	const char *input_sql,
	void *state,
	size_t statement_index,
	char **out_parser_sql,
	sqlparser_error_t *out_error)
{
	(void)statement_index;
	if (out_parser_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"dialect fragment output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_parser_sql = NULL;
	if (input_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"SQL fragment must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (state == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INTERNAL_ERROR,
			"Oracle dialect state is missing");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	sqlparser_dialect_national_literals_begin_fragment(
		&((sqlparser_oracle_state_t *)state)->national_literals);
	sqlparser_dialect_minuses_begin_fragment(
		&((sqlparser_oracle_state_t *)state)->minuses);

	return sqlparser_oracle_preprocess_text(
		input_sql,
		(sqlparser_oracle_state_t *)state,
		out_parser_sql,
		out_error);
}

sqlparser_status_t sqlparser_oracle_preprocess_fragment_identifier_origins(
	const char *input_sql,
	void *state,
	size_t statement_index,
	char **out_parser_sql,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (origins == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"identifier origin map must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_oracle_preprocess_fragment(
		input_sql,
		state,
		statement_index,
		out_parser_sql,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_replay_preprocess_text(
			input_sql,
			*out_parser_sql,
			origins,
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK && out_parser_sql != NULL) {
		free(*out_parser_sql);
		*out_parser_sql = NULL;
	}
	return status;
}

static sqlparser_status_t sqlparser_oracle_value_clone(
	const sqlparser_dialect_multi_insert_value_t *source,
	sqlparser_dialect_multi_insert_value_t *target,
	sqlparser_error_t *out_error)
{
	if (source == NULL || target == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "value clone arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(target, 0, sizeof(*target));
	*target = *source;
	target->public_sql = sqlparser_strdup(source->public_sql);
	target->parser_sql = sqlparser_strdup(source->parser_sql);
	target->literal_string_value = sqlparser_strdup(source->literal_string_value);
	target->literal_float_value = sqlparser_strdup(source->literal_float_value);
	if ((source->public_sql != NULL && target->public_sql == NULL) ||
	    (source->parser_sql != NULL && target->parser_sql == NULL) ||
	    (source->literal_string_value != NULL && target->literal_string_value == NULL) ||
	    (source->literal_float_value != NULL && target->literal_float_value == NULL)) {
		sqlparser_oracle_value_clear(target);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	if (target->literal.kind == SQLPARSER_LITERAL_KIND_STRING) {
		target->literal.string_value = target->literal_string_value;
	} else if (target->literal.kind == SQLPARSER_LITERAL_KIND_FLOAT) {
		target->literal.float_value = target->literal_float_value;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_compact_value_clone_legacy(
	const sqlparser_oracle_compact_value_t *source,
	sqlparser_dialect_multi_insert_value_t *target,
	sqlparser_error_t *out_error)
{
	if (source == NULL || target == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "value clone arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(target, 0, sizeof(*target));
	target->has_literal = source->has_literal;
	target->literal = source->literal;
	target->public_sql = sqlparser_strdup(source->public_sql);
	target->parser_sql = sqlparser_strdup(source->parser_sql);
	target->literal_string_value = sqlparser_strdup(source->literal.string_value);
	target->literal_float_value = sqlparser_strdup(source->literal.float_value);
	if ((source->public_sql != NULL && target->public_sql == NULL) ||
	    (source->parser_sql != NULL && target->parser_sql == NULL) ||
	    (source->literal.string_value != NULL && target->literal_string_value == NULL) ||
	    (source->literal.float_value != NULL && target->literal_float_value == NULL)) {
		sqlparser_oracle_value_clear(target);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	target->literal.string_value = target->literal_string_value;
	target->literal.float_value = target->literal_float_value;
	return SQLPARSER_STATUS_OK;
}

/* Prepare independent legacy owners without changing the compact branch. */
static sqlparser_status_t sqlparser_oracle_compact_branch_prepare_legacy(
	const sqlparser_dialect_multi_insert_branch_t *branch,
	sqlparser_dialect_multi_insert_value_t **out_cells,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_value_t *cells;
	size_t index;
	sqlparser_status_t status;

	*out_cells = NULL;
	if (branch->cell_count == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	if (branch->cell_count > SIZE_MAX / sizeof(*cells)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	cells = (sqlparser_dialect_multi_insert_value_t *)calloc(branch->cell_count, sizeof(*cells));
	if (cells == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	for (index = 0U; index < branch->cell_count; index++) {
		status = sqlparser_oracle_compact_value_clone_legacy(
			&branch->oracle_compact_cells[index], &cells[index], out_error);
		if (status != SQLPARSER_STATUS_OK) {
			while (index > 0U) {
				index--;
				sqlparser_oracle_value_clear(&cells[index]);
			}
			free(cells);
			return status;
		}
	}
	*out_cells = cells;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_multi_insert_clone(
	const sqlparser_dialect_multi_insert_t *source,
	sqlparser_dialect_multi_insert_t **out_clone,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_multi_insert_t *clone;
	size_t branch_index;

	if (out_clone == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "multi insert clone output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_clone = NULL;
	if (source == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	clone = (sqlparser_dialect_multi_insert_t *)calloc(1U, sizeof(*clone));
	if (clone == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	clone->mode = source->mode;
	/* Graph header classification is deliberately fresh-parse-only. */
	clone->source_public_sql = sqlparser_strdup(source->source_public_sql);
	clone->source_parser_sql = sqlparser_strdup(source->source_parser_sql);
	if ((source->source_public_sql != NULL && clone->source_public_sql == NULL) ||
	    (source->source_parser_sql != NULL && clone->source_parser_sql == NULL)) {
		sqlparser_oracle_multi_insert_destroy(clone);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	if (source->branch_count > 0U) {
		if (source->branch_count > SIZE_MAX / sizeof(*clone->branches)) {
			sqlparser_oracle_multi_insert_destroy(clone);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "too many INSERT branches");
			return SQLPARSER_STATUS_RESOURCE_LIMIT;
		}
		clone->branches = (sqlparser_dialect_multi_insert_branch_t *)calloc(source->branch_count, sizeof(*clone->branches));
		if (clone->branches == NULL) {
			sqlparser_oracle_multi_insert_destroy(clone);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		clone->branch_count = source->branch_count;
		clone->branch_capacity = source->branch_count;
	}
	for (branch_index = 0U; branch_index < source->branch_count; branch_index++) {
		const sqlparser_dialect_multi_insert_branch_t *src_branch;
		sqlparser_dialect_multi_insert_branch_t *dst_branch;
		size_t index;

		src_branch = &source->branches[branch_index];
		dst_branch = &clone->branches[branch_index];
		dst_branch->ordinal = src_branch->ordinal;
		dst_branch->oracle_span_base = src_branch->oracle_span_base;
		dst_branch->oracle_values_position = src_branch->oracle_values_position;
		dst_branch->relation.database_name = sqlparser_strdup(src_branch->relation.database_name);
		dst_branch->relation.schema_name = sqlparser_strdup(src_branch->relation.schema_name);
		dst_branch->relation.table_name = sqlparser_strdup(src_branch->relation.table_name);
		dst_branch->relation.link_name = sqlparser_strdup(src_branch->relation.link_name);
		dst_branch->relation.link_sql = sqlparser_strdup(src_branch->relation.link_sql);
		dst_branch->relation.sql = sqlparser_strdup(src_branch->relation.sql);
		if ((src_branch->relation.database_name != NULL && dst_branch->relation.database_name == NULL) ||
		    (src_branch->relation.schema_name != NULL && dst_branch->relation.schema_name == NULL) ||
		    (src_branch->relation.table_name != NULL && dst_branch->relation.table_name == NULL) ||
		    (src_branch->relation.link_name != NULL && dst_branch->relation.link_name == NULL) ||
		    (src_branch->relation.link_sql != NULL && dst_branch->relation.link_sql == NULL) ||
		    (src_branch->relation.sql != NULL && dst_branch->relation.sql == NULL)) {
			sqlparser_oracle_multi_insert_destroy(clone);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		if (src_branch->column_count > 0U) {
			dst_branch->columns = (sqlparser_dialect_multi_insert_column_t *)calloc(src_branch->column_count, sizeof(*dst_branch->columns));
			if (dst_branch->columns == NULL) {
				sqlparser_oracle_multi_insert_destroy(clone);
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
				return SQLPARSER_STATUS_NO_MEMORY;
			}
			dst_branch->column_count = src_branch->column_count;
			for (index = 0U; index < src_branch->column_count; index++) {
				dst_branch->columns[index].name = sqlparser_strdup(src_branch->columns[index].name);
				dst_branch->columns[index].sql = sqlparser_strdup(src_branch->columns[index].sql);
				if ((src_branch->columns[index].name != NULL && dst_branch->columns[index].name == NULL) ||
				    (src_branch->columns[index].sql != NULL && dst_branch->columns[index].sql == NULL)) {
					sqlparser_oracle_multi_insert_destroy(clone);
					sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
					return SQLPARSER_STATUS_NO_MEMORY;
				}
			}
		}
		if (src_branch->cell_count > 0U) {
			dst_branch->cells = (sqlparser_dialect_multi_insert_value_t *)calloc(src_branch->cell_count, sizeof(*dst_branch->cells));
			if (dst_branch->cells == NULL) {
				sqlparser_oracle_multi_insert_destroy(clone);
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
				return SQLPARSER_STATUS_NO_MEMORY;
			}
			dst_branch->cell_count = src_branch->cell_count;
			for (index = 0U; index < src_branch->cell_count; index++) {
				sqlparser_status_t status;

				if (src_branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
					status = sqlparser_oracle_compact_value_clone_legacy(
						&src_branch->oracle_compact_cells[index], &dst_branch->cells[index], out_error);
				} else {
					status = sqlparser_oracle_value_clone(
						&src_branch->cells[index], &dst_branch->cells[index], out_error);
				}
				if (status != SQLPARSER_STATUS_OK) {
					sqlparser_oracle_multi_insert_destroy(clone);
					return status;
				}
			}
		}
		dst_branch->has_condition = src_branch->has_condition;
		dst_branch->is_else = src_branch->is_else;
		dst_branch->condition_group_id = src_branch->condition_group_id;
		dst_branch->condition_public_sql = sqlparser_strdup(src_branch->condition_public_sql);
		dst_branch->condition_parser_sql = sqlparser_strdup(src_branch->condition_parser_sql);
		if ((src_branch->condition_public_sql != NULL && dst_branch->condition_public_sql == NULL) ||
		    (src_branch->condition_parser_sql != NULL && dst_branch->condition_parser_sql == NULL)) {
			sqlparser_oracle_multi_insert_destroy(clone);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
	}
	/* Proof arrays are optional and contain only offsets/flags. Never copy
	 * transient planned IDs or the source handle's pointer certificate. */
	if (source->oracle_spans_complete && source->oracle_source_provenance.sql != NULL &&
	    source->oracle_span_count <= UINT32_MAX &&
	    source->oracle_span_count <= SIZE_MAX / sizeof(*clone->oracle_spans)) {
		clone->oracle_spans = (sqlparser_oracle_cell_span_t *)malloc(
			source->oracle_span_count * sizeof(*clone->oracle_spans));
		if (clone->oracle_spans != NULL) {
			memcpy(clone->oracle_spans, source->oracle_spans,
				source->oracle_span_count * sizeof(*clone->oracle_spans));
			clone->oracle_span_count = clone->oracle_span_capacity = source->oracle_span_count;
			clone->oracle_spans_complete = 1;
			clone->oracle_spans_identity = source->oracle_spans_identity;
			clone->oracle_outer_identity = source->oracle_outer_identity;
			clone->oracle_generic_spans_equivalent = source->oracle_generic_spans_equivalent;
			clone->oracle_source_start = source->oracle_source_start;
			clone->oracle_source_length = source->oracle_source_length;
		}
	}
	*out_clone = clone;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_oracle_bind_key_is_digits(const char *key)
{
	size_t index;

	if (key == NULL || key[0] == '\0') {
		return 0;
	}
	for (index = 0U; key[index] != '\0'; index++) {
		if (!isdigit((unsigned char)key[index])) {
			return 0;
		}
	}
	return 1;
}

static int sqlparser_oracle_bind_key_is_identifier(const char *key)
{
	size_t index;

	if (key == NULL || key[0] == '\0') {
		return 0;
	}
	if (!sqlparser_oracle_is_ident_start((unsigned char)key[0])) {
		return 0;
	}
	for (index = 1U; key[index] != '\0'; index++) {
		if (!sqlparser_oracle_is_ident_char((unsigned char)key[index])) {
			return 0;
		}
	}
	return 1;
}

sqlparser_status_t sqlparser_oracle_render_bind_value(
	const sqlparser_bind_value_t *bind,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	char buffer[SQLPARSER_BIND_SQL_CAPACITY];

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "bind SQL output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (bind == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "bind must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (bind->kind == SQLPARSER_BIND_KIND_POSITIONAL) {
		if (bind->key == NULL || bind->key[0] == '\0') {
			*out_sql = sqlparser_strdup("?");
		} else {
			if (!sqlparser_oracle_bind_key_is_digits(bind->key)) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "positional bind key must be numeric");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			if (snprintf(buffer, sizeof(buffer), ":%s", bind->key) >= (int)sizeof(buffer)) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "bind SQL is too long");
				return SQLPARSER_STATUS_RESOURCE_LIMIT;
			}
			*out_sql = sqlparser_strdup(buffer);
		}
	} else if (bind->kind == SQLPARSER_BIND_KIND_NAMED) {
		if (!sqlparser_oracle_bind_key_is_identifier(bind->key)) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "named bind key is invalid");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		if (snprintf(buffer, sizeof(buffer), ":%s", bind->key) >= (int)sizeof(buffer)) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "bind SQL is too long");
			return SQLPARSER_STATUS_RESOURCE_LIMIT;
		}
		*out_sql = sqlparser_strdup(buffer);
	} else {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "bind kind must be positional or named");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

sqlparser_status_t sqlparser_oracle_render_literal_value(
	const sqlparser_literal_value_t *value,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	char buffer[64];
	const char *text;
	size_t index;
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "literal SQL output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (value == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "literal must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (value->kind == SQLPARSER_LITERAL_KIND_NULL) {
		*out_sql = sqlparser_strdup("NULL");
	} else if (value->kind == SQLPARSER_LITERAL_KIND_INTEGER) {
		(void)snprintf(buffer, sizeof(buffer), "%lld", value->integer_value);
		*out_sql = sqlparser_strdup(buffer);
	} else if (value->kind == SQLPARSER_LITERAL_KIND_FLOAT) {
		if (value->float_value == NULL || value->float_value[0] == '\0') {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "float literal value must not be empty");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		*out_sql = sqlparser_strdup(value->float_value);
	} else if (value->kind == SQLPARSER_LITERAL_KIND_BOOLEAN) {
		*out_sql = sqlparser_strdup(value->boolean_value ? "TRUE" : "FALSE");
	} else if (value->kind == SQLPARSER_LITERAL_KIND_STRING) {
		text = value->string_value != NULL ? value->string_value : "";
		memset(&out, 0, sizeof(out));
		status = sqlparser_oracle_buffer_append_char(&out, '\'', out_error);
		for (index = 0U; status == SQLPARSER_STATUS_OK && text[index] != '\0'; index++) {
			if (text[index] == '\'') {
				status = sqlparser_oracle_buffer_append_cstr(&out, "''", out_error);
			} else {
				status = sqlparser_oracle_buffer_append_char(&out, text[index], out_error);
			}
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_append_char(&out, '\'', out_error);
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_finish(&out, out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return status;
		}
		*out_sql = sqlparser_oracle_buffer_take(&out);
	} else {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "literal kind is not supported");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

sqlparser_status_t sqlparser_oracle_multi_insert_set_cell_sql_in_place(
	sqlparser_handle_t *handle,
	size_t statement_index,
	size_t branch_index,
	size_t column_index,
	const char *sql_text,
	sqlparser_error_t *out_error)
{
	sqlparser_handle_t *replacement;
	sqlparser_oracle_state_t *state;
	sqlparser_dialect_multi_insert_t *multi;
	sqlparser_dialect_multi_insert_branch_t *branch;
	sqlparser_dialect_multi_insert_value_t *legacy_cells;
	sqlparser_oracle_compact_value_t *retired_cells;
	size_t retired_cell_count;
	sqlparser_parse_options_t options;
	char *public_sql;
	sqlparser_status_t status;

	if (handle == NULL || sql_text == NULL || sql_text[0] == '\0') {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "multi insert cell replacement arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (statement_index != 0U || !sqlparser_oracle_state_has_multi_insert(handle->dialect_state)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "selector is not an Oracle multi-table INSERT cell");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	replacement = NULL;
	public_sql = NULL;
	legacy_cells = NULL;
	retired_cells = NULL;
	retired_cell_count = 0U;
	state = (sqlparser_oracle_state_t *)handle->dialect_state;
	multi = state != NULL ? state->multi_insert : NULL;
	if (multi == NULL || branch_index >= multi->branch_count) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "branch index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	branch = &multi->branches[branch_index];
	if (column_index >= branch->cell_count) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "cell index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if ((handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_ACTIVE) != 0U) {
		sqlparser_dialect_multi_insert_value_t value;

		memset(&value, 0, sizeof(value));
		status = sqlparser_oracle_parse_value_item(
			sql_text, 0U, strlen(sql_text), state, &value, NULL, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
			status = sqlparser_oracle_compact_branch_prepare_legacy(branch, &legacy_cells, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_oracle_value_clear(&value);
				return status;
			}
			/* Derived literals may borrow the compact blocks being retired. */
			sqlparser_handle_clear_query_graph(handle);
			retired_cells = branch->oracle_compact_cells;
			retired_cell_count = branch->cell_count;
			branch->cells = legacy_cells;
			branch->oracle_compact_cells = NULL;
			branch->cell_storage = SQLPARSER_ORACLE_CELL_STORAGE_LEGACY;
		}
		sqlparser_oracle_value_clear(&branch->cells[column_index]);
		branch->cells[column_index] = value;
		if (retired_cells != NULL) {
			sqlparser_oracle_compact_values_clear(retired_cells, retired_cell_count);
		}
		handle->generation++;
		handle->patch_batch_flags |= SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY;
		handle->surface_source_complete = 0;
		sqlparser_handle_invalidate_derived(handle);
		return SQLPARSER_STATUS_OK;
	}
	if (branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
		status = sqlparser_oracle_compact_branch_prepare_legacy(branch, &legacy_cells, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		retired_cells = branch->oracle_compact_cells;
		retired_cell_count = branch->cell_count;
		branch->cells = legacy_cells;
		branch->oracle_compact_cells = NULL;
		branch->cell_storage = SQLPARSER_ORACLE_CELL_STORAGE_LEGACY;
	}
	free(branch->cells[column_index].public_sql);
	branch->cells[column_index].public_sql = sqlparser_strdup(sql_text);
	/* Consume compact- or graph-owned input before clearing either owner.
	 * No graph read occurs while the prepared legacy representation is live. */
	if (retired_cells != NULL) {
		sqlparser_handle_clear_query_graph(handle);
		sqlparser_oracle_compact_values_clear(retired_cells, retired_cell_count);
	}
	if (branch->cells[column_index].public_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	handle->generation++;
	sqlparser_handle_invalidate_derived(handle);
	status = sqlparser_deparse(handle, &public_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if ((handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_IN_PLACE) != 0U) {
		status = sqlparser_handle_reparse_destructive(handle, &public_sql, out_error);
		free(public_sql);
		return status;
	}
	sqlparser_parse_options_default(&options);
	options.dialect = handle->dialect;
	options.limits = handle->limits;
	status = sqlparser_oracle_parse_legacy_replacement(public_sql, &options, &replacement, out_error);
	free(public_sql);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	replacement->generation = handle->generation;
	sqlparser_handle_replace_contents(handle, replacement);
	sqlparser_handle_destroy(replacement);
	return SQLPARSER_STATUS_OK;
}

sqlparser_status_t sqlparser_oracle_multi_insert_cell_sql(
	const sqlparser_handle_t *handle,
	size_t statement_index,
	size_t branch_index,
	size_t column_index,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	const sqlparser_oracle_state_t *state;
	const sqlparser_dialect_multi_insert_t *multi;
	const sqlparser_dialect_multi_insert_branch_t *branch;

	sqlparser_error_clear(out_error);
	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (handle == NULL || statement_index != 0U || !sqlparser_oracle_state_has_multi_insert(handle->dialect_state)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "selector is not an Oracle multi-table INSERT cell");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	state = (const sqlparser_oracle_state_t *)handle->dialect_state;
	multi = state != NULL ? state->multi_insert : NULL;
	if (multi == NULL || branch_index >= multi->branch_count) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "branch index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	branch = &multi->branches[branch_index];
	if (column_index >= branch->cell_count) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "cell index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = sqlparser_strdup(sqlparser_oracle_cell_public_sql(branch, column_index));
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

sqlparser_status_t sqlparser_oracle_multi_insert_condition_sql(
	const sqlparser_handle_t *handle,
	size_t statement_index,
	size_t branch_index,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	const sqlparser_oracle_state_t *state;
	const sqlparser_dialect_multi_insert_t *multi;
	const sqlparser_dialect_multi_insert_branch_t *branch;

	sqlparser_error_clear(out_error);
	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_sql must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (handle == NULL || statement_index != 0U || !sqlparser_oracle_state_has_multi_insert(handle->dialect_state)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "selector is not an Oracle multi-table INSERT condition");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	state = (const sqlparser_oracle_state_t *)handle->dialect_state;
	multi = state != NULL ? state->multi_insert : NULL;
	if (multi == NULL || branch_index >= multi->branch_count) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "branch index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	branch = &multi->branches[branch_index];
	if (!branch->has_condition || branch->condition_public_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "branch has no condition");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = sqlparser_strdup(branch->condition_public_sql);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

/* Copy a block-owned header into independent legacy fields, leaving the
 * insertion slot empty. Does not retire the source or touch its graph. */
static sqlparser_status_t sqlparser_oracle_header_prepare_legacy_insert(
	const sqlparser_dialect_multi_insert_branch_t *branch,
	size_t insert_index,
	sqlparser_dialect_multi_insert_relation_t *relation,
	sqlparser_dialect_multi_insert_column_t *columns,
	sqlparser_error_t *out_error)
{
	const char *source[6];
	char **target[6];
	size_t index;

	source[0] = branch->relation.database_name; target[0] = &relation->database_name;
	source[1] = branch->relation.schema_name; target[1] = &relation->schema_name;
	source[2] = branch->relation.table_name; target[2] = &relation->table_name;
	source[3] = branch->relation.link_name; target[3] = &relation->link_name;
	source[4] = branch->relation.link_sql; target[4] = &relation->link_sql;
	source[5] = branch->relation.sql; target[5] = &relation->sql;
	for (index = 0U; index < 6U; index++) {
		*target[index] = sqlparser_strdup(source[index]);
		if (source[index] != NULL && *target[index] == NULL) goto no_memory;
	}
	for (index = 0U; index < branch->column_count; index++) {
		size_t slot = index < insert_index ? index : index + 1U;
		columns[slot].name = sqlparser_strdup(branch->columns[index].name);
		columns[slot].sql = sqlparser_strdup(branch->columns[index].sql);
		if ((branch->columns[index].name != NULL && columns[slot].name == NULL) ||
		    (branch->columns[index].sql != NULL && columns[slot].sql == NULL)) goto no_memory;
	}
	return SQLPARSER_STATUS_OK;

no_memory:
	sqlparser_oracle_relation_clear(relation);
	for (index = 0U; index <= branch->column_count; index++)
		sqlparser_oracle_column_clear(&columns[index]);
	sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
	return SQLPARSER_STATUS_NO_MEMORY;
}

sqlparser_status_t sqlparser_oracle_multi_insert_insert_column_sql(
	sqlparser_handle_t *handle,
	size_t statement_index,
	size_t branch_index,
	size_t column_index,
	const char *column_sql,
	const char *cell_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_handle_t *candidate;
	sqlparser_handle_t *replacement;
	sqlparser_oracle_state_t *state;
	sqlparser_dialect_multi_insert_t *multi;
	sqlparser_dialect_multi_insert_branch_t *branch;
	sqlparser_dialect_multi_insert_column_t new_column;
	sqlparser_dialect_multi_insert_relation_t next_relation;
	char *retired_header;
	sqlparser_dialect_multi_insert_value_t new_cell;
	sqlparser_dialect_multi_insert_column_t *next_columns;
	sqlparser_dialect_multi_insert_value_t *next_cells;
	sqlparser_oracle_compact_value_t *retired_cells;
	size_t retired_cell_count;
	sqlparser_parse_options_t options;
	char *public_sql;
	size_t column_insert_index;
	size_t cell_insert_index = 0U;
	size_t index;
	sqlparser_status_t status;
	int has_cell;

	sqlparser_error_clear(out_error);
	has_cell = cell_sql != NULL;
	if (handle == NULL || column_sql == NULL || column_sql[0] == '\0' ||
	    (has_cell && cell_sql[0] == '\0')) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "multi insert column insertion arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (statement_index != 0U || !sqlparser_oracle_state_has_multi_insert(handle->dialect_state)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "selector is not an Oracle multi-table INSERT branch");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	memset(&new_column, 0, sizeof(new_column));
	memset(&next_relation, 0, sizeof(next_relation));
	retired_header = NULL;
	memset(&new_cell, 0, sizeof(new_cell));
	candidate = NULL;
	replacement = NULL;
	next_columns = NULL;
	next_cells = NULL;
	retired_cells = NULL;
	retired_cell_count = 0U;
	public_sql = NULL;

	if ((handle->patch_batch_flags & (SQLPARSER_PATCH_BATCH_ACTIVE | SQLPARSER_PATCH_BATCH_IN_PLACE)) != 0U) {
		candidate = handle;
	} else {
		status = sqlparser_handle_clone(handle, &candidate, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
	}
	state = (sqlparser_oracle_state_t *)candidate->dialect_state;
	multi = state != NULL ? state->multi_insert : NULL;
	if (multi == NULL || branch_index >= multi->branch_count) {
		if (candidate != handle) {
			sqlparser_handle_destroy(candidate);
		}
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "branch index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	branch = &multi->branches[branch_index];
	if (branch->column_count == SIZE_MAX ||
	    (has_cell && branch->cell_count == SIZE_MAX)) {
		if (candidate != handle) {
			sqlparser_handle_destroy(candidate);
		}
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "multi insert branch is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}

	status = sqlparser_oracle_trimmed_slice_dup(column_sql, 0U, strlen(column_sql), &new_column.sql, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_identifier_from_sql(
			column_sql,
			0U,
			strlen(column_sql),
			&new_column.name,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK && has_cell) {
		status = sqlparser_oracle_parse_value_item(
			cell_sql,
			0U,
			strlen(cell_sql),
			state,
			&new_cell,
			NULL,
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_column_clear(&new_column);
		sqlparser_oracle_value_clear(&new_cell);
		if (candidate != handle) {
			sqlparser_handle_destroy(candidate);
		}
		return status;
	}

	next_columns = (sqlparser_dialect_multi_insert_column_t *)calloc(branch->column_count + 1U, sizeof(*next_columns));
	if (has_cell) {
		next_cells = (sqlparser_dialect_multi_insert_value_t *)calloc(
			branch->cell_count + 1U, sizeof(*next_cells));
	}
	if (next_columns == NULL || (has_cell && next_cells == NULL)) {
		free(next_columns);
		free(next_cells);
		sqlparser_oracle_column_clear(&new_column);
		sqlparser_oracle_value_clear(&new_cell);
		if (candidate != handle) {
			sqlparser_handle_destroy(candidate);
		}
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}

	if (has_cell) {
		cell_insert_index = column_index > branch->cell_count ?
			branch->cell_count : column_index;
		if (branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
			/* Finish all fallible copies before moving any column/new-cell owner. */
			for (index = 0U; index < branch->cell_count; index++) {
				size_t target_index;

				target_index = index < cell_insert_index ? index : index + 1U;
				status = sqlparser_oracle_compact_value_clone_legacy(
					&branch->oracle_compact_cells[index], &next_cells[target_index], out_error);
				if (status != SQLPARSER_STATUS_OK) {
					size_t clear_index;

					for (clear_index = 0U; clear_index < index; clear_index++) {
						target_index = clear_index < cell_insert_index ? clear_index : clear_index + 1U;
						sqlparser_oracle_value_clear(&next_cells[target_index]);
					}
					free(next_cells);
					free(next_columns);
					sqlparser_oracle_column_clear(&new_column);
					sqlparser_oracle_value_clear(&new_cell);
					if (candidate != handle) {
						sqlparser_handle_destroy(candidate);
					}
					return status;
				}
			}
		} else {
			for (index = 0U; index < cell_insert_index; index++) {
				next_cells[index] = branch->cells[index];
			}
			for (index = cell_insert_index; index < branch->cell_count; index++) {
				next_cells[index + 1U] = branch->cells[index];
			}
		}
	}
	column_insert_index = column_index > branch->column_count ? branch->column_count : column_index;
	if (branch->oracle_header_text_block != NULL) {
		status = sqlparser_oracle_header_prepare_legacy_insert(
			branch, column_insert_index, &next_relation, next_columns, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			/* Only converted compact cells are independently owned here.
			 * Legacy next_cells still shallow-borrows the live source. */
			if (has_cell && branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
				for (index = 0U; index <= branch->cell_count; index++)
					sqlparser_oracle_value_clear(&next_cells[index]);
			}
			free(next_cells);
			free(next_columns);
			sqlparser_oracle_column_clear(&new_column);
			sqlparser_oracle_value_clear(&new_cell);
			if (candidate != handle) sqlparser_handle_destroy(candidate);
			return status;
		}
	} else {
		for (index = 0U; index < branch->column_count; index++) {
			size_t slot = index < column_insert_index ? index : index + 1U;
			next_columns[slot] = branch->columns[index];
		}
	}
	/* All borrowed inputs have been consumed and all fallible copies are
	 * complete. Retire graph borrows even for a name-only insertion. */
	if (branch->oracle_header_text_block != NULL ||
	    (has_cell && branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT))
		sqlparser_handle_clear_query_graph(candidate);
	next_columns[column_insert_index] = new_column;
	memset(&new_column, 0, sizeof(new_column));
	if (branch->oracle_header_text_block != NULL) {
		retired_header = branch->oracle_header_text_block;
		branch->relation = next_relation;
		branch->oracle_header_text_block = NULL;
	}
	if (has_cell) {
		next_cells[cell_insert_index] = new_cell;
		memset(&new_cell, 0, sizeof(new_cell));
		if (branch->cell_storage == SQLPARSER_ORACLE_CELL_STORAGE_COMPACT) {
			retired_cells = branch->oracle_compact_cells;
			retired_cell_count = branch->cell_count;
		}
	}
	free(branch->columns);
	branch->columns = next_columns;
	branch->column_count++;
	next_columns = NULL;
	if (has_cell) {
		free(branch->cells);
		branch->cells = next_cells;
		branch->oracle_compact_cells = NULL;
		branch->cell_storage = SQLPARSER_ORACLE_CELL_STORAGE_LEGACY;
		branch->cell_count++;
		next_cells = NULL;
	}
	if (retired_cells != NULL) {
		sqlparser_oracle_compact_values_clear(retired_cells, retired_cell_count);
	}
	free(retired_header);

	candidate->generation++;
	if (candidate == handle &&
	    (handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_ACTIVE) != 0U) {
		handle->patch_batch_flags |= SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY;
		handle->surface_source_complete = 0;
		sqlparser_handle_invalidate_derived(handle);
		return SQLPARSER_STATUS_OK;
	}
	if (candidate == handle) {
		sqlparser_handle_invalidate_derived(handle);
		status = sqlparser_deparse(handle, &public_sql, out_error);
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_handle_reparse_destructive(handle, &public_sql, out_error);
		}
		free(public_sql);
		return status;
	}
	status = sqlparser_deparse(candidate, &public_sql, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		sqlparser_parse_options_default(&options);
		options.dialect = handle->dialect;
		options.limits = handle->limits;
		status = sqlparser_oracle_parse_legacy_replacement(public_sql, &options, &replacement, out_error);
	}
	free(public_sql);
	sqlparser_handle_destroy(candidate);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	replacement->generation = handle->generation + 1UL;
	sqlparser_handle_replace_contents(handle, replacement);
	sqlparser_handle_destroy(replacement);
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_clone_state(
	const void *state,
	void **out_state,
	sqlparser_error_t *out_error)
{
	const sqlparser_oracle_state_t *source;
	sqlparser_oracle_state_t *clone;
	size_t index;
	sqlparser_status_t status;

	if (out_state == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"out_state must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_state = NULL;

	if (state == NULL) {
		return SQLPARSER_STATUS_OK;
	}

	source = (const sqlparser_oracle_state_t *)state;
	status = sqlparser_oracle_state_new(&clone, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	clone->bind_occurrence_count = source->bind_occurrence_count;
	clone->next_dblink_id = source->next_dblink_id;

	for (index = 0U; index < source->bind_count; index++) {
		size_t param_index;

		status = sqlparser_oracle_state_append_bind(
			clone,
			source->bind_names[index],
			strlen(source->bind_names[index]),
			&param_index,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_state_destroy(clone);
			return status;
		}
		(void)param_index;
	}

	status = sqlparser_dialect_national_literals_clone(
		&source->national_literals,
		&clone->national_literals,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_state_destroy(clone);
		return status;
	}
	status = sqlparser_dialect_minuses_clone(
		&source->minuses,
		&clone->minuses,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_state_destroy(clone);
		return status;
	}

	for (index = 0U; index < source->dblink_count; index++) {
		status = sqlparser_oracle_state_append_dblink_relation(
			clone,
			source->dblink_relations[index].parser_object_name,
			source->dblink_relations[index].public_object_name,
			source->dblink_relations[index].public_link_name,
			source->dblink_relations[index].public_object_sql,
			strlen(source->dblink_relations[index].public_object_sql),
			source->dblink_relations[index].public_link_sql,
			strlen(source->dblink_relations[index].public_link_sql),
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_state_destroy(clone);
			return status;
		}
	}

	status = sqlparser_oracle_multi_insert_clone(source->multi_insert, &clone->multi_insert, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_state_destroy(clone);
		return status;
	}
	status = sqlparser_dialect_returning_into_state_clone(
		&source->returning_into,
		&clone->returning_into,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_state_destroy(clone);
		return status;
	}

	*out_state = clone;
	return SQLPARSER_STATUS_OK;
}

static const char *sqlparser_oracle_relation_object_name(
	const void *state,
	const char *parser_object_name,
	const char **out_spelling)
{
	const sqlparser_oracle_dblink_relation_t *relation;

	if (out_spelling != NULL) {
		*out_spelling = NULL;
	}
	relation = sqlparser_oracle_state_find_dblink_relation(
		(const sqlparser_oracle_state_t *)state,
		parser_object_name);
	if (relation != NULL && out_spelling != NULL) {
		*out_spelling = relation->public_object_sql;
	}
	return relation != NULL ? relation->public_object_name : NULL;
}

static const char *sqlparser_oracle_relation_link_name(
	const void *state,
	const char *parser_object_name)
{
	const sqlparser_oracle_dblink_relation_t *relation;

	relation = sqlparser_oracle_state_find_dblink_relation(
		(const sqlparser_oracle_state_t *)state,
		parser_object_name);
	return relation != NULL ? relation->public_link_name : NULL;
}

static const char *sqlparser_oracle_relation_link_sql(
	const void *state,
	const char *parser_object_name)
{
	const sqlparser_oracle_dblink_relation_t *relation;

	relation = sqlparser_oracle_state_find_dblink_relation(
		(const sqlparser_oracle_state_t *)state,
		parser_object_name);
	return relation != NULL ? relation->public_link_sql : NULL;
}

static sqlparser_status_t sqlparser_oracle_postprocess_literal_fragment(
	const char *core_sql,
	const void *state,
	size_t statement_index,
	const PgQuery__AConst *literal_owner,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	const sqlparser_dialect_national_literal_t *literal;
	const sqlparser_oracle_state_t *oracle_state;
	size_t literal_end;
	sqlparser_oracle_buffer_t out;
	sqlparser_status_t status;

	(void)statement_index;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "dialect fragment output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (core_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "core SQL must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	oracle_state = (const sqlparser_oracle_state_t *)state;
	literal = oracle_state != NULL ?
		sqlparser_dialect_national_literals_find_owner(
			&oracle_state->national_literals, literal_owner) :
		NULL;
	literal_end = core_sql[0] == '\'' ? sqlparser_oracle_quoted_literal_end(core_sql, 0U) : 0U;
	if (literal_end > 0U &&
	    core_sql[literal_end] == '\0' &&
	    literal != NULL &&
	    sqlparser_oracle_national_literal_find(
		    oracle_state, literal->ordinal, core_sql, 0U, literal_end)) {
		memset(&out, 0, sizeof(out));
		status = sqlparser_oracle_buffer_append_char(
			&out, literal->surface_sql != NULL ? literal->surface_sql[0] : 'N', out_error);
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_append_cstr(&out, core_sql, out_error);
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_oracle_buffer_finish(&out, out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return status;
		}
		*out_sql = sqlparser_oracle_buffer_take(&out);
		return SQLPARSER_STATUS_OK;
	}

	*out_sql = sqlparser_strdup(core_sql);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static const PgQuery__VariableSetStmt *sqlparser_oracle_session_set_statement(
	const PgQuery__Node *statement)
{
	if (statement == NULL ||
	    statement->node_case != PG_QUERY__NODE__NODE_VARIABLE_SET_STMT ||
	    statement->variable_set_stmt == NULL ||
	    statement->variable_set_stmt->name == NULL) {
		return NULL;
	}
	return statement->variable_set_stmt;
}

static int sqlparser_oracle_session_name_has_prefix(
	const char *name,
	const char *prefix,
	const char **out_suffix)
{
	size_t prefix_length;

	if (name == NULL || prefix == NULL || out_suffix == NULL) {
		return 0;
	}
	prefix_length = strlen(prefix);
	if (strncmp(name, prefix, prefix_length) != 0 || name[prefix_length] == '\0') {
		return 0;
	}
	*out_suffix = name + prefix_length;
	return 1;
}

static sqlparser_status_t sqlparser_oracle_session_emit_ast_item(
	const PgQuery__VariableSetStmt *set_stmt,
	sqlparser_graph_session_action_t action,
	sqlparser_graph_session_target_kind_t target_kind,
	const char *name,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_session_value_t value;
	const char *text;
	size_t item_index;
	size_t index;

	if (emitter->set_action(emitter->context, action, out_error) != SQLPARSER_STATUS_OK ||
	    emitter->add_item(
		    emitter->context,
		    SQLPARSER_GRAPH_SESSION_SCOPE_SESSION,
		    target_kind,
		    name,
		    name != NULL ? strlen(name) : 0U,
		    &item_index,
		    out_error) != SQLPARSER_STATUS_OK) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	for (index = 0U; index < set_stmt->n_args; index++) {
		const char *value_name;

		value_name = target_kind == SQLPARSER_GRAPH_SESSION_TARGET_CONTAINER && index == 1U ?
			"service" : NULL;
		if (emitter->add_ast_value(
			    emitter->context,
			    item_index,
			    value_name,
			    set_stmt->args[index],
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
	}
	text = NULL;
	if (set_stmt->kind == PG_QUERY__VARIABLE_SET_KIND__VAR_SET_DEFAULT) {
		text = "DEFAULT";
	} else if (set_stmt->kind == PG_QUERY__VARIABLE_SET_KIND__VAR_SET_CURRENT) {
		text = "CURRENT";
	}
	if (set_stmt->n_args == 0U && text != NULL) {
		memset(&value, 0, sizeof(value));
		value.kind = SQLPARSER_GRAPH_SESSION_VALUE_KEYWORD;
		value.text = text;
		value.text_length = strlen(text);
		return emitter->add_value(
			emitter->context,
			item_index,
			&value,
			out_error);
	}
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_oracle_session_span_equal_word(
	const char *sql,
	size_t start,
	size_t end,
	const char *word)
{
	size_t index;
	size_t length;

	if (sql == NULL || word == NULL || end < start) {
		return 0;
	}
	length = strlen(word);
	if (end - start != length) {
		return 0;
	}
	for (index = 0U; index < length; index++) {
		if (tolower((unsigned char)sql[start + index]) !=
		    tolower((unsigned char)word[index])) {
			return 0;
		}
	}
	return 1;
}

static int sqlparser_oracle_session_span_is_keyword(
	const char *sql,
	size_t start,
	size_t end)
{
	static const char *const keywords[] = {
		"active", "all", "commit", "dbtimezone", "default", "deferred",
		"entry", "false", "immediate", "local", "none", "nothing",
		"rollback", "serializable", "true"
	};
	size_t index;

	for (index = 0U; index < sizeof(keywords) / sizeof(keywords[0]); index++) {
		if (sqlparser_oracle_session_span_equal_word(sql, start, end, keywords[index])) {
			return 1;
		}
	}
	return 0;
}

static int sqlparser_oracle_session_span_is_integer(
	const char *sql,
	size_t start,
	size_t end,
	long long *out_value)
{
	unsigned long long value;
	unsigned long long limit;
	unsigned int digit;
	int negative;

	if (sql == NULL || out_value == NULL || start >= end) {
		return 0;
	}
	negative = 0;
	if (sql[start] == '+' || sql[start] == '-') {
		negative = sql[start] == '-';
		start++;
		if (start == end) {
			return 0;
		}
	}
	value = 0U;
	limit = negative ? (unsigned long long)LLONG_MAX + 1U : (unsigned long long)LLONG_MAX;
	while (start < end) {
		if (!isdigit((unsigned char)sql[start])) {
			return 0;
		}
		digit = (unsigned int)(sql[start] - '0');
		if (value > (limit - digit) / 10U) {
			return 0;
		}
		value = value * 10U + digit;
		start++;
	}
	*out_value = negative ?
		(value == (unsigned long long)LLONG_MAX + 1U ? LLONG_MIN : -(long long)value) :
		(long long)value;
	return 1;
}

static char *sqlparser_oracle_session_decode_string(
	const char *sql,
	size_t start,
	size_t end,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_buffer_t out;
	size_t q_prefix_len;
	size_t pos;
	sqlparser_status_t status;

	if (sql == NULL || end <= start) {
		return NULL;
	}
	q_prefix_len = sqlparser_oracle_q_quote_prefix_len(sql + start);
	if (q_prefix_len > 0U &&
	    end - start >= q_prefix_len + 4U &&
	    sqlparser_oracle_skip_quoted_or_comment_span(sql, start) == end) {
		char *decoded;

		decoded = sqlparser_strndup(
			sql + start + q_prefix_len + 2U,
			end - start - q_prefix_len - 4U);
		if (decoded == NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_NO_MEMORY,
				"out of memory");
		}
		return decoded;
	}
	if (end - start < 2U ||
	    sql[start] != '\'' ||
	    sql[end - 1U] != '\'') {
		return NULL;
	}
	memset(&out, 0, sizeof(out));
	for (pos = start + 1U; pos < end - 1U; pos++) {
		if (sql[pos] == '\'' && pos + 1U < end - 1U && sql[pos + 1U] == '\'') {
			pos++;
		}
		status = sqlparser_oracle_buffer_append_char(&out, sql[pos], out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_oracle_buffer_release(&out);
			return NULL;
		}
	}
	status = sqlparser_oracle_buffer_finish(&out, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_oracle_buffer_release(&out);
		return NULL;
	}
	return sqlparser_oracle_buffer_take(&out);
}

static sqlparser_status_t sqlparser_oracle_session_emit_span_value(
	const char *sql,
	size_t start,
	size_t end,
	size_t item_index,
	const char *name,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_session_value_t value;
	char *decoded;
	long long integer_value;

	start = sqlparser_oracle_skip_space_bounded(sql, start, end);
	end = sqlparser_oracle_trim_right(sql, start, end);
	if (start >= end) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle session value is empty");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	memset(&value, 0, sizeof(value));
	value.name = name;
	value.name_length = name != NULL ? strlen(name) : 0U;
	decoded = sqlparser_oracle_session_decode_string(sql, start, end, out_error);
	if (decoded != NULL) {
		value.kind = SQLPARSER_GRAPH_SESSION_VALUE_LITERAL;
		value.literal.kind = SQLPARSER_LITERAL_KIND_STRING;
		value.literal.string_type = sqlparser_dialect_string_type(sql + start, end - start);
		value.literal.string_value = decoded;
		if (emitter->add_value(
			    emitter->context,
			    item_index,
			    &value,
			    out_error) != SQLPARSER_STATUS_OK) {
			free(decoded);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		free(decoded);
		return SQLPARSER_STATUS_OK;
	}
	if (out_error != NULL &&
	    (out_error->code == SQLPARSER_STATUS_NO_MEMORY ||
	     out_error->code == SQLPARSER_STATUS_RESOURCE_LIMIT)) {
		return out_error->code;
	}
	sqlparser_error_clear(out_error);
	if (sqlparser_oracle_session_span_is_integer(sql, start, end, &integer_value)) {
		value.kind = SQLPARSER_GRAPH_SESSION_VALUE_LITERAL;
		value.literal.kind = SQLPARSER_LITERAL_KIND_INTEGER;
		value.literal.integer_value = integer_value;
	} else {
		value.kind = sqlparser_oracle_session_span_is_keyword(sql, start, end) ?
			SQLPARSER_GRAPH_SESSION_VALUE_KEYWORD :
			(sqlparser_oracle_identifier_token_end_bounded(sql, start, end) == end ?
				SQLPARSER_GRAPH_SESSION_VALUE_IDENTIFIER :
				SQLPARSER_GRAPH_SESSION_VALUE_EXPRESSION);
		value.text = sql + start;
		value.text_length = end - start;
	}
	return emitter->add_value(
		emitter->context,
		item_index,
		&value,
		out_error);
}

static sqlparser_status_t sqlparser_oracle_session_add_raw_item(
	const char *sql,
	size_t name_start,
	size_t name_end,
	sqlparser_graph_session_target_kind_t target_kind,
	const sqlparser_dialect_session_emitter_t *emitter,
	size_t *out_item_index,
	sqlparser_error_t *out_error)
{
	name_start = sqlparser_oracle_skip_space_bounded(sql, name_start, name_end);
	name_end = sqlparser_oracle_trim_right(sql, name_start, name_end);
	return emitter->add_item(
		emitter->context,
		SQLPARSER_GRAPH_SESSION_SCOPE_SESSION,
		target_kind,
		name_start < name_end ? sql + name_start : NULL,
		name_start < name_end ? name_end - name_start : 0U,
		out_item_index,
		out_error);
}

static sqlparser_status_t sqlparser_oracle_session_project_raw_set(
	const char *sql,
	size_t pos,
	size_t end,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	size_t item_index;
	size_t name_start;
	size_t name_end;
	size_t scan;
	size_t value_start;
	size_t value_end;

	if (emitter->set_action(
		    emitter->context,
		    SQLPARSER_GRAPH_SESSION_ACTION_SET,
		    out_error) != SQLPARSER_STATUS_OK) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	name_start = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	scan = name_start;
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "row") &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "archival") &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "visibility")) {
		name_end = sqlparser_oracle_trim_right(sql, name_start, scan);
		scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		if (scan >= end || sql[scan] != '=') {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle session assignment is invalid");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		scan++;
		value_start = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		if (sqlparser_oracle_session_add_raw_item(
			    sql,
			    name_start,
			    name_end,
			    SQLPARSER_GRAPH_SESSION_TARGET_PARAMETER,
			    emitter,
			    &item_index,
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		return sqlparser_oracle_session_emit_span_value(
			sql, value_start, end, item_index, NULL, emitter, out_error);
	}
	scan = name_start;
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "default") &&
	    sqlparser_oracle_consume_word_bounded(sql, &scan, end, "collation")) {
		name_end = sqlparser_oracle_trim_right(sql, name_start, scan);
		scan = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		if (scan >= end || sql[scan] != '=') {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle session assignment is invalid");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		scan++;
		value_start = sqlparser_oracle_skip_space_bounded(sql, scan, end);
		if (sqlparser_oracle_session_add_raw_item(
			    sql,
			    name_start,
			    name_end,
			    SQLPARSER_GRAPH_SESSION_TARGET_PARAMETER,
			    emitter,
			    &item_index,
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		return sqlparser_oracle_session_emit_span_value(
			sql, value_start, end, item_index, NULL, emitter, out_error);
	}

	pos = name_start;
	while (pos < end) {
		name_start = pos;
		name_end = sqlparser_oracle_identifier_token_end_bounded(sql, name_start, end);
		if (name_end <= name_start) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle session parameter is invalid");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		scan = sqlparser_oracle_skip_space_bounded(sql, name_end, end);
		if (scan >= end || sql[scan] != '=') {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle session assignment is invalid");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		value_start = sqlparser_oracle_skip_space_bounded(sql, scan + 1U, end);
		value_end = sqlparser_oracle_session_value_token_end(
			sql, value_start, end, out_error);
		if (value_end <= value_start ||
		    sqlparser_oracle_session_add_raw_item(
			    sql,
			    name_start,
			    name_end,
			    SQLPARSER_GRAPH_SESSION_TARGET_PARAMETER,
			    emitter,
			    &item_index,
			    out_error) != SQLPARSER_STATUS_OK ||
		    sqlparser_oracle_session_emit_span_value(
			    sql,
			    value_start,
			    value_end,
			    item_index,
			    NULL,
			    emitter,
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		pos = sqlparser_oracle_skip_space_bounded(sql, value_end, end);
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_oracle_session_project_parallel(
	const char *sql,
	size_t parallel_start,
	size_t pos,
	size_t end,
	sqlparser_graph_session_action_t action,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	size_t item_index;
	size_t name_end;
	size_t value_start;

	if (!sqlparser_oracle_consume_word_bounded(sql, &pos, end, "dml") &&
	    !sqlparser_oracle_consume_word_bounded(sql, &pos, end, "ddl") &&
	    !sqlparser_oracle_consume_word_bounded(sql, &pos, end, "query")) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle parallel session target is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	name_end = sqlparser_oracle_trim_right(sql, parallel_start, pos);
	if (emitter->set_action(emitter->context, action, out_error) != SQLPARSER_STATUS_OK ||
	    sqlparser_oracle_session_add_raw_item(
		    sql,
		    parallel_start,
		    name_end,
		    SQLPARSER_GRAPH_SESSION_TARGET_PARAMETER,
		    emitter,
		    &item_index,
		    out_error) != SQLPARSER_STATUS_OK) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	pos = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	if (pos == end) {
		return SQLPARSER_STATUS_OK;
	}
	if (!sqlparser_oracle_consume_word_bounded(sql, &pos, end, "parallel")) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle parallel degree is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	value_start = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	return sqlparser_oracle_session_emit_span_value(
		sql, value_start, end, item_index, "degree", emitter, out_error);
}

static sqlparser_status_t sqlparser_oracle_session_project_resumable(
	const char *sql,
	size_t resumable_start,
	size_t pos,
	size_t end,
	sqlparser_graph_session_action_t action,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	size_t item_index;
	size_t token_end;

	if (emitter->set_action(emitter->context, action, out_error) != SQLPARSER_STATUS_OK ||
	    sqlparser_oracle_session_add_raw_item(
		    sql,
		    resumable_start,
		    resumable_start + strlen("resumable"),
		    SQLPARSER_GRAPH_SESSION_TARGET_PARAMETER,
		    emitter,
		    &item_index,
		    out_error) != SQLPARSER_STATUS_OK) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	pos = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	if (pos == end) {
		return SQLPARSER_STATUS_OK;
	}
	if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "timeout")) {
		pos = sqlparser_oracle_skip_space_bounded(sql, pos, end);
		token_end = pos;
		while (token_end < end && isdigit((unsigned char)sql[token_end])) {
			token_end++;
		}
		if (sqlparser_oracle_session_emit_span_value(
			    sql,
			    pos,
			    token_end,
			    item_index,
			    "timeout",
			    emitter,
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		pos = sqlparser_oracle_skip_space_bounded(sql, token_end, end);
	}
	if (pos == end) {
		return SQLPARSER_STATUS_OK;
	}
	if (!sqlparser_oracle_consume_word_bounded(sql, &pos, end, "name")) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle resumable name is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	pos = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	token_end = sqlparser_oracle_skip_quoted_or_comment_span(sql, pos);
	return sqlparser_oracle_session_emit_span_value(
		sql, pos, token_end, item_index, "name", emitter, out_error);
}

static sqlparser_status_t sqlparser_oracle_session_project_raw_action(
	const char *sql,
	size_t pos,
	size_t end,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	sqlparser_graph_session_action_t action;
	size_t item_index;
	size_t name_start;
	size_t scan;

	if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "advise")) {
		if (emitter->set_action(
			    emitter->context,
			    SQLPARSER_GRAPH_SESSION_ACTION_ADVISE,
			    out_error) != SQLPARSER_STATUS_OK ||
		    emitter->add_item(
			    emitter->context,
			    SQLPARSER_GRAPH_SESSION_SCOPE_SESSION,
			    SQLPARSER_GRAPH_SESSION_TARGET_TRANSACTION,
			    NULL,
			    0U,
			    &item_index,
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		pos = sqlparser_oracle_skip_space_bounded(sql, pos, end);
		return sqlparser_oracle_session_emit_span_value(
			sql, pos, end, item_index, NULL, emitter, out_error);
	}
	if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "close")) {
		if (!sqlparser_oracle_consume_word_bounded(sql, &pos, end, "database") ||
		    !sqlparser_oracle_consume_word_bounded(sql, &pos, end, "link")) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle close session target is invalid");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		name_start = sqlparser_oracle_skip_space_bounded(sql, pos, end);
		if (emitter->set_action(
			    emitter->context,
			    SQLPARSER_GRAPH_SESSION_ACTION_CLOSE,
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		return sqlparser_oracle_session_add_raw_item(
			sql,
			name_start,
			end,
			SQLPARSER_GRAPH_SESSION_TARGET_DATABASE_LINK,
			emitter,
			NULL,
			out_error);
	}
	if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "sync")) {
		if (!sqlparser_oracle_consume_word_bounded(sql, &pos, end, "with")) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle sync session target is invalid");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		name_start = sqlparser_oracle_skip_space_bounded(sql, pos, end);
		if (emitter->set_action(
			    emitter->context,
			    SQLPARSER_GRAPH_SESSION_ACTION_SYNC,
			    out_error) != SQLPARSER_STATUS_OK) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		return sqlparser_oracle_session_add_raw_item(
			sql,
			name_start,
			end,
			SQLPARSER_GRAPH_SESSION_TARGET_OBJECT,
			emitter,
			NULL,
			out_error);
	}

	action = SQLPARSER_GRAPH_SESSION_ACTION_UNKNOWN;
	if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "enable")) {
		action = SQLPARSER_GRAPH_SESSION_ACTION_ENABLE;
	} else if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "disable")) {
		action = SQLPARSER_GRAPH_SESSION_ACTION_DISABLE;
	} else if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "force")) {
		action = SQLPARSER_GRAPH_SESSION_ACTION_FORCE;
	}
	if (action == SQLPARSER_GRAPH_SESSION_ACTION_UNKNOWN) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle session action is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	name_start = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	scan = name_start;
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "parallel")) {
		return sqlparser_oracle_session_project_parallel(
			sql, name_start, scan, end, action, emitter, out_error);
	}
	if (sqlparser_oracle_consume_word_bounded(sql, &scan, end, "resumable")) {
		return sqlparser_oracle_session_project_resumable(
			sql, name_start, scan, end, action, emitter, out_error);
	}
	if (emitter->set_action(emitter->context, action, out_error) != SQLPARSER_STATUS_OK) {
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	return sqlparser_oracle_session_add_raw_item(
		sql,
		name_start,
		end,
		SQLPARSER_GRAPH_SESSION_TARGET_PARAMETER,
		emitter,
		NULL,
		out_error);
}

static sqlparser_status_t sqlparser_oracle_session_project_raw(
	const char *sql,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	size_t end;
	size_t pos;

	end = strlen(sql);
	pos = sqlparser_oracle_skip_space_bounded(sql, 0U, end);
	if (!sqlparser_oracle_consume_word_bounded(sql, &pos, end, "alter") ||
	    !sqlparser_oracle_consume_word_bounded(sql, &pos, end, "session")) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "Oracle session statement is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	pos = sqlparser_oracle_skip_space_bounded(sql, pos, end);
	if (sqlparser_oracle_consume_word_bounded(sql, &pos, end, "set")) {
		return sqlparser_oracle_session_project_raw_set(
			sql, pos, end, emitter, out_error);
	}
	return sqlparser_oracle_session_project_raw_action(
		sql, pos, end, emitter, out_error);
}

static const char *sqlparser_oracle_session_raw_argument(
	const PgQuery__VariableSetStmt *set_stmt,
	const char *internal_name)
{
	const PgQuery__Node *arg;

	if (set_stmt == NULL || internal_name == NULL ||
	    strcmp(set_stmt->name, internal_name) != 0 ||
	    set_stmt->n_args != 1U || set_stmt->args == NULL) {
		return NULL;
	}
	arg = set_stmt->args[0];
	if (arg == NULL ||
	    arg->node_case != PG_QUERY__NODE__NODE_A_CONST ||
	    arg->a_const == NULL ||
	    arg->a_const->val_case != PG_QUERY__A__CONST__VAL_SVAL ||
	    arg->a_const->sval == NULL) {
		return NULL;
	}
	return arg->a_const->sval->sval;
}

static sqlparser_status_t sqlparser_oracle_project_session(
	const sqlparser_handle_t *handle,
	const void *state,
	size_t statement_index,
	const PgQuery__Node *statement,
	const sqlparser_dialect_session_emitter_t *emitter,
	sqlparser_error_t *out_error)
{
	const PgQuery__VariableSetStmt *set_stmt;
	const char *name;
	const char *raw_sql;

	(void)handle;
	(void)state;
	(void)statement_index;
	if (emitter == NULL || emitter->set_action == NULL ||
	    emitter->add_item == NULL || emitter->add_value == NULL ||
	    emitter->add_ast_value == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "session graph emitter is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	set_stmt = sqlparser_oracle_session_set_statement(statement);
	if (set_stmt == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	if (strcmp(set_stmt->name, SQLPARSER_INTERNAL_CURRENT_SCHEMA) == 0) {
		return sqlparser_oracle_session_emit_ast_item(
			set_stmt,
			SQLPARSER_GRAPH_SESSION_ACTION_SWITCH,
			SQLPARSER_GRAPH_SESSION_TARGET_SCHEMA,
			NULL,
			emitter,
			out_error);
	}
	if (strcmp(set_stmt->name, SQLPARSER_INTERNAL_CURRENT_DATABASE) == 0) {
		return sqlparser_oracle_session_emit_ast_item(
			set_stmt,
			SQLPARSER_GRAPH_SESSION_ACTION_SWITCH,
			SQLPARSER_GRAPH_SESSION_TARGET_CONTAINER,
			NULL,
			emitter,
			out_error);
	}
	if (sqlparser_oracle_session_name_has_prefix(
		    set_stmt->name,
		    SQLPARSER_INTERNAL_ORACLE_SESSION_PARAM_PREFIX,
		    &name)) {
		return sqlparser_oracle_session_emit_ast_item(
			set_stmt,
			SQLPARSER_GRAPH_SESSION_ACTION_SET,
			SQLPARSER_GRAPH_SESSION_TARGET_PARAMETER,
			name,
			emitter,
			out_error);
	}
	raw_sql = sqlparser_oracle_session_raw_argument(
		set_stmt,
		SQLPARSER_INTERNAL_ORACLE_SESSION_STATEMENT);
	return raw_sql != NULL ?
		sqlparser_oracle_session_project_raw(raw_sql, emitter, out_error) :
		SQLPARSER_STATUS_OK;
}

typedef struct {
	sqlparser_oracle_state_t *state;
} sqlparser_oracle_dblink_bind_t;

typedef struct {
	sqlparser_oracle_state_t *state;
	size_t source_count;
} sqlparser_oracle_dblink_clone_t;

static int sqlparser_oracle_dblink_name_compare(
	const void *left,
	const void *right)
{
	const sqlparser_oracle_dblink_relation_t *left_relation;
	const sqlparser_oracle_dblink_relation_t *right_relation;

	left_relation = (const sqlparser_oracle_dblink_relation_t *)left;
	right_relation = (const sqlparser_oracle_dblink_relation_t *)right;
	return strcmp(
		left_relation->parser_object_name,
		right_relation->parser_object_name);
}

static size_t sqlparser_oracle_dblink_name_lower_bound(
	const sqlparser_oracle_state_t *state,
	const char *parser_object_name,
	size_t count)
{
	size_t left;
	size_t right;

	left = 0U;
	right = count;
	while (left < right) {
		size_t middle;
		int comparison;

		middle = left + (right - left) / 2U;
		comparison = strcmp(
			state->dblink_relations[middle].parser_object_name,
			parser_object_name);
		if (comparison < 0) {
			left = middle + 1U;
		} else {
			right = middle;
		}
	}
	return left;
}

static void sqlparser_oracle_dblink_bind_visit(
	PgQuery__RangeVar *relation,
	size_t statement_index,
	void *context)
{
	sqlparser_oracle_dblink_bind_t *bind;
	size_t index;

	(void)statement_index;
	if (relation == NULL || relation->relname == NULL) {
		return;
	}
	bind = (sqlparser_oracle_dblink_bind_t *)context;
	index = sqlparser_oracle_dblink_name_lower_bound(
		bind->state,
		relation->relname,
		bind->state->dblink_count);
	while (index < bind->state->dblink_count &&
	       strcmp(
		       bind->state->dblink_relations[index].parser_object_name,
		       relation->relname) == 0) {
		if (bind->state->dblink_relations[index].owner == NULL) {
			bind->state->dblink_relations[index].owner = relation;
			return;
		}
		index++;
	}
}

static sqlparser_status_t sqlparser_oracle_bind_dblink_state(
	sqlparser_oracle_state_t *state,
	const PgQuery__ParseResult *ast,
	size_t statement_index,
	ProtobufCMessage *const *roots,
	size_t root_count,
	int require_all,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_ast_surface_visitor_t visitor;
	sqlparser_oracle_dblink_bind_t bind;
	size_t index;

	if (state == NULL || state->dblink_count == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	if (state->dblink_count > 1U) {
		qsort(
			state->dblink_relations,
			state->dblink_count,
			sizeof(*state->dblink_relations),
			sqlparser_oracle_dblink_name_compare);
	}
	for (index = 0U; index < state->dblink_count; index++) {
		state->dblink_relations[index].owner = NULL;
	}
	memset(&bind, 0, sizeof(bind));
	bind.state = state;
	memset(&visitor, 0, sizeof(visitor));
	visitor.context = &bind;
	visitor.relation = sqlparser_oracle_dblink_bind_visit;
	visitor.insert_relation = sqlparser_oracle_dblink_bind_visit;
	if (ast != NULL) {
		sqlparser_dialect_ast_surface_visit(ast, &visitor);
	}
	if (roots != NULL && root_count > 0U) {
		sqlparser_dialect_ast_surface_visit_roots(
			roots, root_count, statement_index, &visitor);
	}
	if (require_all) {
		for (index = 0U; index < state->dblink_count; index++) {
			if (state->dblink_relations[index].owner == NULL) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INTERNAL_ERROR,
					"Oracle database-link AST owner is missing");
				return SQLPARSER_STATUS_INTERNAL_ERROR;
			}
		}
	}
	return SQLPARSER_STATUS_OK;
}

static void sqlparser_oracle_reconcile_dblink_state(
	sqlparser_oracle_state_t *state,
	const PgQuery__ParseResult *ast)
{
	size_t read_index;
	size_t write_index;

	if (state == NULL || ast == NULL || state->dblink_count == 0U) {
		return;
	}
	(void)sqlparser_oracle_bind_dblink_state(
		state, ast, 0U, NULL, 0U, 0, NULL);
	write_index = 0U;
	for (read_index = 0U; read_index < state->dblink_count; read_index++) {
		if (state->dblink_relations[read_index].owner == NULL) {
			sqlparser_oracle_dblink_relation_clear(
				&state->dblink_relations[read_index]);
			continue;
		}
		if (write_index != read_index) {
			state->dblink_relations[write_index] =
				state->dblink_relations[read_index];
		}
		write_index++;
	}
	state->dblink_count = write_index;
}

static sqlparser_status_t sqlparser_oracle_dblink_clone_visit(
	const PgQuery__RangeVar *source,
	PgQuery__RangeVar *clone,
	void *context,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_dblink_clone_t *clone_context;
	sqlparser_oracle_dblink_relation_t *record;
	sqlparser_status_t status;
	size_t index;

	if (source == NULL || source->relname == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	clone_context = (sqlparser_oracle_dblink_clone_t *)context;
	index = sqlparser_oracle_dblink_name_lower_bound(
		clone_context->state,
		source->relname,
		clone_context->source_count);
	record = NULL;
	while (index < clone_context->source_count &&
	       strcmp(
		       clone_context->state->dblink_relations[index]
			       .parser_object_name,
		       source->relname) == 0) {
		if (clone_context->state->dblink_relations[index].owner == source) {
			record = &clone_context->state->dblink_relations[index];
			break;
		}
		index++;
	}
	if (record == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_oracle_state_append_dblink_relation(
		clone_context->state,
		record->parser_object_name,
		record->public_object_name,
		record->public_link_name,
		record->public_object_sql,
		strlen(record->public_object_sql),
		record->public_link_sql,
		strlen(record->public_link_sql),
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		clone_context->state->dblink_relations[
			clone_context->state->dblink_count - 1U].owner = clone;
	}
	return status;
}

static sqlparser_status_t sqlparser_oracle_clone_dblink_owners(
	sqlparser_oracle_state_t *state,
	const ProtobufCMessage *source_root,
	const ProtobufCMessage *clone_root,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_ast_surface_clone_visitor_t visitor;
	sqlparser_oracle_dblink_clone_t clone_context;
	sqlparser_status_t status;
	size_t original_count;

	if (state == NULL || source_root == NULL || clone_root == NULL ||
	    state->dblink_count == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	original_count = state->dblink_count;
	if (original_count > 1U) {
		qsort(
			state->dblink_relations,
			original_count,
			sizeof(*state->dblink_relations),
			sqlparser_oracle_dblink_name_compare);
	}
	memset(&clone_context, 0, sizeof(clone_context));
	clone_context.state = state;
	clone_context.source_count = original_count;
	memset(&visitor, 0, sizeof(visitor));
	visitor.context = &clone_context;
	visitor.relation = sqlparser_oracle_dblink_clone_visit;
	status = sqlparser_dialect_ast_surface_clone(
		source_root,
		(ProtobufCMessage *)clone_root,
		&visitor,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		while (state->dblink_count > original_count) {
			state->dblink_count--;
			sqlparser_oracle_dblink_relation_clear(
				&state->dblink_relations[state->dblink_count]);
		}
		if (status == SQLPARSER_STATUS_INTERNAL_ERROR) {
			sqlparser_error_set_message(
				out_error,
				status,
				"cloned Oracle database-link AST shape is inconsistent");
		}
	}
	return status;
}

static sqlparser_status_t sqlparser_oracle_bind_ast_state(
	void *state,
	const PgQuery__ParseResult *ast,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_state_t *oracle_state;
	sqlparser_status_t status;

	if (state == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	oracle_state = (sqlparser_oracle_state_t *)state;
	if (ast == NULL) {
		sqlparser_dialect_prepared_binds_clear(
			&oracle_state->prepared_binds);
	}
	status = sqlparser_dialect_national_literals_bind_ast(
		&oracle_state->national_literals,
		ast,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_dialect_minuses_bind_ast(
			&oracle_state->minuses, ast, out_error);
	}
	return status == SQLPARSER_STATUS_OK ?
		sqlparser_oracle_bind_dblink_state(
			oracle_state,
			ast,
			0U,
			NULL,
			0U,
			ast != NULL,
			out_error) :
		status;
}

static sqlparser_status_t sqlparser_oracle_bind_fragment_ast_state(
	void *state,
	const PgQuery__ParseResult *base_ast,
	size_t statement_index,
	size_t parser_fragment_offset,
	ProtobufCMessage *const *roots,
	size_t root_count,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_state_t *oracle_state;
	sqlparser_status_t status;

	(void)parser_fragment_offset;
	if (state == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	oracle_state = (sqlparser_oracle_state_t *)state;
	status = sqlparser_dialect_national_literals_bind_fragment(
		&oracle_state->national_literals,
		base_ast,
		roots,
		root_count,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_dialect_minuses_bind_fragment(
			&oracle_state->minuses,
			base_ast,
			roots,
			root_count,
			out_error);
	}
	return status == SQLPARSER_STATUS_OK ?
		sqlparser_oracle_bind_dblink_state(
			oracle_state,
			base_ast,
			statement_index,
			roots,
			root_count,
			1,
			out_error) :
		status;
}

static void sqlparser_oracle_reconcile_ast_state(
	void *state,
	const PgQuery__ParseResult *ast)
{
	if (state != NULL) {
		sqlparser_oracle_state_t *oracle_state;

		oracle_state = (sqlparser_oracle_state_t *)state;
		sqlparser_dialect_reconcile_binds(
			&oracle_state->prepared_binds,
			&oracle_state->bind_names,
			&oracle_state->bind_count,
			&oracle_state->bind_capacity,
			&oracle_state->bind_occurrence_count);
		sqlparser_dialect_national_literals_reconcile(
			&oracle_state->national_literals,
			ast);
		sqlparser_dialect_minuses_reconcile(
			&oracle_state->minuses, ast);
		sqlparser_oracle_reconcile_dblink_state(oracle_state, ast);
	}
}

static sqlparser_status_t sqlparser_oracle_clone_ast_state(
	void *state,
	size_t statement_index,
	const ProtobufCMessage *source_root,
	const ProtobufCMessage *clone_root,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_state_t *oracle_state;
	sqlparser_status_t status;
	size_t original_minus_count;
	size_t original_national_count;

	(void)statement_index;
	if (state == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	oracle_state = (sqlparser_oracle_state_t *)state;
	original_minus_count = oracle_state->minuses.count;
	original_national_count = oracle_state->national_literals.count;
	status = sqlparser_dialect_minuses_clone_owners(
		&oracle_state->minuses,
		source_root,
		clone_root,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_dialect_national_literals_clone_owners(
			&oracle_state->national_literals,
			source_root,
			clone_root,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_oracle_clone_dblink_owners(
			oracle_state, source_root, clone_root, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		oracle_state->minuses.count = original_minus_count;
		while (oracle_state->national_literals.count >
		       original_national_count) {
			oracle_state->national_literals.count--;
			free(oracle_state->national_literals.items[
				oracle_state->national_literals.count].sql);
			free(oracle_state->national_literals.items[
				oracle_state->national_literals.count].surface_sql);
		}
	}
	return status;
}

static sqlparser_status_t sqlparser_oracle_prepare_ast_state(
	void *state,
	PgQuery__ParseResult *ast,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_state_t *oracle_state;

	if (state == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	oracle_state = (sqlparser_oracle_state_t *)state;
	return sqlparser_dialect_prepare_binds(
		oracle_state->bind_names,
		oracle_state->bind_count,
		ast,
		&oracle_state->prepared_binds,
		out_error);
}

/* Complete ordinary printable-ASCII strings already use the portable,
 * dialect-neutral INSERT-cell fragment parser (including empty strings).
 * Their discarded STRING AConst carries no Oracle dialect state. This flag
 * only omits that redundant validation parse; retained-state/native scalar
 * capabilities remain disabled, and the fragment byte limit still applies. */
static const sqlparser_dialect_ops_t SQLPARSER_ORACLE_OPS = {
	SQLPARSER_DIALECT_ORACLE,
	"oracle",
	sqlparser_oracle_preprocess,
	sqlparser_oracle_preprocess_fragment,
	sqlparser_oracle_postprocess_deparse,
	sqlparser_oracle_clone_state,
	sqlparser_oracle_state_destroy,
	sqlparser_oracle_postprocess_literal_fragment,
	NULL,
	NULL,
	sqlparser_oracle_relation_object_name,
	sqlparser_oracle_relation_link_name,
	sqlparser_oracle_postprocess_fragment,
	NULL,
	NULL,
	sqlparser_oracle_project_session,
	sqlparser_oracle_bind_ast_state,
	sqlparser_oracle_bind_fragment_ast_state,
	sqlparser_oracle_reconcile_ast_state,
	sqlparser_oracle_clone_ast_state,
	sqlparser_oracle_prepare_ast_state,
	sqlparser_oracle_relation_link_sql,
	0,
	1,
	NULL
};

static const sqlparser_dialect_ops_t SQLPARSER_KINGBASE_ORACLE_OPS = {
	SQLPARSER_DIALECT_KINGBASE_ORACLE,
	"kingbase-oracle",
	sqlparser_kingbase_oracle_preprocess,
	sqlparser_oracle_preprocess_fragment,
	sqlparser_oracle_postprocess_deparse,
	sqlparser_oracle_clone_state,
	sqlparser_oracle_state_destroy,
	sqlparser_oracle_postprocess_literal_fragment,
	NULL,
	NULL,
	sqlparser_oracle_relation_object_name,
	sqlparser_oracle_relation_link_name,
	sqlparser_oracle_postprocess_fragment,
	NULL,
	NULL,
	sqlparser_oracle_project_session,
	sqlparser_oracle_bind_ast_state,
	sqlparser_oracle_bind_fragment_ast_state,
	sqlparser_oracle_reconcile_ast_state,
	sqlparser_oracle_clone_ast_state,
	sqlparser_oracle_prepare_ast_state,
	sqlparser_oracle_relation_link_sql,
	0,
	1,
	NULL
};

const sqlparser_dialect_ops_t *sqlparser_dialect_oracle_ops(void)
{
	return &SQLPARSER_ORACLE_OPS;
}

const sqlparser_dialect_ops_t *sqlparser_dialect_kingbase_oracle_ops(void)
{
	return &SQLPARSER_KINGBASE_ORACLE_OPS;
}
