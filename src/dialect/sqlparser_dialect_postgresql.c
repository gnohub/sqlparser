#include <stdlib.h>
#include <string.h>

#include "sqlparser_dialect_national_literal_internal.h"
#include "src/pg_query_observer.h"

typedef struct {
	char *data;
	size_t len;
	size_t capacity;
	const char *origin_input;
	size_t origin_input_length;
	size_t origin_pending_offset;
	size_t origin_pending_length;
	sqlparser_identifier_origin_writer_t origin_writer;
} sqlparser_postgresql_buffer_t;

typedef struct {
	sqlparser_dialect_national_literals_t national_literals;
} sqlparser_postgresql_state_t;

/* Keep exhaustive with sqlparser_postgresql_state_t: an ordinary string
 * replacement must not leave any retained spelling or fragment owner stale. */
static int sqlparser_postgresql_state_is_plain_insert_strings(
	const void *state, size_t string_count)
{
	const sqlparser_postgresql_state_t *s = state;
	return s != NULL && s->national_literals.items == NULL &&
		s->national_literals.count == 0U && s->national_literals.capacity == 0U &&
		s->national_literals.literal_count == string_count &&
		s->national_literals.fragment_start == 0U &&
		s->national_literals.fragment_literal_base == 0U;
}


static void sqlparser_postgresql_buffer_release(sqlparser_postgresql_buffer_t *buffer)
{
	if (buffer == NULL) {
		return;
	}
	free(buffer->data);
	sqlparser_identifier_origin_writer_release(&buffer->origin_writer);
	memset(buffer, 0, sizeof(*buffer));
}

static sqlparser_status_t sqlparser_postgresql_buffer_begin_origin(
	sqlparser_postgresql_buffer_t *buffer,
	const char *input,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;
	size_t input_length;

	if (origins == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	if (buffer == NULL || input == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"PostgreSQL origin input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	input_length = strlen(input);
	status = sqlparser_identifier_origin_writer_begin(
		&buffer->origin_writer,
		origins,
		input_length,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	buffer->origin_input = input;
	buffer->origin_input_length = input_length;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_buffer_flush_origin_input(
	sqlparser_postgresql_buffer_t *buffer,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (buffer == NULL || buffer->origin_writer.map == NULL ||
	    buffer->origin_pending_length == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_identifier_origin_writer_append_input(
		&buffer->origin_writer,
		buffer->origin_pending_offset,
		buffer->origin_pending_length,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	buffer->origin_pending_offset = 0U;
	buffer->origin_pending_length = 0U;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_buffer_commit_origin(
	sqlparser_postgresql_buffer_t *buffer,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (buffer == NULL || buffer->origin_writer.map == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_postgresql_buffer_flush_origin_input(
		buffer,
		out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_identifier_origin_writer_commit(
			&buffer->origin_writer,
			buffer->len,
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	buffer->origin_input = NULL;
	buffer->origin_input_length = 0U;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_buffer_reserve(
	sqlparser_postgresql_buffer_t *buffer,
	size_t required,
	sqlparser_error_t *out_error)
{
	size_t next_capacity;
	char *next;

	if (buffer == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "buffer must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (required <= buffer->capacity) {
		return SQLPARSER_STATUS_OK;
	}
	next_capacity = buffer->capacity == 0U ? 64U : buffer->capacity;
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
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_buffer_reserve_input(
	sqlparser_postgresql_buffer_t *buffer,
	const char *input,
	size_t *out_input_length,
	sqlparser_error_t *out_error)
{
	size_t len;
	sqlparser_status_t status;

	if (input == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	len = strlen(input);
	if (len == (size_t)-1) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	status = sqlparser_postgresql_buffer_reserve(buffer, len + 1U, out_error);
	if (status == SQLPARSER_STATUS_OK && out_input_length != NULL) {
		*out_input_length = len;
	}
	return status;
}

static sqlparser_status_t sqlparser_postgresql_buffer_append_char(
	sqlparser_postgresql_buffer_t *buffer,
	char value,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (buffer == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "buffer must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (buffer->origin_writer.map != NULL) {
		status = sqlparser_postgresql_buffer_flush_origin_input(
			buffer,
			out_error);
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_identifier_origin_writer_append_unknown(
				&buffer->origin_writer,
				1U,
				out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
	}
	status = sqlparser_postgresql_buffer_reserve(buffer, buffer->len + 2U, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	buffer->data[buffer->len++] = value;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_buffer_append_input_char(
	sqlparser_postgresql_buffer_t *buffer,
	const char *input,
	size_t input_offset,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (buffer == NULL || input == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"PostgreSQL input character must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (buffer->origin_writer.map != NULL) {
		if (input != buffer->origin_input ||
		    input_offset >= buffer->origin_input_length) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INTERNAL_ERROR,
				"PostgreSQL origin input changed during preprocess");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		if (buffer->origin_pending_length == 0U) {
			buffer->origin_pending_offset = input_offset;
			buffer->origin_pending_length = 1U;
		} else if (input_offset ==
			   buffer->origin_pending_offset +
				   buffer->origin_pending_length) {
			buffer->origin_pending_length++;
		} else {
			status = sqlparser_postgresql_buffer_flush_origin_input(
				buffer,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			buffer->origin_pending_offset = input_offset;
			buffer->origin_pending_length = 1U;
		}
	}
	status = sqlparser_postgresql_buffer_reserve(
		buffer,
		buffer->len + 2U,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	buffer->data[buffer->len++] = input[input_offset];
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_buffer_append_cstr(
	sqlparser_postgresql_buffer_t *buffer,
	const char *text,
	sqlparser_error_t *out_error)
{
	size_t len;
	sqlparser_status_t status;

	if (text == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	len = strlen(text);
	if (buffer->origin_writer.map != NULL) {
		status = sqlparser_postgresql_buffer_flush_origin_input(
			buffer,
			out_error);
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_identifier_origin_writer_append_unknown(
				&buffer->origin_writer,
				len,
				out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
	}
	status = sqlparser_postgresql_buffer_reserve(buffer, buffer->len + len + 1U, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	memcpy(buffer->data + buffer->len, text, len);
	buffer->len += len;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_buffer_finish(
	sqlparser_postgresql_buffer_t *buffer,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	status = sqlparser_postgresql_buffer_reserve(buffer, buffer->len + 1U, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	buffer->data[buffer->len] = '\0';
	return SQLPARSER_STATUS_OK;
}

static char *sqlparser_postgresql_buffer_take(sqlparser_postgresql_buffer_t *buffer)
{
	char *data;

	if (buffer == NULL) {
		return NULL;
	}
	data = buffer->data;
	memset(buffer, 0, sizeof(*buffer));
	return data;
}

static void sqlparser_postgresql_state_destroy(void *state)
{
	sqlparser_postgresql_state_t *pg_state;

	if (state == NULL) {
		return;
	}
	pg_state = (sqlparser_postgresql_state_t *)state;
	sqlparser_dialect_national_literals_clear(&pg_state->national_literals);
	free(pg_state);
}

static sqlparser_status_t sqlparser_postgresql_state_new(
	sqlparser_postgresql_state_t **out_state,
	sqlparser_error_t *out_error)
{
	sqlparser_postgresql_state_t *state;

	if (out_state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_state must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_state = NULL;
	state = (sqlparser_postgresql_state_t *)calloc(1U, sizeof(*state));
	if (state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	*out_state = state;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_store_national_literal(
	sqlparser_postgresql_state_t *state,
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

static int sqlparser_postgresql_national_literal_matches(
	const sqlparser_postgresql_state_t *state,
	size_t ordinal,
	const char *sql,
	size_t start,
	size_t end)
{
	return state != NULL &&
		sqlparser_dialect_national_literals_find(
			&state->national_literals,
			ordinal,
			sql,
			start,
			end) != NULL;
}

static int sqlparser_postgresql_is_ident_char(char c)
{
	return (c >= 'a' && c <= 'z') ||
	       (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') ||
	       c == '_' ||
	       ((unsigned char)c >= 0x80U);
}

static int sqlparser_postgresql_is_n_string_literal(const char *sql)
{
	return sql != NULL &&
	       (sql[0] == 'N' || sql[0] == 'n') &&
	       sql[1] == '\'';
}

static size_t sqlparser_postgresql_quoted_literal_end(const char *sql, size_t start)
{
	size_t index;

	if (sql == NULL || sql[start] != '\'') {
		return start;
	}
	index = start + 1U;
	while (sql[index] != '\0') {
		if (sql[index] == '\'') {
			index++;
			if (sql[index] == '\'') {
				index++;
				continue;
			}
			return index;
		}
		index++;
	}
	return index;
}

static sqlparser_status_t sqlparser_postgresql_copy_single_quoted_literal(
	const char *sql,
	size_t *index,
	sqlparser_postgresql_buffer_t *out,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (sql == NULL || index == NULL || out == NULL || sql[*index] != '\'') {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "single quoted literal is missing");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_postgresql_buffer_append_input_char(
		out,
		sql,
		*index,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	(*index)++;
	while (sql[*index] != '\0') {
		status = sqlparser_postgresql_buffer_append_input_char(
			out,
			sql,
			*index,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (sql[*index] == '\'') {
			(*index)++;
			if (sql[*index] == '\'') {
				status = sqlparser_postgresql_buffer_append_input_char(
					out,
					sql,
					*index,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				(*index)++;
				continue;
			}
			break;
		}
		(*index)++;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_copy_n_string_literal(
	const char *sql,
	size_t *index,
	sqlparser_postgresql_buffer_t *out,
	sqlparser_error_t *out_error)
{
	if (sql == NULL || index == NULL || !sqlparser_postgresql_is_n_string_literal(sql + *index)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "national string literal is missing");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	(*index)++;
	return sqlparser_postgresql_copy_single_quoted_literal(sql, index, out, out_error);
}

static int sqlparser_postgresql_copy_double_quoted_identifier(
	const char *sql,
	size_t *index,
	sqlparser_postgresql_buffer_t *out,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (sql == NULL || index == NULL || out == NULL || sql[*index] != '"') {
		return 0;
	}
	status = sqlparser_postgresql_buffer_append_input_char(
		out,
		sql,
		*index,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return -1;
	}
	(*index)++;
	while (sql[*index] != '\0') {
		status = sqlparser_postgresql_buffer_append_input_char(
			out,
			sql,
			*index,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return -1;
		}
		if (sql[*index] == '"') {
			(*index)++;
			if (sql[*index] == '"') {
				status = sqlparser_postgresql_buffer_append_input_char(
					out,
					sql,
					*index,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return -1;
				}
				(*index)++;
				continue;
			}
			break;
		}
		(*index)++;
	}
	return 1;
}

static int sqlparser_postgresql_dollar_quote_tag_end(const char *sql, size_t start, size_t *out_end)
{
	size_t index;

	if (sql == NULL || out_end == NULL || sql[start] != '$') {
		return 0;
	}
	index = start + 1U;
	while (sql[index] != '\0' && sql[index] != '$') {
		if (!sqlparser_postgresql_is_ident_char(sql[index])) {
			return 0;
		}
		index++;
	}
	if (sql[index] != '$') {
		return 0;
	}
	*out_end = index + 1U;
	return 1;
}

static int sqlparser_postgresql_copy_dollar_quoted_literal(
	const char *sql,
	size_t *index,
	sqlparser_postgresql_buffer_t *out,
	sqlparser_error_t *out_error)
{
	size_t tag_end;
	size_t tag_len;
	sqlparser_status_t status;

	if (sql == NULL || index == NULL || out == NULL ||
	    !sqlparser_postgresql_dollar_quote_tag_end(sql, *index, &tag_end)) {
		return 0;
	}
	tag_len = tag_end - *index;
	while (sql[*index] != '\0') {
		status = sqlparser_postgresql_buffer_append_input_char(
			out,
			sql,
			*index,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return -1;
		}
		(*index)++;
		if (*index >= tag_end &&
		    strncmp(sql + *index - tag_len, sql + tag_end - tag_len, tag_len) == 0 &&
		    *index > tag_end) {
			break;
		}
	}
	return 1;
}

static int sqlparser_postgresql_copy_comment(
	const char *sql,
	size_t *index,
	sqlparser_postgresql_buffer_t *out,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (sql == NULL || index == NULL || out == NULL) {
		return 0;
	}
	if (sql[*index] == '-' && sql[*index + 1U] == '-') {
		while (sql[*index] != '\0') {
			status = sqlparser_postgresql_buffer_append_input_char(
				out,
				sql,
				*index,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return -1;
			}
			if (sql[*index] == '\n') {
				(*index)++;
				break;
			}
			(*index)++;
		}
		return 1;
	}
	if (sql[*index] == '/' && sql[*index + 1U] == '*') {
		status = sqlparser_postgresql_buffer_append_input_char(
			out,
			sql,
			*index,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return -1;
		}
		(*index)++;
		while (sql[*index] != '\0') {
			status = sqlparser_postgresql_buffer_append_input_char(
				out,
				sql,
				*index,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return -1;
			}
			if (sql[*index] == '*' && sql[*index + 1U] == '/') {
				(*index)++;
				status = sqlparser_postgresql_buffer_append_input_char(
					out,
					sql,
					*index,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return -1;
				}
				(*index)++;
				break;
			}
			(*index)++;
		}
		return 1;
	}
	return 0;
}

/* Only a negative filter for the existing complete scalar grammar. Each
 * accepted source ends in ')' or optional ';', followed by scanner whitespace.
 * Inspect at most 64 bytes total; unknown tails retain the complete proof.
 * This is not a lexer and must never publish positive identity authority. */
static int sqlparser_postgresql_identity_tail_may_match(
	const char *sql, size_t length)
{
	size_t inspected = 0U;
	while (length > 0U && inspected < 64U) {
		char c = sql[--length];
		++inspected;
		/* Exactly scanner_isspace, independent of the process locale. */
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
		    c == '\v' || c == '\f') continue;
		return c == ')' || c == ';';
	}
	return length != 0U; /* Unexamined prefix: unknown, not a rejection. */
}

static sqlparser_status_t sqlparser_postgresql_preprocess_text(
	const char *input_sql,
	sqlparser_postgresql_state_t *state,
	char **out_parser_sql,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	sqlparser_postgresql_buffer_t out;
	sqlparser_status_t status;
	size_t index;
	size_t input_length = 0U;

	if (out_parser_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "dialect preprocess output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_parser_sql = NULL;
	if (input_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	memset(&out, 0, sizeof(out));
	status = sqlparser_postgresql_buffer_reserve_input(&out, input_sql, &input_length, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_postgresql_buffer_begin_origin(
		&out,
		input_sql,
		origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_postgresql_buffer_release(&out);
		return status;
	}

	/* Reuse only the existing complete, allocation-free scalar subset proof.
	 * Its MySQL name policy only narrows this identity route. No parser,
	 * native-tree, graph, or wire authority is published here. Origin-aware
	 * preprocessing keeps its original per-token origin recording.
	 * Keep the original reserve above, including capacity/failure order. */
	if (origins == NULL &&
	    sqlparser_postgresql_identity_tail_may_match(input_sql, input_length)) {
		PgQueryIdentityScalarInsertProof proof;
		if (pg_query_prove_mysql_identity_scalar_insert(input_sql, &proof)) {
			memcpy(out.data, input_sql, proof.source_length);
			out.len = proof.source_length;
			/* Fragments retain prior literals and their fragment base. size_t
			 * addition has the same wrap semantics as the old repeated ++. */
			state->national_literals.literal_count += proof.string_count;
			goto finish;
		}
	}

	index = 0U;
	while (input_sql[index] != '\0') {
		int copied;
		size_t unicode_end;

		unicode_end = (input_sql[index] == 'U' || input_sql[index] == 'u') ?
			sqlparser_dialect_unicode_literal_end(input_sql, index) : index;
		if (unicode_end > index) {
			int is_string = input_sql[index + 2U] == '\'';
			for (; index < unicode_end; index++) {
				status = sqlparser_postgresql_buffer_append_input_char(
					&out, input_sql, index, out_error);
				if (status != SQLPARSER_STATUS_OK) {
					sqlparser_postgresql_buffer_release(&out);
					return status;
				}
			}
			if (is_string) state->national_literals.literal_count++;
			continue;
		}

		copied = sqlparser_postgresql_copy_comment(input_sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_postgresql_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			continue;
		}

		copied = sqlparser_postgresql_copy_dollar_quoted_literal(input_sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_postgresql_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			state->national_literals.literal_count++;
			continue;
		}

		copied = sqlparser_postgresql_copy_double_quoted_identifier(input_sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_postgresql_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			continue;
		}

		if ((index == 0U || !sqlparser_postgresql_is_ident_char(input_sql[index - 1U])) &&
		    sqlparser_postgresql_is_n_string_literal(input_sql + index)) {
			size_t literal_start;

			literal_start = out.len;
			status = sqlparser_postgresql_copy_n_string_literal(input_sql, &index, &out, out_error);
			if (status == SQLPARSER_STATUS_OK) {
				status = sqlparser_postgresql_store_national_literal(
					state,
					out.data + literal_start,
					out.len - literal_start,
					state->national_literals.literal_count,
					out_error);
			}
			if (status == SQLPARSER_STATUS_OK) {
				state->national_literals.literal_count++;
			}
		} else if (input_sql[index] == '\'') {
			status = sqlparser_postgresql_copy_single_quoted_literal(input_sql, &index, &out, out_error);
			if (status == SQLPARSER_STATUS_OK) {
				state->national_literals.literal_count++;
			}
		} else {
			status = sqlparser_postgresql_buffer_append_input_char(
				&out,
				input_sql,
				index,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				index++;
			}
		}
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_postgresql_buffer_release(&out);
			return status;
		}
	}

finish:
	status = sqlparser_postgresql_buffer_finish(&out, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_postgresql_buffer_commit_origin(
			&out,
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_postgresql_buffer_release(&out);
		return status;
	}
	*out_parser_sql = sqlparser_postgresql_buffer_take(&out);
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_preprocess_internal(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	sqlparser_postgresql_state_t *state;
	sqlparser_status_t status;

	(void)limits;

	if (out_parser_sql == NULL || out_state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "dialect preprocess output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_parser_sql = NULL;
	*out_state = NULL;
	if (input_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "SQL input must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	status = sqlparser_postgresql_state_new(&state, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_postgresql_preprocess_text(
		input_sql,
		state,
		out_parser_sql,
		origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_postgresql_state_destroy(state);
		return status;
	}
	*out_state = state;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_preprocess(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_error_t *out_error)
{
	return sqlparser_postgresql_preprocess_internal(
		input_sql,
		limits,
		out_parser_sql,
		out_state,
		NULL,
		out_error);
}

sqlparser_status_t sqlparser_postgresql_preprocess_identifier_origins(
	const char *input_sql,
	const sqlparser_limits_t *limits,
	char **out_parser_sql,
	void **out_state,
	sqlparser_identifier_origin_map_t *origins,
	sqlparser_error_t *out_error)
{
	if (out_parser_sql != NULL) {
		*out_parser_sql = NULL;
	}
	if (out_state != NULL) {
		*out_state = NULL;
	}
	if (origins == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"identifier origin map must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	return sqlparser_postgresql_preprocess_internal(
		input_sql,
		limits,
		out_parser_sql,
		out_state,
		origins,
		out_error);
}

static sqlparser_status_t sqlparser_postgresql_preprocess_fragment(
	const char *input_sql,
	void *state,
	size_t statement_index,
	char **out_parser_sql,
	sqlparser_error_t *out_error)
{
	(void)statement_index;
	if (state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "PostgreSQL dialect state is missing");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	sqlparser_dialect_national_literals_begin_fragment(
		&((sqlparser_postgresql_state_t *)state)->national_literals);
	return sqlparser_postgresql_preprocess_text(
		input_sql,
		(sqlparser_postgresql_state_t *)state,
		out_parser_sql,
		NULL,
		out_error);
}

static sqlparser_status_t sqlparser_postgresql_postprocess_national_literals(
	const char *sql,
	const sqlparser_postgresql_state_t *state,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_postgresql_buffer_t out;
	sqlparser_status_t status;
	size_t index;
	size_t literal_ordinal;

	memset(&out, 0, sizeof(out));
	status = sqlparser_postgresql_buffer_reserve_input(&out, sql, NULL, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	index = 0U;
	literal_ordinal = 0U;
	while (sql[index] != '\0') {
		int copied;

		copied = sqlparser_postgresql_copy_comment(sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_postgresql_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			continue;
		}

		copied = sqlparser_postgresql_copy_dollar_quoted_literal(sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_postgresql_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			continue;
		}

		copied = sqlparser_postgresql_copy_double_quoted_identifier(sql, &index, &out, out_error);
		if (copied < 0) {
			sqlparser_postgresql_buffer_release(&out);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		if (copied > 0) {
			continue;
		}

		if (sql[index] == '\'' ||
		    (sql[index] == 'E' && sql[index + 1U] == '\'')) {
			size_t literal_end;
			int escaped = sql[index] == 'E';
			int national;

			literal_end = sqlparser_postgresql_quoted_literal_end(sql, index + (size_t)escaped);
			national = literal_end > index &&
				sqlparser_postgresql_national_literal_matches(state, literal_ordinal, sql, index, literal_end);
			if (national) {
				status = sqlparser_postgresql_buffer_append_char(&out, 'N', out_error);
				if (status != SQLPARSER_STATUS_OK) {
					sqlparser_postgresql_buffer_release(&out);
					return status;
				}
			}
			if (escaped && national) {
				/* Generated E strings double backslashes. N strings use standard
				 * quoting, so keep their contents without combining E and N. */
				index++;
				while (index < literal_end && status == SQLPARSER_STATUS_OK) {
					char value = sql[index++];
					if (value == '\\' && index < literal_end && sql[index] == '\\') index++;
					status = sqlparser_postgresql_buffer_append_char(&out, value, out_error);
				}
			} else {
				status = escaped ? sqlparser_postgresql_buffer_append_char(&out, sql[index++], out_error) :
					SQLPARSER_STATUS_OK;
				if (status == SQLPARSER_STATUS_OK)
					status = sqlparser_postgresql_copy_single_quoted_literal(sql, &index, &out, out_error);
			}
			if (status != SQLPARSER_STATUS_OK) {
				sqlparser_postgresql_buffer_release(&out);
				return status;
			}
			literal_ordinal++;
		} else {
			status = sqlparser_postgresql_buffer_append_input_char(
				&out,
				sql,
				index,
				out_error);
			if (status == SQLPARSER_STATUS_OK) {
				index++;
			}
		}
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_postgresql_buffer_release(&out);
			return status;
		}
	}

	status = sqlparser_postgresql_buffer_finish(&out, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_postgresql_buffer_release(&out);
		return status;
	}
	*out_sql = sqlparser_postgresql_buffer_take(&out);
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_postprocess_deparse(
	const char *core_sql,
	const void *state,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_status_t status;

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "dialect deparse output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (core_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "core SQL must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	status = sqlparser_postgresql_postprocess_national_literals(
		core_sql,
		(const sqlparser_postgresql_state_t *)state,
		out_sql,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_dialect_rewrite_like_escape(out_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(*out_sql);
		*out_sql = NULL;
		return status;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_postprocess_literal_fragment(
	const char *core_sql,
	const void *state,
	size_t statement_index,
	const PgQuery__AConst *literal_owner,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	const sqlparser_dialect_national_literal_t *literal;
	const sqlparser_postgresql_state_t *pg_state;
	size_t literal_end;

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

	pg_state = (const sqlparser_postgresql_state_t *)state;
	literal = pg_state != NULL ?
		sqlparser_dialect_national_literals_find_owner(
			&pg_state->national_literals, literal_owner) :
		NULL;
	literal_end = core_sql[0] == '\'' ? sqlparser_postgresql_quoted_literal_end(core_sql, 0U) :
		(core_sql[0] == 'E' && core_sql[1] == '\'') ? sqlparser_postgresql_quoted_literal_end(core_sql, 1U) : 0U;
	if (literal_end > 0U &&
	    core_sql[literal_end] == '\0' &&
	    literal != NULL) {
		sqlparser_dialect_national_literal_t record = *literal;
		sqlparser_postgresql_state_t fragment;

		memset(&fragment, 0, sizeof(fragment));
		record.ordinal = 0U;
		fragment.national_literals.items = &record;
		fragment.national_literals.count = 1U;
		return sqlparser_postgresql_postprocess_national_literals(
			core_sql, &fragment, out_sql, out_error);
	}

	*out_sql = sqlparser_strdup(core_sql);
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_clone_state(
	const void *state,
	void **out_state,
	sqlparser_error_t *out_error)
{
	const sqlparser_postgresql_state_t *source;
	sqlparser_postgresql_state_t *clone;
	sqlparser_status_t status;

	if (out_state == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "out_state must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_state = NULL;
	if (state == NULL) {
		return SQLPARSER_STATUS_OK;
	}

	source = (const sqlparser_postgresql_state_t *)state;
	status = sqlparser_postgresql_state_new(&clone, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_dialect_national_literals_clone(
		&source->national_literals,
		&clone->national_literals,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_postgresql_state_destroy(clone);
		return status;
	}

	*out_state = clone;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_bind_ast_state(
	void *state,
	const PgQuery__ParseResult *ast,
	sqlparser_error_t *out_error)
{
	return state != NULL ?
		sqlparser_dialect_national_literals_bind_ast(
			&((sqlparser_postgresql_state_t *)state)->national_literals,
			ast,
			out_error) :
		SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_postgresql_bind_fragment_ast_state(
	void *state,
	const PgQuery__ParseResult *base_ast,
	size_t statement_index,
	size_t parser_fragment_offset,
	ProtobufCMessage *const *roots,
	size_t root_count,
	sqlparser_error_t *out_error)
{
	(void)statement_index;
	(void)parser_fragment_offset;
	return state != NULL ?
		sqlparser_dialect_national_literals_bind_fragment(
			&((sqlparser_postgresql_state_t *)state)->national_literals,
			base_ast,
			roots,
			root_count,
			out_error) :
		SQLPARSER_STATUS_OK;
}

static void sqlparser_postgresql_reconcile_ast_state(
	void *state,
	const PgQuery__ParseResult *ast)
{
	if (state != NULL) {
		sqlparser_dialect_national_literals_reconcile(
			&((sqlparser_postgresql_state_t *)state)->national_literals,
			ast);
	}
}

static sqlparser_status_t sqlparser_postgresql_clone_ast_state(
	void *state,
	size_t statement_index,
	const ProtobufCMessage *source_root,
	const ProtobufCMessage *clone_root,
	sqlparser_error_t *out_error)
{
	(void)statement_index;
	return state != NULL ?
		sqlparser_dialect_national_literals_clone_owners(
			&((sqlparser_postgresql_state_t *)state)->national_literals,
			source_root,
			clone_root,
			out_error) :
		SQLPARSER_STATUS_OK;
}

static const sqlparser_dialect_ops_t SQLPARSER_POSTGRESQL_OPS = {
	SQLPARSER_DIALECT_POSTGRESQL,
	"postgresql",
	sqlparser_postgresql_preprocess,
	sqlparser_postgresql_preprocess_fragment,
	sqlparser_postgresql_postprocess_deparse,
	sqlparser_postgresql_clone_state,
	sqlparser_postgresql_state_destroy,
	sqlparser_postgresql_postprocess_literal_fragment,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	sqlparser_postgresql_bind_ast_state,
	sqlparser_postgresql_bind_fragment_ast_state,
	sqlparser_postgresql_reconcile_ast_state,
	sqlparser_postgresql_clone_ast_state,
	NULL,
	NULL,
	1,
	1,
	sqlparser_postgresql_state_is_plain_insert_strings
};

const sqlparser_dialect_ops_t *sqlparser_dialect_postgresql_ops(void)
{
	return &SQLPARSER_POSTGRESQL_OPS;
}
