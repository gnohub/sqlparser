#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlparser_ast_internal.h"
#include "sqlparser_ast_rebase.h"
#include "sqlparser_ascii_string_internal.h"
#include "sqlparser_wire_insert_internal.h"
#include "../dialect/sqlparser_dialect_dml_result_internal.h"
#include "../dialect/sqlparser_dialect_internal.h"
#include "../dialect/sqlparser_dialect_multi_insert_internal.h"
#include "../dialect/sqlparser_dialect_national_literal_internal.h"
#include "../dialect/sqlparser_dialect_oracle_internal.h"
#include "../dialect/sqlparser_dialect_sqlserver_internal.h"
#include "../dialect/sqlparser_dialect_sqlserver_scan.h"

static size_t sqlparser_patch_identifier_token_end(
	const sqlparser_handle_t *handle,
	size_t start);
static size_t sqlparser_patch_parser_identifier_token_end(
	const sqlparser_handle_t *handle,
	size_t start);
static PgQuery__Node *sqlparser_patch_new_insert_column_node(
	const char *name,
	int32_t location,
	sqlparser_error_t *out_error);
static sqlparser_status_t sqlparser_patch_render_merge_insert_cell_source_sql(
	const sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	char **out_sql,
	sqlparser_error_t *out_error);
static int sqlparser_patch_source_word_at(
	const char *sql,
	size_t length,
	size_t pos,
	const char *word);

static sqlparser_status_t sqlparser_patch_validate_expression_sql(
	sqlparser_handle_t *handle,
	size_t statement_index,
	const char *sql_text,
	const sqlparser_literal_value_t *literal,
	sqlparser_selector_kind_t selector_kind,
	int raw_plain_verified,
	int *in_out_preserves_ordinals,
	sqlparser_error_t *out_error);

static sqlparser_status_t sqlparser_patch_merge_insert_clause(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	PgQuery__MergeStmt **out_merge_stmt,
	PgQuery__MergeWhenClause **out_clause,
	sqlparser_error_t *out_error)
{
	PgQuery__MergeStmt *merge_stmt;
	PgQuery__Node *when_node;
	sqlparser_status_t status;

	if (handle == NULL || selector == NULL || out_clause == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT selector arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (out_merge_stmt != NULL) {
		*out_merge_stmt = NULL;
	}
	*out_clause = NULL;
	merge_stmt = NULL;
	status = sqlparser_get_merge_stmt_by_dml_index(
		handle,
		selector->statement_index,
		selector->row_index,
		&merge_stmt,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (merge_stmt == NULL ||
	    selector->item_index >= merge_stmt->n_merge_when_clauses) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE WHEN index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (merge_stmt->merge_when_clauses == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INTERNAL_ERROR,
			"MERGE WHEN list is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	when_node = merge_stmt->merge_when_clauses[selector->item_index];
	if (when_node == NULL ||
	    when_node->node_case !=
		    PG_QUERY__NODE__NODE_MERGE_WHEN_CLAUSE ||
	    when_node->merge_when_clause == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INTERNAL_ERROR,
			"MERGE WHEN node is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	if (when_node->merge_when_clause->command_type !=
	    PG_QUERY__CMD_TYPE__CMD_INSERT) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT selector does not target an INSERT action");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (out_merge_stmt != NULL) {
		*out_merge_stmt = merge_stmt;
	}
	*out_clause = when_node->merge_when_clause;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_parse_selector(
	const char *selector_text,
	sqlparser_selector_t *selector,
	sqlparser_error_t *out_error)
{
	if (selector_text == NULL || selector_text[0] == '\0') {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"patch selector must not be NULL or empty");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	return sqlparser_selector_parse(selector_text, selector, out_error);
}

/* Successful INSERT_CELL selectors dominate string-only batches. Keep this
 * private recognizer deliberately exact: it writes nothing on a mismatch, so
 * the general parser retains every error, partial-output and overflow rule. */
static int sqlparser_patch_parse_insert_cell_selector(
    const char *text, sqlparser_selector_t *selector)
{
    size_t values[3], index;
    const unsigned char *cursor;

#ifdef SQLPARSER_DISABLE_BATCH_SELECTOR_FAST_PATH
    (void)text; (void)selector;
    return 0;
#endif
    if (text == NULL || strncmp(text, "stmt", 4U) != 0) return 0;
    cursor = (const unsigned char *)text + 4U;
    for (index = 0U; index < 3U; index++) {
        size_t value = 0U;
        if (*cursor++ != '[') return 0;
        if (*cursor < '0' || *cursor > '9') return 0;
        do {
            unsigned digit = (unsigned)(*cursor++ - '0');
            if (value > (SIZE_MAX - digit) / 10U) return 0;
            value = value * 10U + digit;
        } while (*cursor >= '0' && *cursor <= '9');
        if (*cursor++ != ']') return 0;
        values[index] = value;
        if (index == 0U) {
            if (strncmp((const char *)cursor, ".insert_cell", 12U) != 0) return 0;
            cursor += 12U;
        }
    }
    if (*cursor != '\0') return 0;
    memset(selector, 0, sizeof(*selector));
    selector->kind = SQLPARSER_SELECTOR_KIND_INSERT_CELL;
    selector->statement_index = values[0];
    selector->row_index = values[1];
    selector->column_index = values[2];
    return 1;
}

static sqlparser_status_t sqlparser_patch_source_offset(
	const sqlparser_handle_t *handle,
	int32_t parser_location,
	size_t *out_offset,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const sqlparser_identifier_origin_map_t *origins;
	sqlparser_identifier_origin_t origin;
	size_t parser_end;
	size_t parser_start;
	size_t source_end;
	sqlparser_status_t status;

	*out_supported = 0;
	if (parser_location < 0) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_identifier_origins_for_handle(
		handle,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (sqlparser_identifier_origin_map_lookup(
		    origins,
		    (size_t)parser_location,
		    1U,
		    &origin) == SQLPARSER_IDENTIFIER_ORIGIN_SOURCE &&
	    origin.source_length > 0U &&
	    origin.source_offset < handle->sql_len) {
		*out_offset = origin.source_offset;
		*out_supported = 1;
		return SQLPARSER_STATUS_OK;
	}
	parser_start = (size_t)parser_location;
	if ((!sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	     !sqlparser_dialect_is_oracle_or_dameng_compatible(
		     handle->dialect)) ||
	    parser_start >= handle->parser_sql_len ||
	    handle->parser_sql[parser_start] != '"') {
		return SQLPARSER_STATUS_OK;
	}
	parser_end = sqlparser_patch_parser_identifier_token_end(
		handle,
		parser_start);
	if (parser_end <= parser_start || parser_end > handle->parser_sql_len ||
	    sqlparser_identifier_origin_map_lookup(
		    origins,
		    parser_start,
		    parser_end - parser_start,
		    &origin) != SQLPARSER_IDENTIFIER_ORIGIN_SOURCE ||
	    origin.source_length == 0U ||
	    origin.source_offset >= handle->sql_len ||
	    origin.source_length > handle->sql_len - origin.source_offset) {
		return SQLPARSER_STATUS_OK;
	}
	source_end = origin.source_offset + origin.source_length;
	if ((handle->sql[origin.source_offset] != '[' &&
	     handle->sql[origin.source_offset] != '"') ||
	    sqlparser_patch_identifier_token_end(
		    handle,
		    origin.source_offset) != source_end) {
		return SQLPARSER_STATUS_OK;
	}
	*out_offset = origin.source_offset;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_identifier_quote_at(
	const sqlparser_handle_t *handle,
	size_t start)
{
	if (start >= handle->sql_len) {
		return 0;
	}
	if (handle->sql[start] == '`') {
		return sqlparser_dialect_is_mysql_compatible(handle->dialect);
	}
	if (handle->sql[start] == '[') {
		return sqlparser_dialect_is_sqlserver_compatible(handle->dialect);
	}
	if (handle->sql[start] != '"' ||
	    sqlparser_dialect_is_mysql_compatible(handle->dialect)) {
		return 0;
	}
	return start < 2U || handle->sql[start - 1U] != '&' ||
	       (handle->sql[start - 2U] != 'U' &&
		handle->sql[start - 2U] != 'u');
}

static size_t sqlparser_patch_delimited_span_end(
	const sqlparser_handle_t *handle,
	size_t start)
{
	char close_quote;
	size_t end;

	if (start >= handle->sql_len ||
	    (handle->sql[start] != '`' && handle->sql[start] != '[')) {
		return start;
	}
	close_quote = handle->sql[start] == '[' ? ']' : '`';
	end = start + 1U;
	while (end < handle->sql_len) {
		if (handle->sql[end] != close_quote) {
			end++;
			continue;
		}
		if (end + 1U < handle->sql_len &&
		    handle->sql[end + 1U] == close_quote) {
			end += 2U;
			continue;
		}
		return end + 1U;
	}
	return end;
}

static size_t sqlparser_patch_identifier_token_end(
	const sqlparser_handle_t *handle,
	size_t start)
{
	size_t end;

	if (start >= handle->sql_len) {
		return start;
	}
	if (sqlparser_patch_identifier_quote_at(handle, start)) {
		end = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			start);
		return end > start && end <= handle->sql_len ? end : start;
	}
	end = start;
	while (end < handle->sql_len &&
	       sqlparser_public_char_is_ident(
		       (unsigned char)handle->sql[end])) {
		end++;
	}
	return end;
}

static int sqlparser_patch_sqlserver_json_value_column(
	ProtobufCMessage *message)
{
	PgQuery__JsonFuncExpr *json;

	json = (PgQuery__JsonFuncExpr *)message;
	return json != NULL &&
		json->op == PG_QUERY__JSON_EXPR_OP__JSON_VALUE_OP &&
		json->context_item != NULL &&
		json->context_item->raw_expr != NULL &&
		json->context_item->raw_expr->node_case ==
			PG_QUERY__NODE__NODE_COLUMN_REF &&
		json->context_item->raw_expr->column_ref != NULL;
}

static int sqlparser_patch_sqlserver_control_surface_eligible(
	const sqlparser_handle_t *handle,
	size_t statement_index)
{
	const PgQuery__RawStmt *raw_stmt;
	const sqlparser_control_unit_t *unit;

	if (handle == NULL || handle->control == NULL || handle->ast == NULL ||
	    statement_index >= handle->control->unit_count) {
		return 0;
	}
	unit = &handle->control->units[statement_index];
	if (unit->source_length == 0U ||
	    unit->source_offset > handle->sql_len ||
	    unit->source_length > handle->sql_len - unit->source_offset ||
	    unit->ast_statement_index >= handle->ast->n_stmts ||
	    handle->ast->stmts == NULL) {
		return 0;
	}
	raw_stmt = handle->ast->stmts[unit->ast_statement_index];
	if (raw_stmt == NULL || raw_stmt->stmt == NULL) {
		return 0;
	}
	if (unit->kind == SQLPARSER_CONTROL_UNIT_CONDITION) {
		return raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_SELECT_STMT;
	}
	return unit->kind == SQLPARSER_CONTROL_UNIT_STATEMENT &&
	       (raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_SELECT_STMT ||
		raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_INSERT_STMT ||
		raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_UPDATE_STMT ||
		raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_DELETE_STMT ||
		raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_MERGE_STMT ||
		raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_INDEX_STMT ||
		raw_stmt->stmt->node_case ==
			PG_QUERY__NODE__NODE_TRUNCATE_STMT);
}

static int sqlparser_patch_control_surface_span_is_local(
	const sqlparser_handle_t *handle,
	size_t statement_index,
	size_t source_start,
	size_t source_end)
{
	const sqlparser_control_unit_t *unit;
	size_t unit_end;

	if (handle == NULL || handle->control == NULL) {
		return 1;
	}
	if (statement_index >= handle->control->unit_count ||
	    source_start > source_end) {
		return 0;
	}
	unit = &handle->control->units[statement_index];
	if (unit->source_offset > handle->sql_len ||
	    unit->source_length > handle->sql_len - unit->source_offset) {
		return 0;
	}
	unit_end = unit->source_offset + unit->source_length;
	return source_start >= unit->source_offset &&
	       source_end <= unit_end;
}

static int sqlparser_patch_sqlserver_merge_surface_eligible(
	const sqlparser_handle_t *handle,
	const PgQuery__MergeStmt *merge)
{
	const PgQuery__MergeWhenClause *when_clause;
	const PgQuery__Node *when_node;
	size_t ast_target_count;
	size_t cursor;
	size_t depth;
	size_t not_matched_target_count;
	size_t index;
	size_t pos;
	size_t skipped;
	size_t update_count;

	if (handle == NULL || merge == NULL || merge->with_clause != NULL ||
	    merge->n_merge_when_clauses < 2U ||
	    merge->merge_when_clauses == NULL) {
		return 0;
	}
	ast_target_count = 0U;
	update_count = 0U;
	for (index = 0U; index < merge->n_merge_when_clauses; index++) {
		when_node = merge->merge_when_clauses[index];
		if (when_node == NULL ||
		    when_node->node_case !=
			    PG_QUERY__NODE__NODE_MERGE_WHEN_CLAUSE ||
		    when_node->merge_when_clause == NULL) {
			return 0;
		}
		when_clause = when_node->merge_when_clause;
		if (when_clause->match_kind ==
		    PG_QUERY__MERGE_MATCH_KIND__MERGE_WHEN_NOT_MATCHED_BY_TARGET) {
			ast_target_count++;
		}
		if (when_clause->command_type == PG_QUERY__CMD_TYPE__CMD_UPDATE) {
			update_count++;
		}
	}
	if (ast_target_count == 0U || update_count != 1U) {
		return 0;
	}

	depth = 0U;
	not_matched_target_count = 0U;
	pos = 0U;
	while (pos < handle->sql_len) {
		if (sqlparser_public_comment_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			return 0;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > handle->sql_len) {
				return 0;
			}
			pos = skipped;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
			pos++;
			continue;
		}
		if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				return 0;
			}
			depth--;
			pos++;
			continue;
		}
		if (depth != 0U ||
		    !sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "when")) {
			pos++;
			continue;
		}
		cursor = pos + 4U;
		while (cursor < handle->sql_len &&
		       isspace((unsigned char)handle->sql[cursor])) {
			cursor++;
		}
		if (!sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    cursor,
			    "not")) {
			pos++;
			continue;
		}
		cursor += 3U;
		while (cursor < handle->sql_len &&
		       isspace((unsigned char)handle->sql[cursor])) {
			cursor++;
		}
		if (!sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    cursor,
			    "matched")) {
			pos++;
			continue;
		}
		cursor += 7U;
		while (cursor < handle->sql_len &&
		       isspace((unsigned char)handle->sql[cursor])) {
			cursor++;
		}
		if (!sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    cursor,
			    "by")) {
			not_matched_target_count++;
			pos = cursor;
			continue;
		}
		cursor += 2U;
		while (cursor < handle->sql_len &&
		       isspace((unsigned char)handle->sql[cursor])) {
			cursor++;
		}
		if (!sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    cursor,
			    "target")) {
			pos++;
			continue;
		}
		not_matched_target_count++;
		pos = cursor + 6U;
	}
	return depth == 0U &&
	       not_matched_target_count == ast_target_count;
}

static int sqlparser_patch_sqlserver_update_surface_eligible(
	const sqlparser_handle_t *handle,
	const PgQuery__UpdateStmt *update)
{
	const PgQuery__JoinExpr *join;
	const PgQuery__Node *from_node;
	const PgQuery__Node *target;
	size_t cursor;
	size_t depth;
	size_t index;
	size_t inner_join_count;
	size_t pos;
	size_t skipped;

	if (handle == NULL || update == NULL || update->relation == NULL ||
	    update->with_clause != NULL || update->where_clause == NULL ||
	    update->n_returning_list != 0U || update->n_target_list == 0U ||
	    update->target_list == NULL || update->n_from_clause != 1U ||
	    update->from_clause == NULL || update->from_clause[0] == NULL) {
		return 0;
	}
	for (index = 0U; index < update->n_target_list; index++) {
		target = update->target_list[index];
		if (target == NULL ||
		    target->node_case != PG_QUERY__NODE__NODE_RES_TARGET ||
		    target->res_target == NULL || target->res_target->val == NULL) {
			return 0;
		}
	}
	from_node = update->from_clause[0];
	if (from_node->node_case != PG_QUERY__NODE__NODE_JOIN_EXPR ||
	    from_node->join_expr == NULL) {
		return 0;
	}
	join = from_node->join_expr;
	if (join->jointype != PG_QUERY__JOIN_TYPE__JOIN_INNER ||
	    join->is_natural || join->larg == NULL || join->rarg == NULL ||
	    join->larg->node_case != PG_QUERY__NODE__NODE_RANGE_VAR ||
	    join->larg->range_var == NULL ||
	    join->rarg->node_case != PG_QUERY__NODE__NODE_RANGE_VAR ||
	    join->rarg->range_var == NULL || join->quals == NULL ||
	    join->n_using_clause != 0U || join->join_using_alias != NULL ||
	    join->alias != NULL) {
		return 0;
	}

	depth = 0U;
	inner_join_count = 0U;
	pos = 0U;
	while (pos < handle->sql_len) {
		if (sqlparser_public_comment_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			return 0;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > handle->sql_len) {
				return 0;
			}
			pos = skipped;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
			pos++;
			continue;
		}
		if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				return 0;
			}
			depth--;
			pos++;
			continue;
		}
		if (depth != 0U ||
		    !sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "inner")) {
			pos++;
			continue;
		}
		cursor = pos + 5U;
		while (cursor < handle->sql_len &&
		       isspace((unsigned char)handle->sql[cursor])) {
			cursor++;
		}
		if (cursor == pos + 5U ||
		    !sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    cursor,
			    "join")) {
			pos++;
			continue;
		}
		inner_join_count++;
		pos = cursor + 4U;
	}
	return depth == 0U && inner_join_count == 1U;
}

static int sqlparser_patch_insert_values_shape(
	const PgQuery__InsertStmt *insert)
{
	const PgQuery__Node *item;
	const PgQuery__SelectStmt *values;
	size_t index;

	if (insert == NULL || insert->relation == NULL ||
	    insert->n_cols == 0U || insert->cols == NULL ||
	    insert->select_stmt == NULL ||
	    insert->select_stmt->node_case != PG_QUERY__NODE__NODE_SELECT_STMT ||
	    insert->select_stmt->select_stmt == NULL) {
		return 0;
	}
	values = insert->select_stmt->select_stmt;
	if (values->n_values_lists == 0U || values->values_lists == NULL) {
		return 0;
	}
	for (index = 0U; index < insert->n_cols; index++) {
		item = insert->cols[index];
		if (item == NULL ||
		    item->node_case != PG_QUERY__NODE__NODE_RES_TARGET ||
		    item->res_target == NULL || item->res_target->name == NULL ||
		    item->res_target->name[0] == '\0') {
			return 0;
		}
	}
	for (index = 0U; index < values->n_values_lists; index++) {
		item = values->values_lists[index];
		if (item == NULL || item->node_case != PG_QUERY__NODE__NODE_LIST ||
		    item->list == NULL || item->list->n_items != insert->n_cols ||
		    (item->list->n_items > 0U && item->list->items == NULL)) {
			return 0;
		}
	}
	return 1;
}

static int sqlparser_patch_simple_insert_values_shape(
	const PgQuery__InsertStmt *insert)
{
	const PgQuery__SelectStmt *values;

	if (!sqlparser_patch_insert_values_shape(insert) ||
	    insert->with_clause != NULL || insert->on_conflict_clause != NULL ||
	    insert->override !=
		    PG_QUERY__OVERRIDING_KIND__OVERRIDING_NOT_SET) {
		return 0;
	}
	values = insert->select_stmt->select_stmt;
	if (values->n_distinct_clause != 0U || values->into_clause != NULL ||
	    values->n_target_list != 0U || values->n_from_clause != 0U ||
	    values->where_clause != NULL || values->n_group_clause != 0U ||
	    values->group_distinct || values->having_clause != NULL ||
	    values->n_window_clause != 0U || values->n_sort_clause != 0U ||
	    values->limit_offset != NULL || values->limit_count != NULL ||
	    values->n_locking_clause != 0U || values->with_clause != NULL ||
	    (values->op != PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED &&
	     values->op != PG_QUERY__SET_OPERATION__SETOP_NONE) ||
	    values->larg != NULL || values->rarg != NULL) {
		return 0;
	}
	return 1;
}

static int sqlparser_patch_sqlserver_simple_insert_surface_eligible(
	const sqlparser_handle_t *handle,
	const PgQuery__InsertStmt *insert)
{
	return insert != NULL && insert->n_returning_list == 0U &&
		sqlparser_patch_simple_insert_values_shape(insert) &&
		sqlparser_dialect_dml_result_count(handle, 0U) == 0U;
}

typedef struct {
	int single_insert;
	/* 0 = unknown, 1 = ineligible, 2 = eligible for this immutable run. */
	int insert_batch;
} sqlparser_patch_sqlserver_surface_cache_t;

static int sqlparser_patch_sqlserver_batch_scalar(const PgQuery__Node *node,
	size_t source_length)
{
	const PgQuery__AConst *constant;
	const PgQuery__SQLValueFunction *function;

	if (node == NULL) return 0;
	if (node->node_case == PG_QUERY__NODE__NODE_SQLVALUE_FUNCTION) {
		function = node->sqlvalue_function;
		if (function == NULL || function->xpr != NULL || function->type != 0U ||
		    function->typmod != -1 || function->location < 0 ||
		    (size_t)function->location >= source_length)
			return 0;
		switch (function->op) {
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_CURRENT_DATE:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_CURRENT_TIME:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_CURRENT_TIMESTAMP:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_LOCALTIME:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_LOCALTIMESTAMP:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_CURRENT_ROLE:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_CURRENT_USER:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_USER:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_SESSION_USER:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_CURRENT_CATALOG:
			case PG_QUERY__SQLVALUE_FUNCTION_OP__SVFOP_CURRENT_SCHEMA:
				return 1;
			default:
				return 0;
		}
	}
	if (node->node_case != PG_QUERY__NODE__NODE_A_CONST ||
	    (constant = node->a_const) == NULL || constant->isnull ||
	    constant->location < 0 || (size_t)constant->location >= source_length) return 0;
	switch (constant->val_case) {
		case PG_QUERY__A__CONST__VAL_IVAL:
			return constant->ival != NULL;
		case PG_QUERY__A__CONST__VAL_SVAL:
			return constant->sval != NULL && constant->sval->sval != NULL;
		case PG_QUERY__A__CONST__VAL_FVAL:
			return constant->fval != NULL && constant->fval->fval != NULL;
		default:
			return 0;
	}
}

/* This proves only eligibility for deferred source edits, never a native or
 * wire commit. The caller owns a surface-complete, immutable planning run;
 * every source span, replacement and limit still uses the ordinary planner,
 * and the run ends with an ordinary full reparse. Proving every statement
 * once makes one allocation-free cache sufficient for any selector order. */
static int sqlparser_patch_sqlserver_insert_batch_surface_eligible(
	const sqlparser_handle_t *handle)
{
	size_t statement, row, column;

	if (handle == NULL || handle->failed || handle->control != NULL || handle->ast == NULL ||
	    !sqlparser_dialect_is_sqlserver_compatible(handle->dialect) ||
	    handle->dialect_ops != sqlparser_dialect_get_ops(handle->dialect) ||
	    handle->ast->n_stmts < 2U || handle->ast->stmts == NULL ||
	    handle->statement_count != handle->ast->n_stmts ||
	    handle->sql == NULL || handle->parser_sql == NULL ||
	    handle->sql_len > INT32_MAX ||
	    handle->sql_len != handle->parser_sql_len ||
	    memcmp(handle->sql, handle->parser_sql, handle->sql_len + 1U) != 0)
		return 0;
	for (statement = 0U; statement < handle->ast->n_stmts; statement++) {
		const PgQuery__RawStmt *raw = handle->ast->stmts[statement];
		const PgQuery__InsertStmt *insert;
		const PgQuery__SelectStmt *values;

		if (raw == NULL || raw->stmt == NULL || raw->stmt_location < 0 || raw->stmt_len < 0 ||
		    (size_t)raw->stmt_location > handle->sql_len ||
		    (size_t)raw->stmt_len > handle->sql_len - (size_t)raw->stmt_location ||
		    raw->stmt->node_case != PG_QUERY__NODE__NODE_INSERT_STMT ||
		    (insert = raw->stmt->insert_stmt) == NULL ||
		    insert->n_returning_list != 0U || insert->returning_list != NULL ||
		    !sqlparser_patch_simple_insert_values_shape(insert) ||
		    insert->relation->alias != NULL ||
		    sqlparser_dialect_dml_result_count(handle, statement) != 0U)
			return 0;
		for (column = 0U; column < insert->n_cols; column++) {
			const PgQuery__ResTarget *target = insert->cols[column]->res_target;
			if (target->val != NULL || target->n_indirection != 0U || target->indirection != NULL)
				return 0;
		}
		values = insert->select_stmt->select_stmt;
		for (row = 0U; row < values->n_values_lists; row++) {
			const PgQuery__List *cells = values->values_lists[row]->list;
			for (column = 0U; column < cells->n_items; column++)
				if (!sqlparser_patch_sqlserver_batch_scalar(cells->items[column], handle->sql_len))
					return 0;
		}
	}
	return 1;
}

static int sqlparser_patch_sqlserver_insert_output_surface_eligible(
	const sqlparser_handle_t *handle,
	const PgQuery__InsertStmt *insert)
{
	const PgQuery__Node *item;
	sqlparser_dialect_dml_result_channel_t channel;
	sqlparser_dialect_dml_result_dml_t dml;
	size_t depth;
	size_t index;
	size_t output_count;
	size_t pos;
	size_t skipped;
	size_t target_offset;
	size_t values_count;

	if (insert == NULL || insert->n_returning_list == 0U ||
	    insert->returning_list == NULL ||
	    !sqlparser_patch_simple_insert_values_shape(insert)) {
		return 0;
	}
	for (index = 0U; index < insert->n_returning_list; index++) {
		item = insert->returning_list[index];
		if (item == NULL ||
		    item->node_case != PG_QUERY__NODE__NODE_RES_TARGET ||
		    item->res_target == NULL || item->res_target->val == NULL) {
			return 0;
		}
	}
	if (sqlparser_dialect_dml_result_count(handle, 0U) != 1U ||
	    !sqlparser_dialect_dml_result_dml_at(handle, 0U, 0U, &dml) ||
	    dml.kind != SQLPARSER_GRAPH_DML_INSERT ||
	    dml.channel_count == 0U || dml.has_parent) {
		return 0;
	}
	target_offset = 0U;
	for (index = 0U; index < dml.channel_count; index++) {
		if (!sqlparser_dialect_dml_result_channel_at(
			    handle,
			    0U,
			    0U,
			    index,
			    &channel) ||
		    channel.target_offset != target_offset ||
		    channel.target_count == 0U ||
		    channel.target_count >
			    insert->n_returning_list - target_offset ||
		    (channel.kind == SQLPARSER_GRAPH_DML_RESULT_CLIENT &&
		     ((channel.sink_sql != NULL && channel.sink_sql[0] != '\0') ||
		      channel.sink_column_count != 0U)) ||
		    (channel.kind == SQLPARSER_GRAPH_DML_RESULT_SINK &&
		     (channel.sink_sql == NULL || channel.sink_sql[0] == '\0')) ||
		    (channel.kind != SQLPARSER_GRAPH_DML_RESULT_CLIENT &&
		     channel.kind != SQLPARSER_GRAPH_DML_RESULT_SINK)) {
			return 0;
		}
		target_offset += channel.target_count;
	}
	if (target_offset != insert->n_returning_list) {
		return 0;
	}

	depth = 0U;
	output_count = 0U;
	values_count = 0U;
	pos = 0U;
	while (pos < handle->sql_len) {
		if (sqlparser_public_comment_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			if ((handle->sql[pos] == '/' &&
			     handle->sql[pos + 1U] == '*' &&
			     (handle->sql[pos + 2U] == '+' ||
			      handle->sql[pos + 2U] == '!')) ||
			    (handle->sql[pos] == '-' &&
			     handle->sql[pos + 1U] == '-' &&
			     handle->sql[pos + 2U] == '+')) {
				return 0;
			}
			skipped = sqlparser_public_skip_quoted_or_comment(
				handle->dialect,
				handle->sql,
				pos);
			if (skipped <= pos || skipped > handle->sql_len) {
				return 0;
			}
			pos = skipped;
			continue;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > handle->sql_len) {
				return 0;
			}
			pos = skipped;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
			pos++;
			continue;
		}
		if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				return 0;
			}
			depth--;
			pos++;
			continue;
		}
		if (depth == 0U &&
		    sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "output")) {
			output_count++;
			pos += 6U;
			continue;
		}
		if (depth == 0U &&
		    sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "values")) {
			values_count++;
			pos += 6U;
			continue;
		}
		pos++;
	}
	return depth == 0U && output_count == dml.channel_count &&
	       values_count == 1U;
}

static int sqlparser_patch_sqlserver_transaction_batch_surface_eligible(
	const sqlparser_handle_t *handle)
{
	const PgQuery__RawStmt *raw_stmt;
	const PgQuery__TransactionStmt *transaction;
	size_t index;
	size_t pos;
	size_t skipped;

	if (handle == NULL || handle->ast == NULL ||
	    handle->ast->n_stmts < 3U || handle->ast->stmts == NULL) {
		return 0;
	}
	for (index = 0U; index < handle->ast->n_stmts; index++) {
		raw_stmt = handle->ast->stmts[index];
		if (raw_stmt == NULL || raw_stmt->stmt == NULL) {
			return 0;
		}
		if (index > 0U && index + 1U < handle->ast->n_stmts) {
			if (raw_stmt->stmt->node_case !=
			    PG_QUERY__NODE__NODE_UPDATE_STMT) {
				return 0;
			}
			continue;
		}
		if (raw_stmt->stmt->node_case !=
			    PG_QUERY__NODE__NODE_TRANSACTION_STMT ||
		    raw_stmt->stmt->transaction_stmt == NULL) {
			return 0;
		}
		transaction = raw_stmt->stmt->transaction_stmt;
		if (transaction->n_options != 0U || transaction->chain ||
		    (transaction->savepoint_name != NULL &&
		     transaction->savepoint_name[0] != '\0') ||
		    (transaction->gid != NULL && transaction->gid[0] != '\0') ||
		    (index == 0U &&
		     transaction->kind !=
			     PG_QUERY__TRANSACTION_STMT_KIND__TRANS_STMT_BEGIN &&
		     transaction->kind !=
			     PG_QUERY__TRANSACTION_STMT_KIND__TRANS_STMT_START) ||
		    (index + 1U == handle->ast->n_stmts &&
		     transaction->kind !=
			     PG_QUERY__TRANSACTION_STMT_KIND__TRANS_STMT_COMMIT &&
		     transaction->kind !=
			     PG_QUERY__TRANSACTION_STMT_KIND__TRANS_STMT_ROLLBACK)) {
			return 0;
		}
	}

	pos = 0U;
	while (pos < handle->sql_len) {
		if (sqlparser_public_comment_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			return 0;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > handle->sql_len) {
				return 0;
			}
			pos = skipped;
		} else {
			pos++;
		}
	}
	return 1;
}

static sqlparser_status_t sqlparser_patch_sqlserver_surface_eligible(
	sqlparser_handle_t *handle,
	size_t statement_index,
	int *out_eligible,
	sqlparser_error_t *out_error)
{
	const PgQuery__RawStmt *raw_stmt;
	const PgQuery__SelectStmt *stmt;
	ProtobufCMessage *json_value;
	size_t pos;
	size_t skipped;
	sqlparser_status_t status;
	int comment_seen;
	int nested_set_operation;
	int odbc_function_seen;

	if (out_eligible == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"SQL Server surface eligibility output is invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_eligible = 0;
	if (handle == NULL || handle->sql == NULL ||
	    !sqlparser_dialect_is_sqlserver_compatible(handle->dialect) ||
	    handle->control != NULL || handle->ast == NULL ||
	    handle->statement_count != handle->ast->n_stmts ||
	    handle->ast->n_stmts == 0U ||
	    handle->ast->stmts == NULL ||
	    statement_index >= handle->ast->n_stmts ||
	    handle->ast->stmts[statement_index] == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	raw_stmt = handle->ast->stmts[statement_index];
	if (raw_stmt->stmt != NULL &&
	    (raw_stmt->stmt->node_case ==
		     PG_QUERY__NODE__NODE_INDEX_STMT ||
	     raw_stmt->stmt->node_case ==
		     PG_QUERY__NODE__NODE_TRUNCATE_STMT)) {
		*out_eligible = 1;
		return SQLPARSER_STATUS_OK;
	}
	if (handle->ast->n_stmts != 1U) {
		*out_eligible =
			sqlparser_patch_sqlserver_transaction_batch_surface_eligible(
				handle);
		return SQLPARSER_STATUS_OK;
	}
	odbc_function_seen = sqlparser_sqlserver_state_has_odbc_function(
		handle->dialect_state,
		0U);
	if (raw_stmt->stmt != NULL &&
	    raw_stmt->stmt->node_case == PG_QUERY__NODE__NODE_MERGE_STMT &&
	    raw_stmt->stmt->merge_stmt != NULL) {
		*out_eligible =
			sqlparser_patch_sqlserver_merge_surface_eligible(
				handle,
				raw_stmt->stmt->merge_stmt);
		return SQLPARSER_STATUS_OK;
	}
	if (raw_stmt->stmt != NULL &&
	    raw_stmt->stmt->node_case == PG_QUERY__NODE__NODE_INSERT_STMT &&
	    raw_stmt->stmt->insert_stmt != NULL) {
		if (raw_stmt->stmt->insert_stmt->n_returning_list == 0U) {
			*out_eligible =
				sqlparser_patch_sqlserver_simple_insert_surface_eligible(
					handle,
					raw_stmt->stmt->insert_stmt);
			return SQLPARSER_STATUS_OK;
		}
		*out_eligible =
			sqlparser_patch_sqlserver_insert_output_surface_eligible(
				handle,
				raw_stmt->stmt->insert_stmt);
		return SQLPARSER_STATUS_OK;
	}
	if (raw_stmt->stmt != NULL &&
	    raw_stmt->stmt->node_case == PG_QUERY__NODE__NODE_UPDATE_STMT &&
	    raw_stmt->stmt->update_stmt != NULL) {
		*out_eligible =
			sqlparser_patch_sqlserver_update_surface_eligible(
				handle,
				raw_stmt->stmt->update_stmt);
		return SQLPARSER_STATUS_OK;
	}
	if (raw_stmt->stmt == NULL ||
	    raw_stmt->stmt->node_case != PG_QUERY__NODE__NODE_SELECT_STMT ||
	    raw_stmt->stmt->select_stmt == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	stmt = raw_stmt->stmt->select_stmt;
	if (stmt->into_clause != NULL || stmt->with_clause != NULL ||
	    stmt->n_values_lists != 0U) {
		return SQLPARSER_STATUS_OK;
	}
	if (odbc_function_seen) {
		*out_eligible =
			(stmt->op ==
				 PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED ||
			 stmt->op == PG_QUERY__SET_OPERATION__SETOP_NONE) &&
			stmt->larg == NULL && stmt->rarg == NULL;
		return SQLPARSER_STATUS_OK;
	}
	nested_set_operation =
		stmt->op != PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED &&
		stmt->op != PG_QUERY__SET_OPERATION__SETOP_NONE &&
		stmt->larg != NULL && stmt->rarg != NULL &&
		((stmt->larg->op !=
			  PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED &&
		  stmt->larg->op != PG_QUERY__SET_OPERATION__SETOP_NONE) ||
		 (stmt->rarg->op !=
			  PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED &&
		  stmt->rarg->op != PG_QUERY__SET_OPERATION__SETOP_NONE));
	if (!nested_set_operation &&
	    ((stmt->op != PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED &&
	      stmt->op != PG_QUERY__SET_OPERATION__SETOP_NONE) ||
	     stmt->larg != NULL || stmt->rarg != NULL)) {
		return SQLPARSER_STATUS_OK;
	}
	comment_seen = 0;
	pos = 0U;
	while (pos < handle->sql_len) {
		if (sqlparser_public_comment_at(handle->dialect, handle->sql, pos)) {
			if ((handle->sql[pos] == '/' &&
			     handle->sql[pos + 1U] == '*' &&
			     (handle->sql[pos + 2U] == '+' ||
			      handle->sql[pos + 2U] == '!')) ||
			    (handle->sql[pos] == '-' &&
			     handle->sql[pos + 1U] == '-' &&
			     handle->sql[pos + 2U] == '+')) {
				return SQLPARSER_STATUS_OK;
			}
			skipped = sqlparser_public_skip_quoted_or_comment(
				handle->dialect,
				handle->sql,
				pos);
			if (skipped <= pos || skipped > handle->sql_len) {
				return SQLPARSER_STATUS_OK;
			}
			comment_seen = 1;
			pos = skipped;
			continue;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		pos = skipped > pos && skipped <= handle->sql_len ?
			skipped : pos + 1U;
	}
	if (nested_set_operation) {
		*out_eligible = !comment_seen;
		return SQLPARSER_STATUS_OK;
	}
	if (comment_seen) {
		*out_eligible = 1;
		return SQLPARSER_STATUS_OK;
	}
	if (handle->dialect == SQLPARSER_DIALECT_VASTBASE_SQLSERVER &&
	    stmt->connect_by_clause != NULL) {
		*out_eligible = 1;
		return SQLPARSER_STATUS_OK;
	}
	if (stmt->where_clause != NULL) {
		return SQLPARSER_STATUS_OK;
	}
	json_value = NULL;
	status = sqlparser_search_statement_messages(
		handle,
		0U,
		&pg_query__json_func_expr__descriptor,
		sqlparser_patch_sqlserver_json_value_column,
		1,
		0U,
		NULL,
		&json_value,
		out_error);
	if (status == SQLPARSER_STATUS_OK && json_value != NULL) {
		*out_eligible = 1;
	}
	return status;
}

static int sqlparser_patch_identifier_component_span(
	const sqlparser_handle_t *handle,
	size_t path_start,
	size_t component_index,
	size_t *out_start,
	size_t *out_end)
{
	size_t component;
	size_t end;
	size_t pos;

	pos = path_start;
	for (component = 0U; component <= component_index; component++) {
		end = sqlparser_patch_identifier_token_end(handle, pos);
		if (end <= pos) {
			return 0;
		}
		if (component == component_index) {
			*out_start = pos;
			*out_end = end;
			return 1;
		}
		pos = end;
		while (pos < handle->sql_len &&
		       isspace((unsigned char)handle->sql[pos])) {
			pos++;
		}
		if (pos >= handle->sql_len || handle->sql[pos] != '.') {
			return 0;
		}
		pos++;
		while (pos < handle->sql_len &&
		       isspace((unsigned char)handle->sql[pos])) {
			pos++;
		}
	}
	return 0;
}

static const char *sqlparser_patch_identifier_mutation_spelling(
	const sqlparser_handle_t *handle,
	char **slot)
{
	size_t index;

	for (index = 0U; index < handle->identifier_mutation_count; index++) {
		const sqlparser_identifier_mutation_t *mutation;

		mutation = &handle->identifier_mutations[index];
		if (mutation->slot == slot && mutation->spelling != NULL) {
			return mutation->spelling;
		}
	}
	return NULL;
}

static int sqlparser_patch_existing_surface_edit_matches(
	const sqlparser_surface_source_edits_t *edits,
	size_t source_start,
	size_t source_end,
	const char *spelling)
{
	size_t index;
	size_t spelling_length;

	if (edits == NULL || spelling == NULL) {
		return 0;
	}
	spelling_length = strlen(spelling);
	for (index = 0U; index < edits->count; index++) {
		const sqlparser_surface_source_edit_t *edit;

		edit = &edits->items[index];
		if (edit->source_start == source_start &&
		    edit->source_end == source_end &&
		    edit->replacement_length == spelling_length &&
		    memcmp(
			    edit->replacement,
			    spelling,
			    spelling_length) == 0) {
			return 1;
		}
	}
	return 0;
}

static sqlparser_status_t sqlparser_patch_identifier_component_matches(
	const sqlparser_handle_t *handle,
	int32_t location,
	size_t path_start,
	size_t component_index,
	char **slot,
	const char *value,
	const sqlparser_surface_source_edits_t *edits,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const char *mutation_spelling;
	char *spelling;
	sqlparser_status_t status;

	*out_supported = 0;
	if (value == NULL || value[0] == '\0' ||
	    !sqlparser_patch_identifier_component_span(
		    handle,
		    path_start,
		    component_index,
		    out_start,
		    out_end)) {
		return SQLPARSER_STATUS_OK;
	}
	spelling = NULL;
	status = sqlparser_resolve_identifier_component_spelling(
		handle,
		location,
		component_index,
		value,
		&spelling,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		if (status == SQLPARSER_STATUS_NO_MEMORY) {
			return status;
		}
		sqlparser_error_clear(out_error);
	} else {
		if (spelling != NULL &&
		    strlen(spelling) == *out_end - *out_start &&
		    memcmp(
			    handle->sql + *out_start,
			    spelling,
			    *out_end - *out_start) == 0) {
			*out_supported = 1;
		}
		free(spelling);
	}
	if (*out_supported) {
		return SQLPARSER_STATUS_OK;
	}
	mutation_spelling = sqlparser_patch_identifier_mutation_spelling(
		handle,
		slot);
	if (sqlparser_patch_existing_surface_edit_matches(
		    edits,
		    *out_start,
		    *out_end,
		    mutation_spelling)) {
		*out_supported = 1;
	}
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_identifier_token_value_matches(
	const sqlparser_handle_t *handle,
	size_t start,
	size_t end,
	const char *value,
	size_t value_length)
{
	char close_quote;
	size_t value_index;

	if (value == NULL || end <= start || end > handle->sql_len) {
		return 0;
	}
	close_quote = '\0';
	if (handle->sql[start] == '"' || handle->sql[start] == '`') {
		close_quote = handle->sql[start++];
	} else if (handle->sql[start] == '[') {
		start++;
		close_quote = ']';
	}
	if (close_quote == '\0') {
		if (value_length != end - start) {
			return 0;
		}
		for (value_index = 0U; start < end;
		     start++, value_index++) {
			if (tolower((unsigned char)handle->sql[start]) !=
			    tolower((unsigned char)value[value_index])) {
				return 0;
			}
		}
		return 1;
	}
	if (end <= start || handle->sql[end - 1U] != close_quote) {
		return 0;
	}
	end--;
	value_index = 0U;
	while (start < end) {
		char character;

		character = handle->sql[start++];
		if (character == close_quote && start < end &&
		    handle->sql[start] == close_quote) {
			start++;
		}
		if (value_index >= value_length ||
		    value[value_index] != character) {
			return 0;
		}
		value_index++;
	}
	return value_index == value_length;
}

static sqlparser_status_t sqlparser_patch_relation_source_span_search(
	const sqlparser_handle_t *handle,
	const char *const *parts,
	size_t component_count,
	size_t anchor,
	size_t *out_start,
	size_t *out_end,
	int *out_supported)
{
	size_t candidate;
	size_t component_end;
	size_t component_index;
	size_t component_start;
	size_t cursor;
	size_t found_end;
	size_t found_start;
	size_t match_count;
	size_t next_candidate;
	size_t part_lengths[3];
	size_t protected_end;
	int anchor_found;
	int identifier_candidate;
	int matched;

	*out_supported = 0;
	if (parts == NULL || component_count == 0U ||
	    component_count > sizeof(part_lengths) / sizeof(part_lengths[0])) {
		return SQLPARSER_STATUS_OK;
	}
	anchor_found = 0;
	match_count = 0U;
	found_start = 0U;
	found_end = 0U;
	for (component_index = 0U;
	     component_index < component_count;
	     component_index++) {
		part_lengths[component_index] = strlen(parts[component_index]);
	}
	for (candidate = 0U; candidate < handle->sql_len;
	     candidate = next_candidate) {
		protected_end = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			candidate);
		if (protected_end == candidate) {
			protected_end = sqlparser_patch_delimited_span_end(
				handle,
				candidate);
		}
		identifier_candidate = sqlparser_patch_identifier_quote_at(
			handle,
			candidate);
		if (protected_end > candidate) {
			next_candidate = protected_end;
			if (!identifier_candidate) {
				continue;
			}
		} else if (sqlparser_public_char_is_ident(
				   (unsigned char)handle->sql[candidate])) {
			next_candidate = sqlparser_patch_identifier_token_end(
				handle,
				candidate);
			if (next_candidate <= candidate) {
				next_candidate = candidate + 1U;
			}
		} else {
			next_candidate = candidate + 1U;
			continue;
		}
		if ((next_candidate < handle->sql_len &&
		     handle->sql[next_candidate] == '\'') ||
		    (next_candidate + 1U < handle->sql_len &&
		     handle->sql[next_candidate] == '&' &&
		     (handle->sql[next_candidate + 1U] == '\'' ||
		      handle->sql[next_candidate + 1U] == '"'))) {
			continue;
		}
		if (candidate > 0U &&
		    (sqlparser_public_char_is_ident(
			     (unsigned char)handle->sql[candidate - 1U]) ||
		     handle->sql[candidate - 1U] == ':' ||
		     handle->sql[candidate - 1U] == '@' ||
		     handle->sql[candidate - 1U] == '$')) {
			continue;
		}
		cursor = candidate;
		while (cursor > 0U &&
		       isspace((unsigned char)handle->sql[cursor - 1U])) {
			cursor--;
		}
		if (cursor > 0U && handle->sql[cursor - 1U] == '.') {
			continue;
		}
		matched = 1;
		for (component_index = 0U;
		     component_index < component_count;
		     component_index++) {
			if (!sqlparser_patch_identifier_component_span(
				    handle,
				    candidate,
				    component_index,
				    &component_start,
				    &component_end) ||
			    !sqlparser_patch_identifier_token_value_matches(
				    handle,
				    component_start,
				    component_end,
				    parts[component_index],
				    part_lengths[component_index])) {
				matched = 0;
				break;
			}
		}
		if (!matched) {
			continue;
		}
		cursor = component_end;
		while (cursor < handle->sql_len &&
		       isspace((unsigned char)handle->sql[cursor])) {
			cursor++;
		}
		if (cursor < handle->sql_len && handle->sql[cursor] == '.') {
			continue;
		}
		if (anchor >= candidate && anchor < component_end) {
			if (anchor_found) {
				return SQLPARSER_STATUS_OK;
			}
			anchor_found = 1;
			found_start = candidate;
			found_end = component_end;
		}
		match_count++;
		if (match_count == 1U) {
			found_start = candidate;
			found_end = component_end;
		}
	}
	if (anchor_found || match_count == 1U) {
		*out_start = found_start;
		*out_end = found_end;
		*out_supported = 1;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_relation_source_span(
	const sqlparser_handle_t *handle,
	PgQuery__RangeVar *relation,
	const sqlparser_surface_source_edits_t *edits,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const char *parts[3];
	char **slots[3];
	size_t component_end;
	size_t component_index;
	size_t component_start;
	size_t component_count;
	size_t cursor;
	size_t source_start;
	sqlparser_status_t status;
	int component_supported;
	int fast_supported;

	*out_supported = 0;
	if (relation == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	component_count = 0U;
	if (relation->catalogname != NULL && relation->catalogname[0] != '\0') {
		parts[component_count++] = relation->catalogname;
		slots[component_count - 1U] = &relation->catalogname;
	}
	if (relation->schemaname != NULL && relation->schemaname[0] != '\0') {
		parts[component_count++] = relation->schemaname;
		slots[component_count - 1U] = &relation->schemaname;
	}
	if (relation->relname != NULL && relation->relname[0] != '\0') {
		parts[component_count++] = relation->relname;
		slots[component_count - 1U] = &relation->relname;
	}
	if (component_count == 0U) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_source_offset(
		handle,
		relation->location,
		&source_start,
		&fast_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (!fast_supported) {
		if (sqlparser_dialect_is_sqlserver_compatible(handle->dialect)) {
			return SQLPARSER_STATUS_OK;
		}
		return sqlparser_patch_relation_source_span_search(
			handle,
			parts,
			component_count,
			SIZE_MAX,
			out_start,
			out_end,
			out_supported);
	}
	for (component_index = 0U;
	     component_index < component_count;
	     component_index++) {
		status = sqlparser_patch_identifier_component_matches(
			handle,
			relation->location,
			source_start,
			component_index,
			slots[component_index],
			parts[component_index],
			edits,
			&component_start,
			&component_end,
			&component_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !component_supported) {
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			if (sqlparser_dialect_is_sqlserver_compatible(
				    handle->dialect)) {
				return SQLPARSER_STATUS_OK;
			}
			return sqlparser_patch_relation_source_span_search(
				handle,
				parts,
				component_count,
				source_start,
				out_start,
				out_end,
				out_supported);
		}
	}
	cursor = component_end;
	while (cursor < handle->sql_len &&
	       isspace((unsigned char)handle->sql[cursor])) {
		cursor++;
	}
	if (cursor < handle->sql_len && handle->sql[cursor] == '.') {
		*out_supported = 0;
		return SQLPARSER_STATUS_OK;
	}
	*out_start = source_start;
	*out_end = component_end;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_column_qualifier_source_span(
	const sqlparser_handle_t *handle,
	PgQuery__ColumnRef *column_ref,
	const sqlparser_surface_source_edits_t *edits,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__Node *node;
	const char *value;
	size_t component_end;
	size_t component_index;
	size_t component_start;
	size_t cursor;
	size_t qualifier_count;
	size_t source_start;
	sqlparser_status_t status;
	int component_supported;
	int source_supported;

	*out_supported = 0;
	if (column_ref == NULL || column_ref->fields == NULL ||
	    column_ref->n_fields < 2U) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_source_offset(
		handle,
		column_ref->location,
		&source_start,
		&source_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !source_supported) {
		return status;
	}
	qualifier_count = column_ref->n_fields - 1U;
	for (component_index = 0U;
	     component_index < qualifier_count;
	     component_index++) {
		node = column_ref->fields[component_index];
		value = NULL;
		if (node == NULL ||
		    !sqlparser_node_string_value(node, &value) ||
		    value == NULL || value[0] == '\0') {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_identifier_component_matches(
			handle,
			column_ref->location,
			source_start,
			component_index,
			&node->string->sval,
			value,
			edits,
			&component_start,
			&component_end,
			&component_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !component_supported) {
			return status;
		}
	}
	cursor = component_end;
	while (cursor < handle->sql_len &&
	       isspace((unsigned char)handle->sql[cursor])) {
		cursor++;
	}
	if (cursor >= handle->sql_len || handle->sql[cursor] != '.') {
		return SQLPARSER_STATUS_OK;
	}
	*out_start = source_start;
	*out_end = component_end;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_assignment_qualifier_source_span(
	const sqlparser_handle_t *handle,
	PgQuery__RangeVar *relation,
	PgQuery__ResTarget *target,
	const sqlparser_surface_source_edits_t *edits,
	size_t *out_start,
	size_t *out_end,
	int *out_present,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__Node *node;
	char **slot;
	const char *value;
	size_t component_end;
	size_t component_index;
	size_t component_start;
	size_t cursor;
	size_t source_start;
	sqlparser_status_t status;
	int component_supported;
	int source_supported;

	*out_present = 0;
	*out_supported = 0;
	if (relation == NULL || relation->relname == NULL ||
	    relation->relname[0] == '\0' || target == NULL ||
	    target->name == NULL ||
	    target->name[0] == '\0') {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_source_offset(
		handle,
		target->location,
		&source_start,
		&source_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !source_supported) {
		return status;
	}
	if (target->n_indirection == 0U) {
		const char *mutation_spelling;
		size_t qualifier_end;
		size_t qualifier_start;
		int crossed_line;

		status = sqlparser_patch_identifier_component_matches(
			handle,
			target->location,
			source_start,
			0U,
			&target->name,
			target->name,
			edits,
			&component_start,
			&component_end,
			&component_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !component_supported) {
			return status;
		}
		cursor = component_start;
		crossed_line = 0;
		while (cursor > 0U &&
		       isspace((unsigned char)handle->sql[cursor - 1U])) {
			if (handle->sql[cursor - 1U] == '\n' ||
			    handle->sql[cursor - 1U] == '\r') {
				crossed_line = 1;
			}
			cursor--;
		}
		if (cursor == 0U || handle->sql[cursor - 1U] != '.') {
			if (crossed_line ||
			    (cursor > 0U &&
			     (handle->sql[cursor - 1U] == '/' ||
			      handle->sql[cursor - 1U] == '#' ||
			      handle->sql[cursor - 1U] == '\'' ||
			      handle->sql[cursor - 1U] == '"' ||
			      handle->sql[cursor - 1U] == '`' ||
			      handle->sql[cursor - 1U] == ']'))) {
				return SQLPARSER_STATUS_OK;
			}
			*out_supported = 1;
			return SQLPARSER_STATUS_OK;
		}
		cursor--;
		while (cursor > 0U &&
		       isspace((unsigned char)handle->sql[cursor - 1U])) {
			cursor--;
		}
		qualifier_end = cursor;
		if (qualifier_end == 0U) {
			return SQLPARSER_STATUS_OK;
		}
		if (handle->sql[qualifier_end - 1U] == '`') {
			qualifier_start = qualifier_end - 1U;
			while (qualifier_start > 0U) {
				qualifier_start--;
				if (handle->sql[qualifier_start] != '`') {
					continue;
				}
				if (qualifier_start > 0U &&
				    handle->sql[qualifier_start - 1U] == '`') {
					qualifier_start--;
					continue;
				}
				break;
			}
			if (handle->sql[qualifier_start] != '`') {
				return SQLPARSER_STATUS_OK;
			}
		} else {
			qualifier_start = qualifier_end;
			while (qualifier_start > 0U &&
			       sqlparser_public_char_is_ident(
				       (unsigned char)handle->sql[
					       qualifier_start - 1U])) {
				qualifier_start--;
			}
		}
		if (qualifier_start == qualifier_end ||
		    !sqlparser_patch_identifier_token_value_matches(
			    handle,
			    qualifier_start,
			    qualifier_end,
			    relation->relname,
			    strlen(relation->relname))) {
			mutation_spelling =
				sqlparser_patch_identifier_mutation_spelling(
					handle,
					&relation->relname);
			if (!sqlparser_patch_existing_surface_edit_matches(
				    edits,
				    qualifier_start,
				    qualifier_end,
				    mutation_spelling)) {
				return SQLPARSER_STATUS_OK;
			}
		}
		*out_start = qualifier_start;
		*out_end = qualifier_end;
		*out_present = 1;
		*out_supported = 1;
		return SQLPARSER_STATUS_OK;
	}
	if (target->indirection == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	for (component_index = 0U;
	     component_index < target->n_indirection;
	     component_index++) {
		value = target->name;
		slot = &target->name;
		if (component_index > 0U) {
			node = target->indirection[component_index - 1U];
			value = NULL;
			if (node == NULL ||
			    !sqlparser_node_string_value(node, &value)) {
				return SQLPARSER_STATUS_OK;
			}
			slot = &node->string->sval;
		}
		status = sqlparser_patch_identifier_component_matches(
			handle,
			target->location,
			source_start,
			component_index,
			slot,
			value,
			edits,
			&component_start,
			&component_end,
			&component_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !component_supported) {
			return status;
		}
	}
	cursor = component_end;
	while (cursor < handle->sql_len &&
	       isspace((unsigned char)handle->sql[cursor])) {
		cursor++;
	}
	if (cursor >= handle->sql_len || handle->sql[cursor] != '.') {
		return SQLPARSER_STATUS_OK;
	}
	*out_start = source_start;
	*out_end = component_end;
	*out_present = 1;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_surface_edit_insert_deduplicated(
	sqlparser_surface_source_edits_t *edits,
	size_t source_start,
	size_t source_end,
	const char *replacement,
	size_t replacement_length,
	char **owned_replacement,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	char *copy;
	size_t index;
	size_t end;

	*out_supported = 0;
	index = 0U;
	end = edits->count;
	/* Source-order batches append; preserve the general duplicate lookup. */
	if (end > 0U && edits->items[end - 1U].source_start < source_start)
		index = end;
	while (index < end) {
		size_t middle = index + (end - index) / 2U;
		if (edits->items[middle].source_start < source_start) index = middle + 1U;
		else end = middle;
	}
	if (index < edits->count && edits->items[index].source_start == source_start &&
	    edits->items[index].source_end == source_end) {
		sqlparser_surface_source_edit_t *edit;

		edit = &edits->items[index];
		if (edit->replacement_length == replacement_length &&
		    memcmp(
			    edit->replacement,
			    replacement,
			    replacement_length) == 0) {
			*out_supported = 1;
			return SQLPARSER_STATUS_OK;
		}
		copy = owned_replacement != NULL ? *owned_replacement :
			sqlparser_strndup(replacement, replacement_length);
		if (copy == NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_NO_MEMORY,
				"out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		free(edit->replacement);
		edit->replacement = copy;
		edit->replacement_length = replacement_length;
		if (owned_replacement != NULL) *owned_replacement = NULL;
		*out_supported = 1;
		return SQLPARSER_STATUS_OK;
	}
	if (owned_replacement != NULL) {
		return sqlparser_surface_source_edits_insert_owned(
			edits, source_start, source_end, owned_replacement,
			replacement_length, out_supported, out_error);
	}
	return sqlparser_surface_source_edits_insert(
		edits,
		source_start,
		source_end,
		replacement,
		replacement_length,
		out_supported,
		out_error);
}

/* The offsets remain relative to the current immutable source SQL. */
static sqlparser_status_t sqlparser_patch_batch_surface_edit(
	const sqlparser_handle_t *handle,
	sqlparser_surface_source_edits_t *edits,
	size_t start, size_t end,
	const char *replacement, size_t length,
	char **owned_replacement,
	size_t *in_out_sql_length,
	int fallback_on_limit,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	size_t left = 0U, right = edits->count;
	size_t old_length = end - start;
	size_t output_length;
	sqlparser_status_t status;

	*out_supported = 0;
	if (right > 0U && edits->items[right - 1U].source_start < start)
		left = right;
	while (left < right) {
		size_t middle = left + (right - left) / 2U;
		if (edits->items[middle].source_start < start) left = middle + 1U;
		else right = middle;
	}
	if (left < edits->count && edits->items[left].source_start == start &&
	    edits->items[left].source_end == end) old_length = edits->items[left].replacement_length;
	if (old_length > *in_out_sql_length || length > SIZE_MAX - (*in_out_sql_length - old_length)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "patch SQL is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	output_length = *in_out_sql_length - old_length + length;
	if (output_length > handle->limits.max_sql_bytes || output_length > handle->limits.max_output_bytes) {
		/* Native AST edits did not impose a per-edit SQL size limit. */
		if (fallback_on_limit) return SQLPARSER_STATUS_OK;
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "patch SQL exceeds configured byte limit");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	status = sqlparser_patch_surface_edit_insert_deduplicated(
		edits, start, end, replacement, length, owned_replacement, out_supported, out_error);
	if (status == SQLPARSER_STATUS_OK && *out_supported) *in_out_sql_length = output_length;
	return status;
}

static sqlparser_status_t
sqlparser_patch_mysql_quoted_column_source_span(
	const sqlparser_handle_t *handle,
	const PgQuery__ColumnRef *column_ref,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const sqlparser_identifier_origin_map_t *origins;
	sqlparser_identifier_origin_t origin;
	const char *value;
	size_t parser_end;
	size_t parser_start;
	size_t source_end;
	size_t source_start;
	sqlparser_status_t status;

	*out_supported = 0;
	if (!sqlparser_dialect_is_mysql_compatible(handle->dialect) ||
	    column_ref == NULL || column_ref->n_fields != 1U ||
	    column_ref->fields == NULL || column_ref->fields[0] == NULL ||
	    !sqlparser_node_string_value(column_ref->fields[0], &value) ||
	    value == NULL || value[0] == '\0' || column_ref->location < 0 ||
	    (size_t)column_ref->location >= handle->parser_sql_len) {
		return SQLPARSER_STATUS_OK;
	}
	parser_start = (size_t)column_ref->location;
	if (handle->parser_sql[parser_start] != '"') {
		return SQLPARSER_STATUS_OK;
	}
	parser_end = sqlparser_public_skip_quoted_or_comment(
		handle->dialect,
		handle->parser_sql,
		parser_start);
	if (parser_end <= parser_start || parser_end > handle->parser_sql_len) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_identifier_origins_for_handle(
		handle,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (sqlparser_identifier_origin_map_lookup(
		    origins,
		    parser_start,
		    parser_end - parser_start,
		    &origin) != SQLPARSER_IDENTIFIER_ORIGIN_SOURCE ||
	    origin.source_offset >= handle->sql_len ||
	    origin.source_length > handle->sql_len - origin.source_offset) {
		return SQLPARSER_STATUS_OK;
	}
	source_start = origin.source_offset;
	source_end = source_start + origin.source_length;
	if (handle->sql[source_start] != '`' ||
	    sqlparser_patch_identifier_token_end(handle, source_start) !=
		    source_end ||
	    !sqlparser_patch_identifier_token_value_matches(
		    handle,
		    source_start,
		    source_end,
		    value,
		    strlen(value))) {
		return SQLPARSER_STATUS_OK;
	}
	*out_start = source_start;
	*out_end = source_end;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static size_t sqlparser_patch_parser_identifier_token_end(
	const sqlparser_handle_t *handle,
	size_t start)
{
	size_t end;

	if (handle == NULL || start >= handle->parser_sql_len) {
		return start;
	}
	if (handle->parser_sql[start] != '"') {
		end = start;
		while (end < handle->parser_sql_len &&
		       sqlparser_public_char_is_ident(
			       (unsigned char)handle->parser_sql[end])) {
			end++;
		}
		return end;
	}
	end = start + 1U;
	while (end < handle->parser_sql_len) {
		if (handle->parser_sql[end] != '"') {
			end++;
			continue;
		}
		if (end + 1U < handle->parser_sql_len &&
		    handle->parser_sql[end + 1U] == '"') {
			end += 2U;
			continue;
		}
		return end + 1U;
	}
	return start;
}

static sqlparser_status_t
sqlparser_patch_mysql_generated_name_source_span(
	const sqlparser_handle_t *handle,
	size_t statement_index,
	const PgQuery__ColumnRef *column_ref,
	size_t component_index,
	const char *current_name,
	const char *replacement_sql,
	size_t *out_start,
	size_t *out_end,
	char **out_owned_replacement,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const sqlparser_identifier_origin_map_t *origins;
	const char *alias_prefix;
	const char *qualifier;
	char *spelling;
	size_t alias_length;
	size_t candidate_count;
	size_t parser_end;
	size_t parser_start;
	size_t position;
	size_t qualifier_length;
	size_t replacement_length;
	size_t source_end;
	size_t source_start;
	sqlparser_identifier_origin_t origin;
	sqlparser_identifier_origin_t source_origin;
	sqlparser_status_t status;

	*out_supported = 0;
	*out_owned_replacement = NULL;
	if (!sqlparser_dialect_is_mysql_compatible(handle->dialect) ||
	    column_ref == NULL || column_ref->n_fields != 2U ||
	    component_index != 1U || column_ref->fields == NULL ||
	    column_ref->fields[0] == NULL ||
	    !sqlparser_node_string_value(column_ref->fields[0], &qualifier) ||
	    qualifier == NULL ||
	    (strcmp(qualifier, "EXCLUDED") != 0 &&
	     strcmp(qualifier, "sqlparser_mysql_alias_column") != 0) ||
	    current_name == NULL || current_name[0] == '\0' ||
	    replacement_sql == NULL || replacement_sql[0] == '\0' ||
	    column_ref->location < 0 ||
	    (size_t)column_ref->location >= handle->parser_sql_len) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_identifier_origins_for_handle(
		handle,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	parser_start = (size_t)column_ref->location;
	qualifier_length = strlen(qualifier);
	if (qualifier_length > handle->parser_sql_len - parser_start ||
	    memcmp(
		    handle->parser_sql + parser_start,
		    qualifier,
		    qualifier_length) != 0 ||
	    qualifier_length == handle->parser_sql_len - parser_start ||
	    handle->parser_sql[parser_start + qualifier_length] != '.' ||
	    sqlparser_identifier_origin_map_lookup(
		    origins,
		    parser_start,
		    qualifier_length,
		    &origin) != SQLPARSER_IDENTIFIER_ORIGIN_GENERATED) {
		return SQLPARSER_STATUS_OK;
	}
	parser_start += qualifier_length + 1U;
	parser_end = sqlparser_patch_parser_identifier_token_end(
		handle,
		parser_start);
	if (parser_end <= parser_start ||
	    sqlparser_identifier_origin_map_lookup(
		    origins,
		    parser_start,
		    parser_end - parser_start,
		    &source_origin) != SQLPARSER_IDENTIFIER_ORIGIN_SOURCE ||
	    source_origin.source_offset >= handle->sql_len ||
	    source_origin.source_length >
		    handle->sql_len - source_origin.source_offset) {
		return SQLPARSER_STATUS_OK;
	}
	source_start = source_origin.source_offset;
	source_end = source_start + source_origin.source_length;
	if (sqlparser_patch_identifier_token_end(handle, source_start) !=
		    source_end ||
	    !sqlparser_patch_identifier_token_value_matches(
		    handle,
		    source_start,
		    source_end,
		    current_name,
		    strlen(current_name))) {
		return SQLPARSER_STATUS_OK;
	}
	spelling = NULL;
	status = sqlparser_resolve_identifier_component_spelling(
		handle,
		column_ref->location,
		component_index,
		current_name,
		&spelling,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (spelling == NULL || strlen(spelling) != source_end - source_start ||
	    memcmp(
		    handle->sql + source_start,
		    spelling,
		    source_end - source_start) != 0) {
		free(spelling);
		return SQLPARSER_STATUS_OK;
	}
	free(spelling);
	candidate_count = 0U;
	for (position = 0U;
	     position + qualifier_length + 1U < handle->parser_sql_len;
	     position++) {
		sqlparser_identifier_origin_t candidate_origin;
		size_t candidate_end;
		size_t candidate_suffix;

		if ((position > 0U &&
		     sqlparser_public_char_is_ident(
			     (unsigned char)handle->parser_sql[position - 1U])) ||
		    memcmp(
			    handle->parser_sql + position,
			    qualifier,
			    qualifier_length) != 0 ||
		    handle->parser_sql[position + qualifier_length] != '.' ||
		    sqlparser_identifier_origin_map_lookup(
			    origins,
			    position,
			    qualifier_length,
			    &origin) != SQLPARSER_IDENTIFIER_ORIGIN_GENERATED) {
			continue;
		}
		candidate_suffix = position + qualifier_length + 1U;
		candidate_end = sqlparser_patch_parser_identifier_token_end(
			handle,
			candidate_suffix);
		if (candidate_end <= candidate_suffix ||
		    sqlparser_identifier_origin_map_lookup(
			    origins,
			    candidate_suffix,
			    candidate_end - candidate_suffix,
			    &candidate_origin) !=
			    SQLPARSER_IDENTIFIER_ORIGIN_SOURCE ||
		    candidate_origin.source_offset != source_start ||
		    candidate_origin.source_length != source_end - source_start) {
			continue;
		}
		candidate_count++;
		if (position != (size_t)column_ref->location ||
		    candidate_count > 1U) {
			return SQLPARSER_STATUS_OK;
		}
	}
	if (candidate_count != 1U ||
	    !sqlparser_mysql_on_duplicate_name_surface(
		    handle->dialect_state,
		    statement_index,
		    qualifier,
		    current_name,
		    handle->sql,
		    handle->sql_len,
		    source_start,
		    replacement_sql,
		    &alias_prefix)) {
		return SQLPARSER_STATUS_OK;
	}
	if (alias_prefix != NULL) {
		alias_length = strlen(alias_prefix);
		replacement_length = strlen(replacement_sql);
		if (replacement_length > SIZE_MAX - 2U ||
		    alias_length > SIZE_MAX - replacement_length - 2U) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_RESOURCE_LIMIT,
				"patch SQL is too large");
			return SQLPARSER_STATUS_RESOURCE_LIMIT;
		}
		*out_owned_replacement =
			(char *)malloc(alias_length + replacement_length + 2U);
		if (*out_owned_replacement == NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_NO_MEMORY,
				"out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		memcpy(*out_owned_replacement, alias_prefix, alias_length);
		(*out_owned_replacement)[alias_length] = '.';
		memcpy(
			*out_owned_replacement + alias_length + 1U,
			replacement_sql,
			replacement_length + 1U);
	}
	*out_start = source_start;
	*out_end = source_end;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_name_source_span(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const char *replacement_sql,
	size_t *out_start,
	size_t *out_end,
	char **out_owned_replacement,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__ColumnRef *column_ref;
	PgQuery__Node *statement;
	char *spelling;
	sqlparser_name_search_t search;
	size_t component_index;
	size_t source_start;
	sqlparser_status_t status;

	*out_supported = 0;
	*out_owned_replacement = NULL;
	status = sqlparser_get_statement_node(
		handle,
		selector->statement_index,
		&statement,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	memset(&search, 0, sizeof(search));
	search.want_target = 1;
	search.target_index = selector->item_index;
	status = sqlparser_walk_message_names(
		(ProtobufCMessage *)statement,
		NULL,
		&search);
	if (status != SQLPARSER_STATUS_OK || search.target_slot == NULL ||
	    search.target_field_owner == NULL ||
	    search.target_field_owner->descriptor !=
		    &pg_query__column_ref__descriptor) {
		return status;
	}
	column_ref = (PgQuery__ColumnRef *)search.target_field_owner;
	for (component_index = 0U;
	     component_index < column_ref->n_fields;
	     component_index++) {
		PgQuery__Node *field;

		field = column_ref->fields[component_index];
		if (field != NULL &&
		    field->node_case == PG_QUERY__NODE__NODE_STRING &&
		    field->string != NULL &&
		    &field->string->sval == search.target_slot) {
			break;
		}
	}
	if (component_index >= column_ref->n_fields) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_source_offset(
		handle,
		column_ref->location,
		&source_start,
		out_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (!*out_supported) {
		status = sqlparser_patch_mysql_quoted_column_source_span(
			handle,
			column_ref,
			out_start,
			out_end,
			out_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || *out_supported) {
			return status;
		}
		return sqlparser_patch_mysql_generated_name_source_span(
			handle,
			selector->statement_index,
			column_ref,
			component_index,
			*search.target_slot,
			replacement_sql,
			out_start,
			out_end,
			out_owned_replacement,
			out_supported,
			out_error);
	}
	if (!sqlparser_patch_identifier_component_span(
		    handle,
		    source_start,
		    component_index,
		    out_start,
		    out_end)) {
		*out_supported = 0;
		return SQLPARSER_STATUS_OK;
	}
	spelling = NULL;
	status = sqlparser_resolve_identifier_component_spelling(
		handle,
		column_ref->location,
		component_index,
		*search.target_slot,
		&spelling,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (spelling == NULL || strlen(spelling) != *out_end - *out_start ||
	    memcmp(
		    handle->sql + *out_start,
		    spelling,
		    *out_end - *out_start) != 0) {
		*out_supported = 0;
	}
	free(spelling);
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_source_string_is_adjacent(
	const sqlparser_handle_t *handle,
	size_t start)
{
	size_t end;

	start = sqlparser_public_skip_trivia(
		handle->dialect,
		handle->sql,
		start);
	if (start >= handle->sql_len) {
		return 0;
	}
	if (handle->sql[start] == '\'') {
		return 1;
	}
	end = sqlparser_public_skip_quoted_or_comment(
		handle->dialect,
		handle->sql,
		start);
	if (end > start &&
	    (handle->sql[start] == '$' ||
	     handle->sql[start] == 'q' || handle->sql[start] == 'Q' ||
	     handle->sql[start] == 'n' || handle->sql[start] == 'N')) {
		return 1;
	}
	if (start + 1U < handle->sql_len &&
	    (handle->sql[start + 1U] == '\'' ||
	     (handle->sql[start + 1U] == '&' &&
	      start + 2U < handle->sql_len &&
	      handle->sql[start + 2U] == '\'')) &&
	    (handle->sql[start] == 'b' || handle->sql[start] == 'B' ||
	     handle->sql[start] == 'e' || handle->sql[start] == 'E' ||
	     handle->sql[start] == 'n' || handle->sql[start] == 'N' ||
	     handle->sql[start] == 'q' || handle->sql[start] == 'Q' ||
	     handle->sql[start] == 'u' || handle->sql[start] == 'U' ||
	     handle->sql[start] == 'x' || handle->sql[start] == 'X')) {
		return 1;
	}
	return 0;
}

static int sqlparser_patch_standard_string_source_span(
	const sqlparser_handle_t *handle,
	const PgQuery__AConst *constant,
	size_t start,
	size_t *out_end)
{
	const char *value;
	size_t source;
	size_t value_index;

	if (start >= handle->sql_len || handle->sql[start] != '\'' ||
	    (start > 0U &&
	     (sqlparser_public_char_is_ident(
		     (unsigned char)handle->sql[start - 1U]) ||
	      handle->sql[start - 1U] == '&')) ||
	    constant->sval == NULL || constant->sval->sval == NULL) {
		return 0;
	}
	value = constant->sval->sval;
	value_index = 0U;
	for (source = start + 1U; source < handle->sql_len; source++) {
		if (handle->sql[source] == '\'') {
			if (source + 1U < handle->sql_len &&
			    handle->sql[source + 1U] == '\'') {
				if (value[value_index] != '\'') {
					return 0;
				}
				value_index++;
				source++;
				continue;
			}
			if (value[value_index] != '\0' ||
			    (source + 1U < handle->sql_len &&
			     sqlparser_public_char_is_ident(
				     (unsigned char)handle->sql[source + 1U])) ||
			    sqlparser_patch_source_string_is_adjacent(
				    handle,
				    source + 1U)) {
				return 0;
			}
			*out_end = source + 1U;
			return 1;
		}
		if (value[value_index] == '\0' ||
		    value[value_index] != handle->sql[source]) {
			return 0;
		}
		value_index++;
	}
	return 0;
}

static int sqlparser_patch_integer_source_span(
	const sqlparser_handle_t *handle,
	const PgQuery__AConst *constant,
	size_t start,
	size_t limit,
	size_t *out_end)
{
	uint64_t value;
	size_t end;

	if (start >= limit || limit > handle->sql_len ||
	    !isdigit((unsigned char)handle->sql[start]) ||
	    (start > 0U &&
	     (handle->sql[start - 1U] == '.' ||
	      sqlparser_public_char_is_ident(
		      (unsigned char)handle->sql[start - 1U]))) ||
	    constant->ival == NULL || constant->ival->ival < 0) {
		return 0;
	}
	value = 0U;
	end = start;
	while (end < limit &&
	       isdigit((unsigned char)handle->sql[end])) {
		uint64_t digit;

		digit = (uint64_t)(handle->sql[end] - '0');
		if (value > (UINT64_MAX - digit) / 10U) {
			return 0;
		}
		value = value * 10U + digit;
		end++;
	}
	if (end < handle->sql_len &&
	    (handle->sql[end] == '.' ||
	     sqlparser_public_char_is_ident(
		     (unsigned char)handle->sql[end]))) {
		return 0;
	}
	if (value != (uint64_t)constant->ival->ival) {
		return 0;
	}
	*out_end = end;
	return 1;
}

static int sqlparser_patch_null_token_length(
	const char *sql,
	size_t length,
	size_t start,
	size_t *out_length)
{
	static const char token[] = "null";
	size_t index;

	if (sql == NULL || out_length == NULL || start > length ||
	    sizeof(token) - 1U > length - start ||
	    (start > 0U &&
	     (sql[start - 1U] == '.' ||
	      sqlparser_public_char_is_ident(
		      (unsigned char)sql[start - 1U]))) ||
	    (start + sizeof(token) - 1U < length &&
	     (sql[start + sizeof(token) - 1U] == '.' ||
	      sqlparser_public_char_is_ident(
		      (unsigned char)sql[start + sizeof(token) - 1U])))) {
		return 0;
	}
	for (index = 0U; index < sizeof(token) - 1U; index++) {
		if (tolower((unsigned char)sql[start + index]) != token[index]) {
			return 0;
		}
	}
	*out_length = sizeof(token) - 1U;
	return 1;
}

static int sqlparser_patch_value_parser_token_length(
	const sqlparser_handle_t *handle,
	const PgQuery__AConst *constant,
	size_t *out_length)
{
	size_t end;
	size_t start;
	size_t token_length;
	int closed;

	if (constant->location < 0 ||
	    (size_t)constant->location >= handle->parser_sql_len) {
		return 0;
	}
	start = (size_t)constant->location;
	end = start;
	switch (constant->val_case) {
		case PG_QUERY__A__CONST__VAL_SVAL:
		case PG_QUERY__A__CONST__VAL_BSVAL:
			if (handle->parser_sql[start] != '\'') {
				end = sqlparser_dialect_string_literal_end(SQLPARSER_DIALECT_POSTGRESQL,
					handle->parser_sql, start, handle->parser_sql_len);
				if (end <= start) return 0;
				break;
			}
			closed = 0;
			for (end = start + 1U;
			     end < handle->parser_sql_len;
			     end++) {
				if (handle->parser_sql[end] != '\'') {
					continue;
				}
				if (end + 1U < handle->parser_sql_len &&
				    handle->parser_sql[end + 1U] == '\'') {
					end++;
					continue;
				}
				end++;
				closed = 1;
				break;
			}
			if (!closed) {
				return 0;
			}
			break;
		case PG_QUERY__A__CONST__VAL_IVAL:
			while (end < handle->parser_sql_len &&
			       isdigit((unsigned char)handle->parser_sql[end])) {
				end++;
			}
			break;
		case PG_QUERY__A__CONST__VAL__NOT_SET:
			if (!constant->isnull ||
			    !sqlparser_patch_null_token_length(
				    handle->parser_sql,
				    handle->parser_sql_len,
				    start,
				    &token_length)) {
				return 0;
			}
			end = start + token_length;
			break;
		default:
			return 0;
	}
	if (end <= start || end > handle->parser_sql_len) {
		return 0;
	}
	*out_length = end - start;
	return 1;
}

static int sqlparser_patch_param_ref_parser_token_length(
	const sqlparser_handle_t *handle,
	const PgQuery__ParamRef *param_ref,
	size_t *out_length)
{
	uint64_t number;
	size_t end;
	size_t start;

	if (param_ref == NULL || param_ref->location < 0 ||
	    param_ref->number <= 0 ||
	    (size_t)param_ref->location >= handle->parser_sql_len) {
		return 0;
	}
	start = (size_t)param_ref->location;
	if (handle->parser_sql[start] != '$' ||
	    start + 1U >= handle->parser_sql_len ||
	    !isdigit((unsigned char)handle->parser_sql[start + 1U])) {
		return 0;
	}
	number = 0U;
	end = start + 1U;
	while (end < handle->parser_sql_len &&
	       isdigit((unsigned char)handle->parser_sql[end])) {
		uint64_t digit;

		digit = (uint64_t)(handle->parser_sql[end] - '0');
		if (number > (UINT64_MAX - digit) / 10U) {
			return 0;
		}
		number = number * 10U + digit;
		end++;
	}
	if (number != (uint64_t)param_ref->number ||
	    (end < handle->parser_sql_len &&
	     sqlparser_public_char_is_ident(
		     (unsigned char)handle->parser_sql[end]))) {
		return 0;
	}
	*out_length = end - start;
	return 1;
}

static sqlparser_status_t sqlparser_patch_source_origin_span(
	sqlparser_handle_t *handle,
	int32_t parser_location,
	size_t parser_length,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const sqlparser_identifier_origin_map_t *origins;
	sqlparser_identifier_origin_t origin;
	sqlparser_status_t status;

	*out_supported = 0;
	if (parser_location < 0 || parser_length == 0U ||
	    (size_t)parser_location > handle->parser_sql_len ||
	    parser_length >
		    handle->parser_sql_len - (size_t)parser_location) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_identifier_origins_for_handle(
		handle,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (sqlparser_identifier_origin_map_lookup(
		    origins,
		    (size_t)parser_location,
		    parser_length,
		    &origin) != SQLPARSER_IDENTIFIER_ORIGIN_SOURCE ||
	    origin.source_length == 0U ||
	    origin.source_offset > handle->sql_len ||
	    origin.source_length > handle->sql_len - origin.source_offset) {
		return SQLPARSER_STATUS_OK;
	}
	*out_start = origin.source_offset;
	*out_end = origin.source_offset + origin.source_length;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_bind_source_span(
	const sqlparser_handle_t *handle,
	size_t start,
	size_t end)
{
	if (start >= end || end > handle->sql_len ||
	    (start > 0U &&
	     (handle->sql[start - 1U] == '.' ||
	      (sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	       handle->sql[start - 1U] == '@') ||
	      sqlparser_public_char_is_ident(
		      (unsigned char)handle->sql[start - 1U]))) ||
	    (end < handle->sql_len &&
	     (handle->sql[end] == '.' ||
	      (sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	       handle->sql[end] == '@') ||
	      sqlparser_public_char_is_ident(
		      (unsigned char)handle->sql[end])))) {
		return 0;
	}
	return sqlparser_bind_token_exact(
		handle->dialect,
		handle->sql,
		handle->sql_len,
		start,
		end,
		NULL);
}

static int sqlparser_patch_bind_sql(
	const sqlparser_handle_t *handle,
	const char *sql)
{
	size_t length;

	if (handle == NULL || sql == NULL) {
		return 0;
	}
	length = strlen(sql);
	return sqlparser_bind_token_exact(
		handle->dialect,
		sql,
		length,
		0U,
		length,
		NULL);
}

static int sqlparser_patch_unsigned_integer_sql(const char *sql)
{
	size_t index;

	if (sql == NULL || !isdigit((unsigned char)sql[0])) {
		return 0;
	}
	for (index = 1U; sql[index] != '\0'; index++) {
		if (!isdigit((unsigned char)sql[index])) {
			return 0;
		}
	}
	return 1;
}

static sqlparser_status_t sqlparser_patch_value_source_span(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	PgQuery__Node *known_node,
	ProtobufCMessage *known_parent,
	int string_forms,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__AConst *constant;
	PgQuery__Node *node;
	PgQuery__Node **slot;
	ProtobufCMessage *parent;
	size_t origin_end;
	size_t parser_length;
	sqlparser_status_t status;
	int origin_supported;

	*out_supported = 0;
	node = known_node;
	parent = known_parent;
	if (node == NULL) {
		slot = NULL;
		status = sqlparser_get_statement_node_slot_by_index(
			handle, selector->statement_index, selector->item_index, &slot, &parent, out_error);
		if (status != SQLPARSER_STATUS_OK || slot == NULL || *slot == NULL || parent == NULL) {
			return status;
		}
		node = *slot;
	}
	if (node->node_case == PG_QUERY__NODE__NODE_PARAM_REF &&
	    node->param_ref != NULL) {
		if (!sqlparser_patch_param_ref_parser_token_length(
			    handle,
			    node->param_ref,
			    &parser_length)) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_source_origin_span(
			handle,
			node->param_ref->location,
			parser_length,
			out_start,
			&origin_end,
			&origin_supported,
			out_error);
		if (status == SQLPARSER_STATUS_OK && origin_supported &&
		    sqlparser_patch_bind_source_span(
			    handle, *out_start, origin_end)) {
			*out_end = origin_end;
			*out_supported = 1;
		}
		return status;
	}
	if ((parent != NULL && parent->descriptor == &pg_query__type_cast__descriptor) ||
	    node->node_case != PG_QUERY__NODE__NODE_A_CONST ||
	    node->a_const == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	constant = node->a_const;
	if (!sqlparser_patch_value_parser_token_length(
		    handle,
		    constant,
		    &parser_length)) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_source_origin_span(
		handle,
		constant->location,
		parser_length,
		out_start,
		&origin_end,
		&origin_supported,
		out_error);
	if (string_forms && status == SQLPARSER_STATUS_OK && !origin_supported &&
	    (constant->val_case == PG_QUERY__A__CONST__VAL_SVAL || constant->val_case == PG_QUERY__A__CONST__VAL_BSVAL)) {
		status = sqlparser_patch_source_origin_span(handle, constant->location, 1U,
			out_start, &origin_end, &origin_supported, out_error);
		if (status == SQLPARSER_STATUS_OK && origin_supported) {
			origin_end = sqlparser_dialect_string_literal_end(handle->dialect, handle->sql, *out_start, handle->sql_len);
			origin_supported = origin_end > *out_start;
		}
	}
	if (status != SQLPARSER_STATUS_OK || !origin_supported) {
		return status;
	}
	if (string_forms && constant->val_case == PG_QUERY__A__CONST__VAL_SVAL && *out_start > 0U &&
	    handle->sql[*out_start] == '\'' && (handle->sql[*out_start - 1U] == 'N' || handle->sql[*out_start - 1U] == 'n') &&
	    (*out_start == 1U || !sqlparser_public_char_is_ident((unsigned char)handle->sql[*out_start - 2U]))) (*out_start)--;
	if (string_forms && (constant->val_case == PG_QUERY__A__CONST__VAL_SVAL || constant->val_case == PG_QUERY__A__CONST__VAL_BSVAL) &&
	    sqlparser_dialect_string_literal_end(handle->dialect, handle->sql, *out_start, handle->sql_len) == origin_end) {
		*out_end = origin_end;
		*out_supported = 1;
		return SQLPARSER_STATUS_OK;
	}
	switch (constant->val_case) {
		case PG_QUERY__A__CONST__VAL_SVAL:
			*out_supported = sqlparser_patch_standard_string_source_span(
				handle,
				constant,
				*out_start,
				out_end);
			break;
		case PG_QUERY__A__CONST__VAL_IVAL:
			*out_supported = sqlparser_patch_integer_source_span(
				handle,
				constant,
				*out_start,
				origin_end,
				out_end);
			break;
		case PG_QUERY__A__CONST__VAL__NOT_SET:
			if (constant->isnull &&
			    sqlparser_patch_null_token_length(
				    handle->sql,
				    handle->sql_len,
				    *out_start,
				    &parser_length)) {
				*out_end = *out_start + parser_length;
				*out_supported = 1;
			}
			break;
		default:
			break;
	}
	if (*out_supported && *out_end != origin_end) {
		*out_supported = 0;
	}
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_source_word_at(
	const char *sql,
	size_t length,
	size_t pos,
	const char *word)
{
	size_t index;
	size_t word_length;

	word_length = strlen(word);
	if (word_length > length - pos ||
	    (pos > 0U &&
	     sqlparser_public_char_is_ident((unsigned char)sql[pos - 1U])) ||
	    (pos + word_length < length &&
	     sqlparser_public_char_is_ident(
		     (unsigned char)sql[pos + word_length]))) {
		return 0;
	}
	for (index = 0U; index < word_length; index++) {
		if (tolower((unsigned char)sql[pos + index]) !=
		    tolower((unsigned char)word[index])) {
			return 0;
		}
	}
	return 1;
}

static size_t sqlparser_patch_sqlserver_odbc_target_start(
	const sqlparser_handle_t *handle,
	size_t start)
{
	size_t candidate;
	size_t expression_start;
	size_t skipped;

	if (handle == NULL || handle->sql == NULL ||
	    !sqlparser_dialect_is_sqlserver_compatible(handle->dialect) ||
	    start > handle->sql_len) {
		return start;
	}
	candidate = 0U;
	while (candidate < start) {
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			candidate);
		if (skipped != candidate) {
			if (skipped > start) {
				return start;
			}
			candidate = skipped;
			continue;
		}
		if (handle->sql[candidate] != '{') {
			candidate++;
			continue;
		}
		expression_start = sqlparser_public_skip_space(
			handle->sql,
			candidate + 1U);
		if (expression_start >= start ||
		    !sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    expression_start,
			    "fn")) {
			candidate++;
			continue;
		}
		expression_start = sqlparser_public_skip_trivia(
			handle->dialect,
			handle->sql,
			expression_start + 2U);
		if (expression_start == start) {
			return candidate;
		}
		candidate++;
	}
	return start;
}

static int sqlparser_patch_comment_starts_at(
	sqlparser_dialect_t dialect,
	const char *sql,
	size_t pos);

static sqlparser_status_t sqlparser_patch_target_source_span(
	sqlparser_handle_t *handle,
	const PgQuery__Node *target,
	const char *boundary_word,
	int require_boundary,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const PgQuery__ResTarget *res_target;
	size_t bracket_depth;
	size_t depth;
	size_t end;
	size_t origin_end;
	size_t parser_length;
	size_t pos;
	size_t skipped;
	sqlparser_status_t status;
	int origin_supported;
	int supported;
	int stopped_at_boundary;

	*out_supported = 0;
	if (target == NULL ||
	    target->node_case != PG_QUERY__NODE__NODE_RES_TARGET ||
	    target->res_target == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	res_target = target->res_target;
	if (res_target->val != NULL &&
	    res_target->val->node_case == PG_QUERY__NODE__NODE_PARAM_REF &&
	    res_target->val->param_ref != NULL &&
	    res_target->location == res_target->val->param_ref->location) {
		if (!sqlparser_patch_param_ref_parser_token_length(
			    handle,
			    res_target->val->param_ref,
			    &parser_length)) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_source_origin_span(
			handle,
			res_target->location,
			parser_length,
			out_start,
			&origin_end,
			&origin_supported,
			out_error);
		supported = origin_supported &&
			sqlparser_patch_bind_source_span(
				handle, *out_start, origin_end);
	} else {
		status = sqlparser_patch_source_offset(
			handle,
			res_target->location,
			out_start,
			&supported,
			out_error);
	}
	if (status != SQLPARSER_STATUS_OK || !supported) {
		return status;
	}
	*out_start = sqlparser_patch_sqlserver_odbc_target_start(
		handle,
		*out_start);
	if (*out_start > 0U &&
	    ((handle->sql[*out_start] == '\'' &&
	      sqlparser_public_char_is_ident(
		      (unsigned char)handle->sql[*out_start - 1U])) ||
	     (handle->sql[*out_start] == '"' && *out_start > 1U &&
	      handle->sql[*out_start - 1U] == '&' &&
	      (handle->sql[*out_start - 2U] == 'U' ||
	       handle->sql[*out_start - 2U] == 'u')))) {
		return SQLPARSER_STATUS_OK;
	}
	bracket_depth = 0U;
	depth = 0U;
	end = *out_start;
	stopped_at_boundary = 0;
	for (pos = *out_start; pos < handle->sql_len; pos++) {
		if (sqlparser_patch_comment_starts_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			return SQLPARSER_STATUS_OK;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			pos = skipped - 1U;
			end = skipped;
			continue;
		}
		if (depth == 0U && bracket_depth == 0U &&
		    (handle->sql[pos] == ',' || handle->sql[pos] == ';' ||
		     handle->sql[pos] == ')')) {
			break;
		}
		if (boundary_word != NULL && pos > *out_start &&
		    handle->sql[pos - 1U] != '.' &&
		    handle->sql[pos - 1U] != '@' &&
		    handle->sql[pos - 1U] != ':' &&
		    handle->sql[pos - 1U] != '$' &&
		    handle->sql[pos - 1U] != '#' &&
		    depth == 0U &&
		    bracket_depth == 0U &&
		    sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    boundary_word)) {
			stopped_at_boundary = 1;
			break;
		}
		if (handle->sql[pos] == '(') {
			depth++;
		} else if (handle->sql[pos] == ')') {
			if (depth == 0U && bracket_depth == 0U) {
				break;
			}
			if (depth > 0U) {
				depth--;
			}
		} else if (handle->sql[pos] == '[') {
			bracket_depth++;
		} else if (handle->sql[pos] == ']') {
			if (bracket_depth == 0U) {
				return SQLPARSER_STATUS_OK;
			}
			bracket_depth--;
		}
		end = pos + 1U;
	}
	while (end > *out_start &&
	       isspace((unsigned char)handle->sql[end - 1U])) {
		end--;
	}
	if (end <= *out_start || depth != 0U || bracket_depth != 0U ||
	    (require_boundary && !stopped_at_boundary)) {
		return SQLPARSER_STATUS_OK;
	}
	*out_end = end;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_target_gap_is_separator(
	const char *sql,
	size_t start,
	size_t end)
{
	int comma_seen;

	comma_seen = 0;
	while (start < end) {
		if (isspace((unsigned char)sql[start])) {
			start++;
			continue;
		}
		if (!comma_seen && sql[start] == ',') {
			comma_seen = 1;
			start++;
			continue;
		}
		return 0;
	}
	return comma_seen;
}

static sqlparser_status_t sqlparser_patch_select_target_insert_source_offset(
	sqlparser_handle_t *handle,
	size_t statement_index,
	const PgQuery__SelectStmt *stmt,
	size_t target_index,
	size_t *out_offset,
	int *out_supported,
	sqlparser_error_t *out_error);

static sqlparser_status_t sqlparser_patch_select_target_span(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	size_t target_index,
	PgQuery__SelectStmt **out_stmt,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__SelectStmt *stmt;
	size_t terminal_offset;
	sqlparser_status_t status;
	int terminal_supported;
	int terminal_without_from;
	int target_supported;

	*out_supported = 0;
	stmt = NULL;
	status = sqlparser_get_select_stmt_by_target_list_index(
		handle,
		selector->statement_index,
		selector->item_index,
		&stmt,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (target_index >= stmt->n_target_list || stmt->target_list == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	if (stmt->into_clause != NULL ||
	    (stmt->op != PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED &&
	     stmt->op != PG_QUERY__SET_OPERATION__SETOP_NONE)) {
		return SQLPARSER_STATUS_OK;
	}
	terminal_without_from = target_index + 1U == stmt->n_target_list &&
		stmt->n_from_clause == 0U;
	if (terminal_without_from &&
	    !sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	    !sqlparser_dialect_uses_postgresql_placeholders(handle->dialect)) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_target_source_span(
		handle,
		stmt->target_list[target_index],
		"from",
		target_index + 1U == stmt->n_target_list &&
			stmt->n_from_clause != 0U,
		out_start,
		out_end,
		&target_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (!target_supported) {
		const PgQuery__Node *target_node;
		const PgQuery__ResTarget *target;

		target_node = stmt->target_list[target_index];
		if (target_node == NULL ||
		    target_node->node_case !=
			    PG_QUERY__NODE__NODE_RES_TARGET) {
			return SQLPARSER_STATUS_OK;
		}
		target = target_node->res_target;
		if (target == NULL ||
		    (target->name != NULL && target->name[0] != '\0') ||
		    target->val == NULL ||
		    target->val->node_case !=
			    PG_QUERY__NODE__NODE_COLUMN_REF) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_mysql_quoted_column_source_span(
			handle,
			target->val->column_ref,
			out_start,
			out_end,
			&target_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !target_supported) {
			return status;
		}
	}
	if (target_index > 0U) {
		size_t previous_end;
		size_t previous_start;
		int previous_supported;

		status = sqlparser_patch_target_source_span(
			handle,
			stmt->target_list[target_index - 1U],
			"from",
			0,
			&previous_start,
			&previous_end,
			&previous_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (!previous_supported || previous_end > *out_start ||
		    !sqlparser_patch_target_gap_is_separator(
			    handle->sql,
			    previous_end,
			    *out_start)) {
			return SQLPARSER_STATUS_OK;
		}
	}
	if (target_index + 1U < stmt->n_target_list) {
		size_t next_end;
		size_t next_start;
		int next_supported;

		status = sqlparser_patch_target_source_span(
			handle,
			stmt->target_list[target_index + 1U],
			"from",
			target_index + 2U == stmt->n_target_list &&
				stmt->n_from_clause != 0U,
			&next_start,
			&next_end,
			&next_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (!next_supported || *out_end > next_start ||
		    !sqlparser_patch_target_gap_is_separator(
			    handle->sql,
			    *out_end,
			    next_start)) {
			size_t ordinal_start;
			int ordinal_supported;

			status =
				sqlparser_patch_select_target_insert_source_offset(
					handle,
					selector->statement_index,
					stmt,
					target_index,
					&ordinal_start,
					&ordinal_supported,
					out_error);
			if (status != SQLPARSER_STATUS_OK ||
			    !ordinal_supported || ordinal_start != *out_start) {
				return status;
			}
		}
	}
	if (terminal_without_from) {
		status = sqlparser_patch_select_target_insert_source_offset(
			handle,
			selector->statement_index,
			stmt,
			stmt->n_target_list,
			&terminal_offset,
			&terminal_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !terminal_supported ||
		    terminal_offset < *out_start ||
		    terminal_offset > *out_end) {
			return status;
		}
		*out_end = terminal_offset;
	}
	if (out_stmt != NULL) {
		*out_stmt = stmt;
	}
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_dml_result_target_list(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	PgQuery__Node ***out_targets,
	size_t *out_target_offset,
	size_t *out_target_count,
	const char **out_boundary_word,
	sqlparser_error_t *out_error)
{
	ProtobufCMessage *message;
	PgQuery__DeleteStmt *delete_stmt;
	PgQuery__InsertStmt *insert;
	PgQuery__UpdateStmt *update;
	sqlparser_dialect_dml_result_channel_t channel;
	sqlparser_graph_dml_kind_t kind;
	sqlparser_status_t status;

	*out_targets = NULL;
	*out_target_offset = 0U;
	*out_target_count = 0U;
	*out_boundary_word = NULL;
	if (handle == NULL || selector == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	if (!sqlparser_dialect_dml_result_channel_at(
		    handle,
		    selector->statement_index,
		    selector->item_index,
		    selector->row_index,
		    &channel) ||
	    (channel.kind != SQLPARSER_GRAPH_DML_RESULT_CLIENT &&
	     channel.kind != SQLPARSER_GRAPH_DML_RESULT_SINK)) {
		return SQLPARSER_STATUS_OK;
	}
	message = NULL;
	kind = (sqlparser_graph_dml_kind_t)0;
	status = sqlparser_get_dml_result_message(
		handle,
		selector->statement_index,
		selector->item_index,
		&kind,
		&message,
		out_error);
	if (status != SQLPARSER_STATUS_OK || message == NULL) {
		return status;
	}
	if (kind == SQLPARSER_GRAPH_DML_INSERT &&
	    message->descriptor == &pg_query__insert_stmt__descriptor) {
		insert = (PgQuery__InsertStmt *)message;
		*out_targets = insert->returning_list;
		*out_target_count = insert->n_returning_list;
		*out_boundary_word =
			channel.kind == SQLPARSER_GRAPH_DML_RESULT_SINK ?
				"into" : "values";
	} else if (kind == SQLPARSER_GRAPH_DML_UPDATE &&
		   message->descriptor == &pg_query__update_stmt__descriptor) {
		update = (PgQuery__UpdateStmt *)message;
		*out_targets = update->returning_list;
		*out_target_count = update->n_returning_list;
		if (channel.kind == SQLPARSER_GRAPH_DML_RESULT_SINK) {
			*out_boundary_word = "into";
		} else if (update->n_from_clause != 0U) {
			*out_boundary_word = "from";
		} else if (update->where_clause != NULL) {
			*out_boundary_word = "where";
		}
	} else if (kind == SQLPARSER_GRAPH_DML_DELETE &&
		   message->descriptor == &pg_query__delete_stmt__descriptor &&
		   channel.kind == SQLPARSER_GRAPH_DML_RESULT_SINK) {
		delete_stmt = (PgQuery__DeleteStmt *)message;
		*out_targets = delete_stmt->returning_list;
		*out_target_count = delete_stmt->n_returning_list;
		*out_boundary_word = "into";
	} else {
		return SQLPARSER_STATUS_OK;
	}
	if (*out_boundary_word == NULL || channel.target_count == 0U ||
	    *out_targets == NULL ||
	    channel.target_offset > *out_target_count ||
	    channel.target_count >
		    *out_target_count - channel.target_offset) {
		*out_targets = NULL;
		*out_target_count = 0U;
		return SQLPARSER_STATUS_OK;
	}
	*out_target_offset = channel.target_offset;
	*out_target_count = channel.target_count;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_dml_result_target_span(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	size_t target_index,
	size_t *out_target_count,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__Node **targets;
	size_t absolute_index;
	size_t target_count;
	size_t target_offset;
	const char *boundary_word;
	sqlparser_status_t status;
	int target_supported;

	*out_supported = 0;
	*out_target_count = 0U;
	boundary_word = NULL;
	status = sqlparser_patch_dml_result_target_list(
		handle,
		selector,
		&targets,
		&target_offset,
		&target_count,
		&boundary_word,
		out_error);
	if (status != SQLPARSER_STATUS_OK || targets == NULL ||
	    target_index >= target_count) {
		return status;
	}
	absolute_index = target_offset + target_index;
	status = sqlparser_patch_target_source_span(
		handle,
		targets[absolute_index],
		boundary_word,
		target_index + 1U == target_count,
		out_start,
		out_end,
		&target_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !target_supported) {
		return status;
	}
	if (target_index > 0U) {
		size_t previous_end;
		size_t previous_start;
		int previous_supported;

		status = sqlparser_patch_target_source_span(
			handle,
			targets[absolute_index - 1U],
			boundary_word,
			0,
			&previous_start,
			&previous_end,
			&previous_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !previous_supported ||
		    previous_end > *out_start ||
		    !sqlparser_patch_target_gap_is_separator(
			    handle->sql,
			    previous_end,
			    *out_start)) {
			return status;
		}
	}
	if (target_index + 1U < target_count) {
		size_t next_end;
		size_t next_start;
		int next_supported;

		status = sqlparser_patch_target_source_span(
			handle,
			targets[absolute_index + 1U],
			boundary_word,
			target_index + 2U == target_count,
			&next_start,
			&next_end,
			&next_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !next_supported ||
		    *out_end > next_start ||
		    !sqlparser_patch_target_gap_is_separator(
			    handle->sql,
			    *out_end,
			    next_start)) {
			return status;
		}
	}
	*out_target_count = target_count;
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_comment_starts_at(
	sqlparser_dialect_t dialect,
	const char *sql,
	size_t pos)
{
	return sqlparser_public_comment_at(dialect, sql, pos);
}

static int sqlparser_patch_assignment_target_path_matches(
	const sqlparser_handle_t *handle,
	size_t start,
	size_t end,
	size_t anchor)
{
	size_t component_end;
	size_t component_start;
	size_t pos;
	int anchor_seen;

	pos = start;
	anchor_seen = 0;
	for (;;) {
		component_start = pos;
		component_end = sqlparser_patch_identifier_token_end(
			handle,
			component_start);
		if (component_end <= component_start || component_end > end) {
			return 0;
		}
		if (anchor == component_start) {
			anchor_seen = 1;
		}
		pos = component_end;
		while (pos < end && isspace((unsigned char)handle->sql[pos])) {
			pos++;
		}
		if (pos == end) {
			return anchor_seen;
		}
		if (handle->sql[pos] != '.') {
			return 0;
		}
		pos++;
		while (pos < end && isspace((unsigned char)handle->sql[pos])) {
			pos++;
		}
		if (pos == end) {
			return 0;
		}
	}
}

static int sqlparser_patch_assignment_clause_at(
	sqlparser_dialect_t dialect,
	const char *sql,
	size_t length,
	size_t expression_start,
	size_t pos)
{
	size_t keyword_length;
	size_t next;
	size_t previous;
	char previous_char;

	if (sqlparser_patch_source_word_at(sql, length, pos, "where") ||
	    sqlparser_patch_source_word_at(sql, length, pos, "order") ||
	    sqlparser_patch_source_word_at(sql, length, pos, "limit")) {
		keyword_length = 5U;
	} else if (sqlparser_patch_source_word_at(
			   sql,
			   length,
			   pos,
			   "from")) {
		keyword_length = 4U;
	} else if (sqlparser_patch_source_word_at(
			   sql,
			   length,
			   pos,
			   "returning")) {
		keyword_length = 9U;
	} else if (dialect == SQLPARSER_DIALECT_DAMENG &&
		   sqlparser_patch_source_word_at(
			   sql,
			   length,
			   pos,
			   "return")) {
		keyword_length = 6U;
	} else {
		return 0;
	}
	next = pos + keyword_length;
	while (next < length && isspace((unsigned char)sql[next])) {
		next++;
	}
	if (next < length && sql[next] == '.') {
		return 0;
	}
	previous = pos;
	while (previous > expression_start &&
	       isspace((unsigned char)sql[previous - 1U])) {
		previous--;
	}
	if (previous <= expression_start) {
		return 0;
	}
	previous_char = sql[previous - 1U];
	return previous_char != '.' && previous_char != '+' &&
		previous_char != '-' && previous_char != '*' &&
		previous_char != '/' && previous_char != '%' &&
		previous_char != '<' && previous_char != '>' &&
		previous_char != '=' && previous_char != '!' &&
		previous_char != '|' && previous_char != '&' &&
		previous_char != '^' && previous_char != '~' &&
		previous_char != ',' && previous_char != '(';
}

static int sqlparser_patch_merge_when_at(
	sqlparser_dialect_t dialect,
	const char *sql,
	size_t length,
	size_t pos)
{
	if (!sqlparser_patch_source_word_at(
		    sql, length, pos, "when")) {
		return 0;
	}
	pos = sqlparser_public_skip_trivia(dialect, sql, pos + 4U);
	if (pos >= length) {
		return 0;
	}
	if (sqlparser_patch_source_word_at(
		    sql, length, pos, "matched")) {
		pos += 7U;
	} else if (sqlparser_patch_source_word_at(
			   sql, length, pos, "not")) {
		pos = sqlparser_public_skip_trivia(dialect, sql, pos + 3U);
		if (pos >= length ||
		    !sqlparser_patch_source_word_at(
			    sql, length, pos, "matched")) {
			return 0;
		}
		pos += 7U;
	} else {
		return 0;
	}
	pos = sqlparser_public_skip_trivia(dialect, sql, pos);
	if (pos < length &&
	    sqlparser_patch_source_word_at(sql, length, pos, "by")) {
		pos = sqlparser_public_skip_trivia(dialect, sql, pos + 2U);
		if (pos >= length ||
		    (!sqlparser_patch_source_word_at(
			     sql, length, pos, "target") &&
		     !sqlparser_patch_source_word_at(
			     sql, length, pos, "source"))) {
			return 0;
		}
	}
	return 1;
}

static int sqlparser_patch_merge_attached_delete_at(
	sqlparser_dialect_t dialect,
	const char *sql,
	size_t length,
	size_t pos)
{
	size_t where_pos;

	if (!(dialect == SQLPARSER_DIALECT_ORACLE ||
	      dialect == SQLPARSER_DIALECT_DAMENG ||
	      dialect == SQLPARSER_DIALECT_KINGBASE_ORACLE) ||
	    !sqlparser_patch_source_word_at(sql, length, pos, "delete")) {
		return 0;
	}
	where_pos = sqlparser_public_skip_trivia(
		dialect,
		sql,
		pos + strlen("delete"));
	if (where_pos >= length ||
	    !sqlparser_patch_source_word_at(
		    sql,
		    length,
		    where_pos,
		    "where")) {
		return 0;
	}
	return 1;
}

static sqlparser_status_t sqlparser_patch_assignment_source_span(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	size_t *out_start,
	size_t *out_end,
	size_t *out_value_start,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__MergeStmt *merge_stmt;
	PgQuery__MergeWhenClause *when_clause;
	PgQuery__Node *target_node;
	PgQuery__Node *returning_node;
	PgQuery__Node *statement_node;
	PgQuery__Node *when_node;
	PgQuery__Node **target_list;
	PgQuery__ResTarget *target;
	PgQuery__UpdateStmt *stmt;
	size_t anchor;
	size_t assignment_index;
	size_t cell_index;
	size_t depth;
	size_t equals;
	size_t index;
	size_t output_boundary;
	size_t pos;
	size_t returning_start;
	size_t set_end;
	size_t skipped;
	size_t scan_end;
	size_t scan_start;
	size_t source_end;
	size_t source_start;
	size_t target_count;
	size_t update_action_count;
	sqlparser_status_t status;
	int boundary_is_comma;
	int boundary_is_merge_action_clause;
	int boundary_is_merge_when;
	int merge_assignment;
	int merge_when_boundary_required;
	int returning_supported;
	int source_supported;
	int update_seen;

	*out_supported = 0;
	if (handle == NULL || selector == NULL || out_start == NULL ||
	    out_end == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	merge_assignment =
		selector->kind == SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT;
	if ((!merge_assignment &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_ASSIGNMENT) ||
	    (!merge_assignment &&
	     !sqlparser_dialect_is_mysql_compatible(handle->dialect) &&
	     !sqlparser_dialect_is_oracle_or_dameng_compatible(
		     handle->dialect) &&
	     !sqlparser_dialect_is_sqlserver_compatible(handle->dialect)) ||
	    (merge_assignment &&
	     !sqlparser_dialect_is_oracle_or_dameng_compatible(
		     handle->dialect) &&
	     !sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	     handle->dialect != SQLPARSER_DIALECT_POSTGRESQL &&
	     handle->dialect != SQLPARSER_DIALECT_VASTBASE_POSTGRESQL &&
	     handle->dialect != SQLPARSER_DIALECT_KINGBASE_POSTGRESQL)) {
		return SQLPARSER_STATUS_OK;
	}
	target_list = NULL;
	target_count = 0U;
	assignment_index = 0U;
	merge_when_boundary_required = 0;
	stmt = NULL;
	merge_stmt = NULL;
	when_clause = NULL;
	if (!merge_assignment) {
		if (selector->row_index != 0U) {
			return SQLPARSER_STATUS_OK;
		}
		statement_node = NULL;
		status = sqlparser_get_statement_node(
			handle,
			selector->statement_index,
			&statement_node,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (statement_node == NULL ||
		    statement_node->node_case !=
			    PG_QUERY__NODE__NODE_UPDATE_STMT ||
		    statement_node->update_stmt == NULL) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_get_update_stmt(
			handle,
			selector->statement_index,
			&stmt,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (stmt == NULL) {
			return SQLPARSER_STATUS_OK;
		}
		target_list = stmt->target_list;
		target_count = stmt->n_target_list;
		assignment_index = selector->item_index;
	} else {
		status = sqlparser_get_merge_stmt_by_dml_index(
			handle,
			selector->statement_index,
			selector->row_index,
			&merge_stmt,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (merge_stmt == NULL || merge_stmt->merge_when_clauses == NULL ||
		    selector->item_index >= merge_stmt->n_merge_when_clauses) {
			return SQLPARSER_STATUS_OK;
		}
		merge_when_boundary_required =
			selector->item_index + 1U <
			merge_stmt->n_merge_when_clauses;
		update_action_count = 0U;
		for (index = 0U;
		     index < merge_stmt->n_merge_when_clauses;
		     index++) {
			when_node = merge_stmt->merge_when_clauses[index];
			if (when_node != NULL &&
			    when_node->node_case ==
				    PG_QUERY__NODE__NODE_MERGE_WHEN_CLAUSE &&
			    when_node->merge_when_clause != NULL &&
			    when_node->merge_when_clause->command_type ==
				    PG_QUERY__CMD_TYPE__CMD_UPDATE) {
				update_action_count++;
			}
		}
		when_node = merge_stmt->merge_when_clauses[selector->item_index];
		if (update_action_count != 1U || when_node == NULL ||
		    when_node->node_case !=
			    PG_QUERY__NODE__NODE_MERGE_WHEN_CLAUSE ||
		    (when_clause = when_node->merge_when_clause) == NULL ||
		    when_clause->command_type != PG_QUERY__CMD_TYPE__CMD_UPDATE) {
			return SQLPARSER_STATUS_OK;
		}
		target_list = when_clause->target_list;
		target_count = when_clause->n_target_list;
		assignment_index = selector->column_index;
	}
	if (target_list == NULL || assignment_index >= target_count) {
		return SQLPARSER_STATUS_OK;
	}
	target_node = target_list[assignment_index];
	if (target_node == NULL ||
	    target_node->node_case != PG_QUERY__NODE__NODE_RES_TARGET ||
	    target_node->res_target == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	target = target_node->res_target;
	if (merge_assignment && target->val == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_source_offset(
		handle,
		target->location,
		&anchor,
		&source_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !source_supported) {
		return status;
	}
	if (anchor >= handle->sql_len) {
		return SQLPARSER_STATUS_OK;
	}
	scan_start = 0U;
	scan_end = handle->sql_len;
	if (handle->control != NULL) {
		const sqlparser_control_unit_t *unit;

		if (selector->statement_index >= handle->control->unit_count) {
			return SQLPARSER_STATUS_OK;
		}
		unit = &handle->control->units[selector->statement_index];
		if (unit->source_offset > handle->sql_len ||
		    unit->source_length >
			    handle->sql_len - unit->source_offset) {
			return SQLPARSER_STATUS_OK;
		}
		scan_start = unit->source_offset;
		scan_end = scan_start + unit->source_length;
		if (anchor < scan_start || anchor >= scan_end) {
			return SQLPARSER_STATUS_OK;
		}
	}
	output_boundary = SIZE_MAX;
	if (!merge_assignment &&
	    sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	    stmt->n_returning_list != 0U && stmt->returning_list != NULL &&
	    (returning_node = stmt->returning_list[0]) != NULL &&
	    returning_node->node_case == PG_QUERY__NODE__NODE_RES_TARGET &&
	    returning_node->res_target != NULL &&
	    returning_node->res_target->location >= 0) {
		status = sqlparser_patch_source_offset(
			handle,
			returning_node->res_target->location,
			&returning_start,
			&returning_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (returning_supported && returning_start > scan_start &&
		    returning_start < scan_end) {
			for (pos = scan_start; pos < returning_start;) {
				skipped = sqlparser_public_skip_quoted_or_comment(
					handle->dialect,
					handle->sql,
					pos);
				if (skipped != pos) {
					if (skipped > returning_start) {
						break;
					}
					pos = skipped;
					continue;
				}
				if (sqlparser_patch_source_word_at(
					    handle->sql,
					    handle->sql_len,
					    pos,
					    "output") &&
				    sqlparser_public_skip_trivia(
					    handle->dialect,
					    handle->sql,
					    pos + 6U) == returning_start) {
					output_boundary = pos;
					break;
				}
				pos++;
			}
		}
	}

	depth = 0U;
	set_end = SIZE_MAX;
	update_seen = 0;
	for (pos = scan_start; pos < anchor;) {
		if (sqlparser_patch_comment_starts_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			skipped = sqlparser_public_skip_quoted_or_comment(
				handle->dialect,
				handle->sql,
				pos);
			if (skipped <= pos || skipped > anchor) {
				return SQLPARSER_STATUS_OK;
			}
			pos = skipped;
			continue;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > anchor) {
				return SQLPARSER_STATUS_OK;
			}
			pos = skipped;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
			pos++;
			continue;
		}
		if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				return SQLPARSER_STATUS_OK;
			}
			depth--;
			pos++;
			continue;
		}
		if (depth == 0U && handle->sql[pos] == ';') {
			set_end = SIZE_MAX;
			update_seen = 0;
			pos++;
			continue;
		}
		if (depth == 0U && !update_seen && set_end == SIZE_MAX &&
		    sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "update")) {
			update_seen = 1;
			pos += 6U;
			continue;
		}
		if (depth == 0U && update_seen && set_end == SIZE_MAX &&
		    sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "set")) {
			set_end = pos + 3U;
			pos += 3U;
			continue;
		}
		pos++;
	}
	if (set_end == SIZE_MAX || set_end > anchor) {
		return SQLPARSER_STATUS_OK;
	}

	cell_index = 0U;
	depth = 0U;
	source_start = set_end;
	while (source_start < anchor &&
	       isspace((unsigned char)handle->sql[source_start])) {
		source_start++;
	}
	for (pos = source_start; pos < anchor;) {
		if (sqlparser_patch_comment_starts_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			return SQLPARSER_STATUS_OK;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > anchor) {
				return SQLPARSER_STATUS_OK;
			}
			pos = skipped;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
		} else if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				return SQLPARSER_STATUS_OK;
			}
			depth--;
		} else if (depth == 0U && handle->sql[pos] == ',') {
			cell_index++;
			source_start = pos + 1U;
			while (source_start < anchor &&
			       isspace((unsigned char)handle->sql[source_start])) {
				source_start++;
			}
		}
		pos++;
	}
	if (depth != 0U || cell_index != assignment_index ||
	    source_start > anchor) {
		return SQLPARSER_STATUS_OK;
	}

	depth = 0U;
	equals = SIZE_MAX;
	source_end = scan_end;
	boundary_is_comma = 0;
	boundary_is_merge_action_clause = 0;
	boundary_is_merge_when = 0;
	for (pos = source_start; pos < scan_end;) {
		if (sqlparser_patch_comment_starts_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			return SQLPARSER_STATUS_OK;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > scan_end) {
				return SQLPARSER_STATUS_OK;
			}
			pos = skipped;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
			pos++;
			continue;
		}
		if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				source_end = pos;
				break;
			}
			depth--;
			pos++;
			continue;
		}
		if (depth == 0U && equals == SIZE_MAX &&
		    handle->sql[pos] == '=') {
			equals = pos;
			pos++;
			continue;
		}
		if (depth == 0U && equals != SIZE_MAX) {
			if (pos == output_boundary) {
				source_end = pos;
				break;
			}
			if (handle->sql[pos] == ',') {
				source_end = pos;
				boundary_is_comma = 1;
				break;
			}
			if (merge_assignment &&
			    sqlparser_patch_merge_attached_delete_at(
				    handle->dialect,
				    handle->sql,
				    scan_end,
				    pos)) {
				source_end = pos;
				boundary_is_merge_action_clause = 1;
				break;
			}
			if (merge_assignment &&
			    sqlparser_patch_merge_when_at(
				    handle->dialect,
				    handle->sql,
				    scan_end,
				    pos)) {
				if (!merge_when_boundary_required) {
					return SQLPARSER_STATUS_OK;
				}
				source_end = pos;
				boundary_is_merge_when = 1;
				break;
			}
			if (handle->sql[pos] == ';') {
				source_end = pos;
				break;
			}
			if (sqlparser_patch_assignment_clause_at(
				    handle->dialect,
				    handle->sql,
				    scan_end,
				    equals + 1U,
				    pos)) {
				source_end = pos;
				boundary_is_merge_action_clause =
					merge_assignment &&
					(handle->dialect ==
						 SQLPARSER_DIALECT_ORACLE ||
					 handle->dialect ==
						 SQLPARSER_DIALECT_DAMENG ||
					 handle->dialect ==
						 SQLPARSER_DIALECT_KINGBASE_ORACLE) &&
					sqlparser_patch_source_word_at(
						handle->sql,
						scan_end,
						pos,
						"where");
				break;
			}
		}
		pos++;
	}
	while (source_end > source_start &&
	       isspace((unsigned char)handle->sql[source_end - 1U])) {
		source_end--;
	}
	if (depth != 0U || equals == SIZE_MAX || equals <= source_start ||
	    equals >= source_end ||
	    (merge_when_boundary_required && !boundary_is_merge_when &&
	     !boundary_is_merge_action_clause && !boundary_is_comma) ||
	    !sqlparser_patch_assignment_target_path_matches(
		    handle,
		    source_start,
		    equals,
		    anchor) ||
	    (boundary_is_comma &&
	     assignment_index + 1U >= target_count) ||
	    (!boundary_is_comma &&
	     assignment_index + 1U != target_count)) {
		return SQLPARSER_STATUS_OK;
	}
	*out_start = source_start;
	*out_end = source_end;
	if (out_value_start != NULL) {
		*out_value_start = sqlparser_public_skip_trivia(
			handle->dialect,
			handle->sql,
			equals + 1U);
		if (*out_value_start >= source_end) {
			return SQLPARSER_STATUS_OK;
		}
	}
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_select_trailing_clause_at(
	const char *sql,
	size_t length,
	size_t pos)
{
	return sqlparser_patch_source_word_at(sql, length, pos, "into") ||
		sqlparser_patch_source_word_at(sql, length, pos, "where") ||
		sqlparser_patch_source_word_at(sql, length, pos, "group") ||
		sqlparser_patch_source_word_at(sql, length, pos, "having") ||
		sqlparser_patch_source_word_at(sql, length, pos, "window") ||
		sqlparser_patch_source_word_at(sql, length, pos, "qualify") ||
		sqlparser_patch_source_word_at(sql, length, pos, "order") ||
		sqlparser_patch_source_word_at(sql, length, pos, "limit") ||
		sqlparser_patch_source_word_at(sql, length, pos, "offset") ||
		sqlparser_patch_source_word_at(sql, length, pos, "fetch") ||
		sqlparser_patch_source_word_at(sql, length, pos, "for") ||
		sqlparser_patch_source_word_at(sql, length, pos, "connect") ||
		sqlparser_patch_source_word_at(sql, length, pos, "start") ||
		sqlparser_patch_source_word_at(sql, length, pos, "model") ||
		sqlparser_patch_source_word_at(sql, length, pos, "union") ||
		sqlparser_patch_source_word_at(sql, length, pos, "intersect") ||
		sqlparser_patch_source_word_at(sql, length, pos, "except") ||
		sqlparser_patch_source_word_at(sql, length, pos, "minus");
}

static size_t sqlparser_patch_select_set_operator_length(
	const char *sql,
	size_t length,
	size_t pos)
{
	if (sqlparser_patch_source_word_at(sql, length, pos, "union")) {
		return 5U;
	}
	if (sqlparser_patch_source_word_at(sql, length, pos, "intersect")) {
		return 9U;
	}
	if (sqlparser_patch_source_word_at(sql, length, pos, "except")) {
		return 6U;
	}
	if (sqlparser_patch_source_word_at(sql, length, pos, "minus")) {
		return 5U;
	}
	return 0U;
}

static sqlparser_status_t sqlparser_patch_select_target_insert_source_offset(
	sqlparser_handle_t *handle,
	size_t statement_index,
	const PgQuery__SelectStmt *stmt,
	size_t target_index,
	size_t *out_offset,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const PgQuery__ResTarget *first_target;
	const PgQuery__ResTarget *last_target;
	size_t boundary_length;
	size_t boundary_location;
	size_t bracket_depth;
	size_t comma_count;
	size_t depth;
	size_t insertion_comma;
	size_t parser_select_location;
	size_t pos;
	size_t skipped;
	size_t source_boundary_end;
	size_t source_boundary_start;
	size_t source_first_end;
	size_t source_first_start;
	size_t source_select_end;
	size_t source_select_start;
	size_t set_operator_length;
	sqlparser_status_t status;
	int boundary_is_eof;
	int boundary_is_from;
	int comment;
	int source_supported;
	int token_seen;

	*out_supported = 0;
	if (handle == NULL || handle->sql == NULL ||
	    handle->parser_sql == NULL || stmt == NULL ||
	    stmt->n_target_list == 0U || stmt->target_list == NULL ||
	    target_index > stmt->n_target_list ||
	    stmt->into_clause != NULL ||
	    (stmt->op != PG_QUERY__SET_OPERATION__SET_OPERATION_UNDEFINED &&
	     stmt->op != PG_QUERY__SET_OPERATION__SETOP_NONE) ||
	    stmt->target_list[0] == NULL ||
	    stmt->target_list[stmt->n_target_list - 1U] == NULL ||
	    stmt->target_list[0]->node_case !=
		    PG_QUERY__NODE__NODE_RES_TARGET ||
	    stmt->target_list[stmt->n_target_list - 1U]->node_case !=
		    PG_QUERY__NODE__NODE_RES_TARGET) {
		return SQLPARSER_STATUS_OK;
	}
	first_target = stmt->target_list[0]->res_target;
	last_target =
		stmt->target_list[stmt->n_target_list - 1U]->res_target;
	if (first_target == NULL || last_target == NULL ||
	    first_target->location < 0 || last_target->location < 0 ||
	    (size_t)first_target->location >= handle->parser_sql_len ||
	    (size_t)last_target->location >= handle->parser_sql_len ||
	    first_target->location > last_target->location) {
		return SQLPARSER_STATUS_OK;
	}

	parser_select_location = SIZE_MAX;
	for (pos = 0U; pos < (size_t)first_target->location; pos++) {
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->parser_sql,
			pos);
		if (skipped != pos) {
			if (skipped > handle->parser_sql_len) {
				return SQLPARSER_STATUS_OK;
			}
			pos = skipped - 1U;
			continue;
		}
		if (sqlparser_patch_source_word_at(
			    handle->parser_sql,
			    handle->parser_sql_len,
			    pos,
			    "select")) {
			parser_select_location = pos;
		}
	}
	if (parser_select_location == SIZE_MAX) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_source_origin_span(
		handle,
		(int32_t)parser_select_location,
		6U,
		&source_select_start,
		&source_select_end,
		&source_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !source_supported ||
	    source_select_end - source_select_start != 6U ||
	    !sqlparser_patch_source_word_at(
		    handle->sql,
		    handle->sql_len,
		    source_select_start,
		    "select")) {
		return status;
	}

	boundary_location = SIZE_MAX;
	boundary_length = 0U;
	boundary_is_eof = 0;
	boundary_is_from = 0;
	depth = 0U;
	bracket_depth = 0U;
	for (pos = (size_t)last_target->location;
	     pos < handle->parser_sql_len;
	     pos++) {
		if (sqlparser_patch_comment_starts_at(
			    handle->dialect,
			    handle->parser_sql,
			    pos)) {
			return SQLPARSER_STATUS_OK;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->parser_sql,
			pos);
		if (skipped != pos) {
			if (skipped > handle->parser_sql_len) {
				return SQLPARSER_STATUS_OK;
			}
			pos = skipped - 1U;
			continue;
		}
		if (depth == 0U && bracket_depth == 0U &&
		    sqlparser_patch_source_word_at(
			    handle->parser_sql,
			    handle->parser_sql_len,
			    pos,
			    "from")) {
			if (stmt->n_from_clause == 0U) {
				return SQLPARSER_STATUS_OK;
			}
			boundary_location = pos;
			boundary_length = 4U;
			boundary_is_from = 1;
			break;
		}
		set_operator_length =
			depth == 0U && bracket_depth == 0U ?
				sqlparser_patch_select_set_operator_length(
					handle->parser_sql,
					handle->parser_sql_len,
					pos) :
				0U;
		if (set_operator_length != 0U) {
			boundary_location = pos;
			boundary_length = set_operator_length;
			break;
		}
		if (depth == 0U && bracket_depth == 0U &&
		    sqlparser_patch_select_trailing_clause_at(
			    handle->parser_sql,
			    handle->parser_sql_len,
			    pos)) {
			return SQLPARSER_STATUS_OK;
		}
		if (handle->parser_sql[pos] == '(') {
			depth++;
		} else if (handle->parser_sql[pos] == ')') {
			if (depth == 0U) {
				if (bracket_depth != 0U ||
				    stmt->n_from_clause != 0U) {
					return SQLPARSER_STATUS_OK;
				}
				boundary_location = pos;
				boundary_length = 1U;
				break;
			}
			depth--;
		} else if (handle->parser_sql[pos] == '[') {
			bracket_depth++;
		} else if (handle->parser_sql[pos] == ']') {
			if (bracket_depth == 0U) {
				return SQLPARSER_STATUS_OK;
			}
			bracket_depth--;
		} else if (depth == 0U && bracket_depth == 0U &&
			   handle->parser_sql[pos] == ',') {
			return SQLPARSER_STATUS_OK;
		} else if (depth == 0U && bracket_depth == 0U &&
			   handle->parser_sql[pos] == ';') {
			if (stmt->n_from_clause != 0U) {
				return SQLPARSER_STATUS_OK;
			}
			boundary_location = pos;
			boundary_length = 1U;
			break;
		}
	}
	if (boundary_location == SIZE_MAX) {
		if (stmt->n_from_clause != 0U || depth != 0U ||
		    bracket_depth != 0U) {
			return SQLPARSER_STATUS_OK;
		}
		boundary_is_eof = 1;
		source_boundary_start = handle->sql_len;
		while (source_boundary_start > source_select_end &&
		       isspace((unsigned char)handle->sql[
			       source_boundary_start - 1U])) {
			source_boundary_start--;
		}
		source_boundary_end = source_boundary_start;
		if (source_select_end >= source_boundary_start) {
			return SQLPARSER_STATUS_OK;
		}
	} else {
		if (boundary_length == 0U) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_source_origin_span(
			handle,
			(int32_t)boundary_location,
			boundary_length,
			&source_boundary_start,
			&source_boundary_end,
			&source_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (!source_supported && !boundary_is_from &&
		    stmt->n_from_clause == 0U &&
		    handle->parser_sql[boundary_location] == ';' &&
		    handle->control != NULL &&
		    statement_index < handle->control->unit_count &&
		    sqlparser_patch_control_surface_span_is_local(
			    handle,
			    statement_index,
			    source_select_start,
			    source_select_end)) {
			const sqlparser_control_unit_t *unit;

			unit = &handle->control->units[statement_index];
			source_boundary_start =
				unit->source_offset + unit->source_length;
			source_boundary_end = source_boundary_start;
			boundary_is_eof = 1;
			source_supported = 1;
		}
		if (!source_supported ||
		    (!boundary_is_eof &&
		     source_boundary_end - source_boundary_start !=
			     boundary_length) ||
		    source_select_end >= source_boundary_start) {
			return SQLPARSER_STATUS_OK;
		}
	}
	if (boundary_is_from) {
		if (!sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    source_boundary_start,
			    "from")) {
			return SQLPARSER_STATUS_OK;
		}
	} else if (!boundary_is_eof &&
		   handle->sql[source_boundary_start] !=
		   handle->parser_sql[boundary_location]) {
		return SQLPARSER_STATUS_OK;
	}

	comma_count = 0U;
	insertion_comma = SIZE_MAX;
	depth = 0U;
	bracket_depth = 0U;
	token_seen = 0;
	for (pos = source_select_end; pos < source_boundary_start; pos++) {
		comment = sqlparser_patch_comment_starts_at(
			handle->dialect,
			handle->sql,
			pos);
		if (comment && token_seen) {
			return SQLPARSER_STATUS_OK;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > source_boundary_start) {
				return SQLPARSER_STATUS_OK;
			}
			if (!comment) {
				token_seen = 1;
			}
			pos = skipped - 1U;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
			token_seen = 1;
		} else if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				return SQLPARSER_STATUS_OK;
			}
			depth--;
			token_seen = 1;
		} else if (handle->sql[pos] == '[') {
			bracket_depth++;
			token_seen = 1;
		} else if (handle->sql[pos] == ']') {
			if (bracket_depth == 0U) {
				return SQLPARSER_STATUS_OK;
			}
			bracket_depth--;
			token_seen = 1;
		} else if (depth == 0U && bracket_depth == 0U &&
			   handle->sql[pos] == ',') {
			comma_count++;
			if (comma_count == target_index) {
				insertion_comma = pos;
			}
		} else if (depth == 0U && bracket_depth == 0U &&
			   handle->sql[pos] == ';') {
			return SQLPARSER_STATUS_OK;
		} else if (!isspace((unsigned char)handle->sql[pos])) {
			token_seen = 1;
		}
	}
	if (!token_seen || depth != 0U || bracket_depth != 0U ||
	    comma_count + 1U != stmt->n_target_list) {
		return SQLPARSER_STATUS_OK;
	}
	if (target_index == 0U) {
		status = sqlparser_patch_target_source_span(
			handle,
			stmt->target_list[0],
			"from",
			0,
			&source_first_start,
			&source_first_end,
			&source_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !source_supported) {
			return status;
		}
		pos = sqlparser_public_skip_trivia(
			handle->dialect,
			handle->sql,
			source_select_end);
		if (pos >= source_boundary_start || pos != source_first_start) {
			return SQLPARSER_STATUS_OK;
		}
		*out_offset = pos;
	} else if (target_index < stmt->n_target_list) {
		if (insertion_comma == SIZE_MAX) {
			return SQLPARSER_STATUS_OK;
		}
		pos = insertion_comma + 1U;
		while (pos < source_boundary_start &&
		       isspace((unsigned char)handle->sql[pos])) {
			pos++;
		}
		if (pos >= source_boundary_start) {
			return SQLPARSER_STATUS_OK;
		}
		*out_offset = pos;
	} else {
		pos = source_boundary_start;
		while (pos > source_select_end &&
		       isspace((unsigned char)handle->sql[pos - 1U])) {
			pos--;
		}
		if (pos <= source_select_end) {
			return SQLPARSER_STATUS_OK;
		}
		*out_offset = pos;
	}
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static void sqlparser_patch_insert_target_spacing(
	const sqlparser_handle_t *handle,
	const PgQuery__SelectStmt *stmt,
	size_t target_index,
	size_t source_start,
	size_t *out_leading_space,
	size_t *out_trailing_space)
{
	const PgQuery__ResTarget *current;
	const PgQuery__ResTarget *previous;
	const PgQuery__ColumnRef *current_column_ref;
	const PgQuery__ColumnRef *previous_column_ref;
	const char *current_column;
	const char *previous_column;

	*out_leading_space = 0U;
	*out_trailing_space = 1U;
	if (handle == NULL || handle->sql == NULL || stmt == NULL ||
	    target_index == 0U ||
	    target_index >= stmt->n_target_list || stmt->target_list == NULL ||
	    source_start == 0U || source_start > handle->sql_len ||
	    handle->sql[source_start - 1U] != ',' ||
	    stmt->target_list[target_index - 1U] == NULL ||
	    stmt->target_list[target_index] == NULL ||
	    stmt->target_list[target_index - 1U]->node_case !=
		    PG_QUERY__NODE__NODE_RES_TARGET ||
	    stmt->target_list[target_index]->node_case !=
		    PG_QUERY__NODE__NODE_RES_TARGET) {
		return;
	}
	previous = stmt->target_list[target_index - 1U]->res_target;
	current = stmt->target_list[target_index]->res_target;
	if (previous == NULL || current == NULL || previous->val == NULL ||
	    current->val == NULL ||
	    previous->val->node_case != PG_QUERY__NODE__NODE_COLUMN_REF ||
	    current->val->node_case != PG_QUERY__NODE__NODE_COLUMN_REF) {
		return;
	}
	previous_column_ref = previous->val->column_ref;
	current_column_ref = current->val->column_ref;
	if (previous_column_ref == NULL || current_column_ref == NULL) {
		return;
	}
	if ((sqlparser_dialect_is_oracle_compatible(handle->dialect) ||
	     handle->dialect == SQLPARSER_DIALECT_DAMENG) &&
	    source_start >= 7U &&
	    (previous->name == NULL || previous->name[0] == '\0') &&
	    (current->name == NULL || current->name[0] == '\0') &&
	    previous_column_ref->n_fields == 1U &&
	    previous_column_ref->fields != NULL &&
	    current_column_ref->n_fields >= 2U &&
	    current_column_ref->fields != NULL &&
	    current_column_ref->fields[
		    current_column_ref->n_fields - 1U] != NULL &&
	    current_column_ref->fields[
		    current_column_ref->n_fields - 1U]->node_case ==
		    PG_QUERY__NODE__NODE_A_STAR &&
	    sqlparser_node_string_value(
		    previous_column_ref->fields[0],
		    &previous_column) &&
	    sqlparser_patch_source_word_at(
		    previous_column,
		    strlen(previous_column),
		    0U,
		    "rownum") &&
	    sqlparser_patch_source_word_at(
		    handle->sql,
		    source_start - 1U,
		    source_start - 7U,
		    "rownum")) {
		*out_leading_space = 1U;
		return;
	}
	if (sqlparser_dialect_is_mysql_compatible(handle->dialect) &&
	    source_start >= 2U && handle->sql[source_start - 2U] == '*' &&
	    (previous->name == NULL || previous->name[0] == '\0') &&
	    previous_column_ref->n_fields >= 2U &&
	    previous_column_ref->fields != NULL &&
	    previous_column_ref->fields[
		    previous_column_ref->n_fields - 1U] != NULL &&
	    previous_column_ref->fields[
		    previous_column_ref->n_fields - 1U]->node_case ==
		    PG_QUERY__NODE__NODE_A_STAR &&
	    current_column_ref->n_fields == 1U &&
	    current_column_ref->fields != NULL &&
	    sqlparser_node_string_value(
		    current_column_ref->fields[0],
		    &current_column) &&
	    sqlparser_patch_source_word_at(
		    current_column,
		    strlen(current_column),
		    0U,
		    "rownum") &&
	    sqlparser_patch_source_word_at(
		    handle->sql,
		    handle->sql_len,
		    source_start,
		    "rownum")) {
		*out_leading_space = 1U;
		*out_trailing_space = 0U;
	}
}

typedef struct {
	char *parts[3];
	size_t part_count;
	int32_t location;
	void *dialect_state;
} sqlparser_patch_identifier_path_t;

typedef struct {
	PgQuery__Node *node;
	const char **parts;
	sqlparser_identifier_path_view_t view;
} sqlparser_patch_assignment_target_t;

static void sqlparser_patch_identifier_path_clear(
	const sqlparser_handle_t *handle,
	sqlparser_patch_identifier_path_t *path)
{
	size_t index;

	if (path == NULL) {
		return;
	}
	for (index = 0U; index < sizeof(path->parts) / sizeof(path->parts[0]); index++) {
		free(path->parts[index]);
	}
	sqlparser_handle_discard_dialect_state(handle, path->dialect_state);
	memset(path, 0, sizeof(*path));
}

static void sqlparser_patch_assignment_target_clear(
	sqlparser_handle_t *handle,
	sqlparser_patch_assignment_target_t *target,
	int sweep_identifier_spellings)
{
	if (target == NULL) {
		return;
	}
	free(target->parts);
	sqlparser_free_proto_node(target->node);
	memset(target, 0, sizeof(*target));
	if (sweep_identifier_spellings) {
		sqlparser_handle_sweep_identifier_spellings(handle);
	}
}

static int sqlparser_patch_identifier_path_is_exact(
	const sqlparser_handle_t *handle,
	const char *sql_text,
	int32_t location,
	size_t part_count)
{
	const char *spelling;
	size_t cursor;
	size_t length;
	size_t spelling_length;
	size_t index;

	if (handle == NULL || sql_text == NULL || part_count == 0U ||
	    !sqlparser_proto_location_is_identifier_spelling(location)) {
		return 0;
	}
	length = strlen(sql_text);
	cursor = 0U;
	for (index = 0U; index < part_count; index++) {
		while (cursor < length &&
		       isspace((unsigned char)sql_text[cursor])) {
			cursor++;
		}
		spelling = NULL;
		spelling_length = 0U;
		if (!sqlparser_handle_identifier_spelling(
			    handle,
			    location,
			    index,
			    &spelling,
			    &spelling_length) ||
		    spelling == NULL ||
		    spelling_length == 0U ||
		    spelling_length > length - cursor ||
		    memcmp(sql_text + cursor, spelling, spelling_length) != 0) {
			return 0;
		}
		cursor += spelling_length;
		while (cursor < length &&
		       isspace((unsigned char)sql_text[cursor])) {
			cursor++;
		}
		if (index + 1U < part_count) {
			if (cursor >= length || sql_text[cursor] != '.') {
				return 0;
			}
			cursor++;
		}
	}
	while (cursor < length &&
	       isspace((unsigned char)sql_text[cursor])) {
		cursor++;
	}
	return cursor == length;
}

static sqlparser_status_t sqlparser_patch_parse_identifier_path(
	sqlparser_handle_t *handle,
	size_t statement_index,
	const char *sql_text,
	size_t max_part_count,
	const char *field_name,
	sqlparser_patch_identifier_path_t *out_path,
	sqlparser_error_t *out_error)
{
	PgQuery__ColumnRef *column_ref;
	PgQuery__Node *node;
	sqlparser_generated_source_t source;
	sqlparser_identifier_origin_map_t *origins;
	char *parser_sql;
	void *dialect_state;
	size_t index;
	sqlparser_status_t status;

	if (out_path == NULL || max_part_count == 0U ||
	    max_part_count > sizeof(out_path->parts) / sizeof(out_path->parts[0])) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"identifier path output is invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(out_path, 0, sizeof(*out_path));
	parser_sql = NULL;
	dialect_state = NULL;
	origins = NULL;
	node = NULL;
	status = sqlparser_preprocess_handle_sql_fragment_with_origins(
		handle,
		statement_index,
		sql_text,
		field_name,
		&parser_sql,
		&dialect_state,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	memset(&source, 0, sizeof(source));
	source.public_sql = sql_text;
	source.origins = origins;
	source.dialect = handle->dialect;
	source.spelling_handle = handle;
	source.candidate_dialect_state = dialect_state;
	source.statement_index = statement_index;
	status = sqlparser_parse_select_target_node_sql(
		parser_sql,
		&source,
		&node,
		out_error);
	sqlparser_identifier_origin_map_destroy(origins);
	free(parser_sql);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_handle_discard_dialect_state(handle, dialect_state);
		return status;
	}

	column_ref =
		node->node_case == PG_QUERY__NODE__NODE_RES_TARGET &&
			node->res_target != NULL &&
			(node->res_target->name == NULL ||
			 node->res_target->name[0] == '\0') &&
			node->res_target->val != NULL &&
			node->res_target->val->node_case ==
				PG_QUERY__NODE__NODE_COLUMN_REF ?
			node->res_target->val->column_ref :
			NULL;
	if (column_ref == NULL || column_ref->n_fields == 0U ||
	    column_ref->n_fields > max_part_count || column_ref->fields == NULL) {
		status = SQLPARSER_STATUS_UNSUPPORTED;
		sqlparser_error_set_message(
			out_error,
			status,
			max_part_count == 1U ?
				"column name must contain exactly one identifier" :
				"relation SQL must contain one identifier path with at most three parts");
	} else {
		for (index = 0U; index < column_ref->n_fields; index++) {
			PgQuery__Node *field;

			field = column_ref->fields[index];
			if (field == NULL ||
			    field->node_case != PG_QUERY__NODE__NODE_STRING ||
			    field->string == NULL ||
			    field->string->sval == NULL ||
			    field->string->sval[0] == '\0') {
				status = SQLPARSER_STATUS_UNSUPPORTED;
				sqlparser_error_set_message(
					out_error,
					status,
					"identifier path contains an invalid component");
				break;
			}
			out_path->parts[index] =
				sqlparser_strdup(field->string->sval);
			if (out_path->parts[index] == NULL) {
				status = SQLPARSER_STATUS_NO_MEMORY;
				sqlparser_error_set_message(
					out_error,
					status,
					"out of memory");
				break;
			}
		}
		if (status == SQLPARSER_STATUS_OK &&
		    !sqlparser_patch_identifier_path_is_exact(
			    handle,
			    sql_text,
			    column_ref->location,
			    column_ref->n_fields)) {
			status = SQLPARSER_STATUS_UNSUPPORTED;
			sqlparser_error_set_message(
				out_error,
				status,
				"identifier path must contain only identifiers and dot separators");
		}
		if (status == SQLPARSER_STATUS_OK) {
			out_path->part_count = column_ref->n_fields;
			out_path->location = column_ref->location;
			out_path->dialect_state = dialect_state;
			dialect_state = NULL;
		}
	}
	sqlparser_free_proto_node(node);
	sqlparser_handle_discard_dialect_state(handle, dialect_state);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_patch_identifier_path_clear(handle, out_path);
	}
	return status;
}

static sqlparser_status_t sqlparser_patch_parse_assignment_target(
	sqlparser_handle_t *handle,
	size_t statement_index,
	const char *sql_text,
	sqlparser_patch_assignment_target_t *out_target,
	sqlparser_error_t *out_error)
{
	PgQuery__ColumnRef *column_ref;
	PgQuery__Node *node;
	sqlparser_generated_source_t source;
	sqlparser_identifier_origin_map_t *origins;
	char *canonical_sql;
	char *parser_sql;
	void *dialect_state;
	size_t index;
	sqlparser_status_t status;

	if (handle == NULL || sql_text == NULL || sql_text[0] == '\0' ||
	    out_target == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"assignment target SQL must not be NULL or empty");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(out_target, 0, sizeof(*out_target));
	parser_sql = NULL;
	dialect_state = NULL;
	origins = NULL;
	node = NULL;
	status = sqlparser_preprocess_handle_sql_fragment_with_origins(
		handle,
		statement_index,
		sql_text,
		"assignment target SQL",
		&parser_sql,
		&dialect_state,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	memset(&source, 0, sizeof(source));
	source.public_sql = sql_text;
	source.origins = origins;
	source.dialect = handle->dialect;
	source.spelling_handle = handle;
	source.candidate_dialect_state = dialect_state;
	source.statement_index = statement_index;
	status = sqlparser_parse_select_target_node_sql(
		parser_sql,
		&source,
		&node,
		out_error);
	sqlparser_identifier_origin_map_destroy(origins);
	free(parser_sql);
	sqlparser_handle_discard_dialect_state(handle, dialect_state);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	column_ref =
		node->node_case == PG_QUERY__NODE__NODE_RES_TARGET &&
			node->res_target != NULL &&
			(node->res_target->name == NULL ||
			 node->res_target->name[0] == '\0') &&
			node->res_target->val != NULL &&
			node->res_target->val->node_case ==
				PG_QUERY__NODE__NODE_COLUMN_REF ?
			node->res_target->val->column_ref :
			NULL;
	if (column_ref == NULL || column_ref->n_fields == 0U ||
	    column_ref->fields == NULL ||
	    column_ref->n_fields > SIZE_MAX / sizeof(*out_target->parts)) {
		sqlparser_free_proto_node(node);
		sqlparser_handle_sweep_identifier_spellings(handle);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"assignment target must contain one identifier path");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	out_target->parts = (const char **)calloc(
		column_ref->n_fields,
		sizeof(*out_target->parts));
	if (out_target->parts == NULL) {
		sqlparser_free_proto_node(node);
		sqlparser_handle_sweep_identifier_spellings(handle);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	out_target->node = node;
	for (index = 0U; index < column_ref->n_fields; index++) {
		PgQuery__Node *field;

		field = column_ref->fields[index];
		if (field == NULL ||
		    field->node_case != PG_QUERY__NODE__NODE_STRING ||
		    field->string == NULL || field->string->sval == NULL ||
		    field->string->sval[0] == '\0') {
			sqlparser_patch_assignment_target_clear(
				handle,
				out_target,
				1);
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_UNSUPPORTED,
				"assignment target contains an invalid identifier component");
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
		out_target->parts[index] = field->string->sval;
	}
	out_target->view.parts = out_target->parts;
	out_target->view.part_count = column_ref->n_fields;
	if (handle->dialect == SQLPARSER_DIALECT_DAMENG) {
		size_t target_relation_index;

		target_relation_index = 0U;
		if (sqlparser_dameng_statement_multi_update_target_index(
			    handle->dialect_state,
			    statement_index,
			    &target_relation_index)) {
			return SQLPARSER_STATUS_OK;
		}
	}
	if (sqlparser_proto_location_is_identifier_spelling(
		    column_ref->location)) {
		if (!sqlparser_patch_identifier_path_is_exact(
			    handle,
			    sql_text,
			    column_ref->location,
			    column_ref->n_fields)) {
			sqlparser_patch_assignment_target_clear(
				handle,
				out_target,
				1);
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_UNSUPPORTED,
				"assignment target must contain only identifiers and dot separators");
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
		return SQLPARSER_STATUS_OK;
	}

	canonical_sql = NULL;
	status = sqlparser_render_identifier_path_sql(
		handle,
		&out_target->view,
		&canonical_sql,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_patch_assignment_target_clear(handle, out_target, 1);
		return status;
	}
	if (strcmp(canonical_sql, sql_text) != 0) {
		free(canonical_sql);
		sqlparser_patch_assignment_target_clear(handle, out_target, 1);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"assignment target must contain only identifiers and dot separators");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	free(canonical_sql);
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_plan_relation_surface_edits(
	sqlparser_handle_t *handle,
	size_t statement_index,
	PgQuery__RangeVar *relation,
	PgQuery__RangeVar *duplicate_relation,
	const sqlparser_relation_bindings_t *bindings,
	const sqlparser_patch_identifier_path_t *path,
	const char *sql_text,
	sqlparser_surface_source_edits_t *edits,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const char *spelling;
	size_t index;
	size_t replacement_length;
	size_t source_end;
	size_t source_start;
	size_t spelling_length;
	sqlparser_status_t status;
	int edit_supported;
	int qualifier_present;
	int span_supported;
	int surface_eligible;

	*out_supported = 0;
	if (sqlparser_dialect_is_sqlserver_compatible(handle->dialect)) {
		if (handle->control != NULL) {
			surface_eligible =
				sqlparser_patch_sqlserver_control_surface_eligible(
					handle,
					statement_index);
		} else {
			status = sqlparser_patch_sqlserver_surface_eligible(
				handle,
				statement_index,
				&surface_eligible,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
		}
		if (!surface_eligible) {
			return SQLPARSER_STATUS_OK;
		}
	}
	if (relation == NULL || bindings == NULL || path == NULL ||
	    path->part_count == 0U || sql_text == NULL || edits == NULL ||
	    (bindings->column_ref_count > 0U &&
	     bindings->column_refs == NULL) ||
	    (bindings->assignment_target_count > 0U &&
	     bindings->assignment_targets == NULL)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"relation surface edit inputs are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	replacement_length = strlen(sql_text);
	if (bindings->column_ref_count > 0U ||
	    bindings->assignment_target_count > 0U) {
		spelling = NULL;
		spelling_length = 0U;
		if (path->part_count != 1U ||
		    !sqlparser_handle_identifier_spelling(
			    handle,
			    path->location,
			    0U,
			    &spelling,
			    &spelling_length) ||
		    spelling == NULL || spelling_length != replacement_length ||
		    memcmp(spelling, sql_text, replacement_length) != 0) {
			return SQLPARSER_STATUS_OK;
		}
	}
	status = sqlparser_patch_relation_source_span(
		handle,
		relation,
		edits,
		&source_start,
		&source_end,
		&span_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !span_supported) {
		return status;
	}
	if (!sqlparser_patch_control_surface_span_is_local(
		    handle,
		    statement_index,
		    source_start,
		    source_end)) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_surface_edit_insert_deduplicated(
		edits,
		source_start,
		source_end,
		sql_text,
		replacement_length,
		NULL,
		&edit_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !edit_supported) {
		return status;
	}
	if (duplicate_relation != NULL && duplicate_relation != relation) {
		status = sqlparser_patch_relation_source_span(
			handle,
			duplicate_relation,
			edits,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !span_supported) {
			return status;
		}
		if (!sqlparser_patch_control_surface_span_is_local(
			    handle,
			    statement_index,
			    source_start,
			    source_end)) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_surface_edit_insert_deduplicated(
			edits,
			source_start,
			source_end,
			sql_text,
			replacement_length,
			NULL,
			&edit_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !edit_supported) {
			return status;
		}
	}
	for (index = 0U; index < bindings->column_ref_count; index++) {
		status = sqlparser_patch_column_qualifier_source_span(
			handle,
			bindings->column_refs[index],
			edits,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !span_supported) {
			return status;
		}
		if (!sqlparser_patch_control_surface_span_is_local(
			    handle,
			    statement_index,
			    source_start,
			    source_end)) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_surface_edit_insert_deduplicated(
			edits,
			source_start,
			source_end,
			sql_text,
			replacement_length,
			NULL,
			&edit_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !edit_supported) {
			return status;
		}
	}
	for (index = 0U;
	     index < bindings->assignment_target_count;
	     index++) {
		status = sqlparser_patch_assignment_qualifier_source_span(
			handle,
			relation,
			bindings->assignment_targets[index],
			edits,
			&source_start,
			&source_end,
			&qualifier_present,
			&span_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !span_supported) {
			return status;
		}
		if (!qualifier_present) {
			continue;
		}
		if (!sqlparser_patch_control_surface_span_is_local(
			    handle,
			    statement_index,
			    source_start,
			    source_end)) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_surface_edit_insert_deduplicated(
			edits,
			source_start,
			source_end,
			sql_text,
			replacement_length,
			NULL,
			&edit_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !edit_supported) {
			return status;
		}
	}
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_set_relation_sql(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const char *sql_text,
	sqlparser_surface_source_edits_t *surface_edits,
	int *in_out_surface_complete,
	sqlparser_error_t *out_error)
{
	ProtobufCMessage *message;
	PgQuery__RangeVar *relation;
	PgQuery__RangeVar *selected_relation;
	PgQuery__RangeVar *duplicate_relation;
	sqlparser_relation_bindings_t bindings;
	sqlparser_patch_identifier_path_t path;
	const char *spellings[3];
	const char *values[3];
	const char *spelling;
	void *dialect_state;
	size_t first_part;
	size_t index;
	sqlparser_status_t status;
	int surface_supported;

	if (selector == NULL ||
	    selector->kind != SQLPARSER_SELECTOR_KIND_RELATION ||
	    sql_text == NULL || surface_edits == NULL ||
	    in_out_surface_complete == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "selector kind must be relation");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	memset(&bindings, 0, sizeof(bindings));
	status = sqlparser_patch_parse_identifier_path(
		handle,
		selector->statement_index,
		sql_text,
		3U,
		"relation SQL",
		&path,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}

	message = NULL;
	status = sqlparser_search_statement_messages(
		handle,
		selector->statement_index,
		&pg_query__range_var__descriptor,
		NULL,
		1,
		selector->item_index,
		NULL,
		&message,
		out_error);
	if (status == SQLPARSER_STATUS_OK && message == NULL) {
		status = SQLPARSER_STATUS_INVALID_ARGUMENT;
		sqlparser_error_set_message(out_error, status, "relation selector is out of range");
	}
	if (status == SQLPARSER_STATUS_OK) {
		selected_relation = (PgQuery__RangeVar *)message;
		status = sqlparser_find_duplicate_delete_relation(
			handle,
			selector->statement_index,
			selected_relation,
			&relation,
			&duplicate_relation,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_collect_relation_bindings(
			handle,
			selector->statement_index,
			relation,
			&bindings,
			out_error);
	}
	if (status == SQLPARSER_STATUS_OK && *in_out_surface_complete) {
		status = sqlparser_patch_plan_relation_surface_edits(
			handle,
			selector->statement_index,
			relation,
			duplicate_relation,
			&bindings,
			&path,
			sql_text,
			surface_edits,
			&surface_supported,
			out_error);
		if (status == SQLPARSER_STATUS_OK && !surface_supported) {
			sqlparser_surface_source_edits_release(surface_edits);
			*in_out_surface_complete = 0;
		}
	}
	if (status == SQLPARSER_STATUS_OK) {
		spellings[0] = NULL;
		spellings[1] = NULL;
		spellings[2] = NULL;
		values[0] = "";
		values[1] = "";
		values[2] = "";
		first_part = 3U - path.part_count;
		for (index = 0U; index < path.part_count; index++) {
			values[first_part + index] = path.parts[index];
			spelling = NULL;
			if (!sqlparser_handle_identifier_spelling(
				    handle,
				    path.location,
				    index,
				    &spelling,
				    NULL) ||
			    spelling == NULL) {
				status = SQLPARSER_STATUS_INTERNAL_ERROR;
				sqlparser_error_set_message(
					out_error,
					status,
					"relation patch identifier spelling is missing");
				break;
			}
			spellings[first_part + index] = spelling;
		}
		if (status == SQLPARSER_STATUS_OK) {
			dialect_state = path.dialect_state;
			path.dialect_state = NULL;
			status = sqlparser_replace_relation_and_bound_qualifiers(
				handle,
				selector->statement_index,
				relation,
				duplicate_relation,
				&bindings,
				values,
				spellings,
				dialect_state,
				out_error);
		}
	}
	sqlparser_relation_bindings_clear(&bindings);
	sqlparser_patch_identifier_path_clear(handle, &path);
	return status;
}

static int sqlparser_patch_node_is_value_expression(const PgQuery__Node *node)
{
	if (node == NULL) {
		return 0;
	}
	switch (node->node_case) {
		case PG_QUERY__NODE__NODE_A_CONST:
		case PG_QUERY__NODE__NODE_COLUMN_REF:
		case PG_QUERY__NODE__NODE_PARAM_REF:
		case PG_QUERY__NODE__NODE_A_EXPR:
		case PG_QUERY__NODE__NODE_BOOL_EXPR:
		case PG_QUERY__NODE__NODE_FUNC_CALL:
		case PG_QUERY__NODE__NODE_TYPE_CAST:
		case PG_QUERY__NODE__NODE_COLLATE_CLAUSE:
		case PG_QUERY__NODE__NODE_A_INDIRECTION:
		case PG_QUERY__NODE__NODE_A_ARRAY_EXPR:
		case PG_QUERY__NODE__NODE_ARRAY_EXPR:
		case PG_QUERY__NODE__NODE_NULL_TEST:
		case PG_QUERY__NODE__NODE_BOOLEAN_TEST:
		case PG_QUERY__NODE__NODE_SUB_LINK:
		case PG_QUERY__NODE__NODE_CASE_EXPR:
		case PG_QUERY__NODE__NODE_CASE_WHEN:
		case PG_QUERY__NODE__NODE_ROW_EXPR:
		case PG_QUERY__NODE__NODE_ROW_COMPARE_EXPR:
		case PG_QUERY__NODE__NODE_COALESCE_EXPR:
		case PG_QUERY__NODE__NODE_MIN_MAX_EXPR:
		case PG_QUERY__NODE__NODE_SQLVALUE_FUNCTION:
		case PG_QUERY__NODE__NODE_SET_TO_DEFAULT:
			return 1;
		default:
			return 0;
	}
}

static int sqlparser_patch_value_slot_is_variable_set_arg(
	const PgQuery__Node *statement,
	PgQuery__Node **value_slot)
{
	PgQuery__VariableSetStmt *set_stmt;
	size_t index;

	if (statement == NULL ||
	    statement->node_case != PG_QUERY__NODE__NODE_VARIABLE_SET_STMT ||
	    statement->variable_set_stmt == NULL ||
	    value_slot == NULL) {
		return 0;
	}

	set_stmt = statement->variable_set_stmt;
	for (index = 0U; index < set_stmt->n_args; index++) {
		if (&set_stmt->args[index] == value_slot) {
			return 1;
		}
	}
	return 0;
}

static sqlparser_status_t sqlparser_patch_set_value_sql(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const char *sql_text,
	const sqlparser_literal_value_t *literal,
	int require_literal,
	sqlparser_error_t *out_error)
{
	PgQuery__Node *statement;
	PgQuery__Node **value_slot;
	PgQuery__Node *replacement;
	PgQuery__Node *semantic_replacement;
	sqlparser_literal_view_t literal_view;
	sqlparser_status_t status;
	char *parser_sql;
	sqlparser_generated_source_t source;
	sqlparser_identifier_origin_map_t *origins;
	void *dialect_state;
	int variable_set_arg;

	if (selector == NULL || selector->kind != SQLPARSER_SELECTOR_KIND_VALUE) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "selector kind must be value");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	parser_sql = NULL;
	origins = NULL;
	dialect_state = NULL;
	replacement = NULL;
	semantic_replacement = NULL;
	statement = NULL;
	value_slot = NULL;
	variable_set_arg = 0;
	status = sqlparser_get_statement_node(handle, selector->statement_index, &statement, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_get_statement_node_slot_by_index(
		handle,
		selector->statement_index,
		selector->item_index,
		&value_slot,
		NULL,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (value_slot == NULL || *value_slot == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "value selector node is missing");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	variable_set_arg = sqlparser_patch_value_slot_is_variable_set_arg(statement, value_slot);
	semantic_replacement = sqlparser_unwrap_grouping_node(*value_slot);
	if (!variable_set_arg && literal != NULL &&
	    literal->kind == SQLPARSER_LITERAL_KIND_STRING &&
	    semantic_replacement != NULL &&
	    semantic_replacement->node_case == PG_QUERY__NODE__NODE_A_CONST &&
	    semantic_replacement->a_const != NULL &&
	    semantic_replacement->a_const->val_case == PG_QUERY__A__CONST__VAL_SVAL) {
		status = sqlparser_validate_handle_sql_input(handle, sql_text, "value SQL", out_error);
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_a_const_set_literal(semantic_replacement->a_const, literal, out_error);
		}
		return status == SQLPARSER_STATUS_OK ?
			sqlparser_handle_commit_ast(handle, out_error) : status;
	}
	status = sqlparser_preprocess_handle_sql_fragment_for_mutation(
		handle,
		selector->statement_index,
		sql_text,
		"value SQL",
		&parser_sql,
		&dialect_state,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	memset(&source, 0, sizeof(source));
	source.public_sql = sql_text;
	source.origins = origins;
	source.dialect = handle->dialect;
	source.spelling_handle = handle;
	source.candidate_dialect_state = dialect_state;
	source.statement_index = selector->statement_index;
	if (variable_set_arg) {
		status = sqlparser_parse_variable_set_arg_node_sql(
			parser_sql,
			&source,
			&replacement,
			out_error);
	} else {
		status = sqlparser_parse_update_assignment_node_sql(
			parser_sql,
			&source,
			&replacement,
			out_error);
	}
	sqlparser_identifier_origin_map_destroy(origins);
	free(parser_sql);
	parser_sql = NULL;
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_handle_discard_dialect_state(handle, dialect_state);
		return status;
	}
	if (require_literal) {
		semantic_replacement = sqlparser_unwrap_grouping_node(replacement);
		if (semantic_replacement == NULL ||
		    semantic_replacement->node_case !=
			    PG_QUERY__NODE__NODE_A_CONST ||
		    semantic_replacement->a_const == NULL) {
			sqlparser_free_proto_node(replacement);
			sqlparser_handle_discard_dialect_state(
				handle, dialect_state);
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_UNSUPPORTED,
				"replacement SQL is not a literal");
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
		memset(&literal_view, 0, sizeof(literal_view));
		status = sqlparser_fill_literal_view_from_a_const(
			semantic_replacement->a_const,
			&literal_view,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_free_proto_node(replacement);
			sqlparser_handle_discard_dialect_state(
				handle, dialect_state);
			return status;
		}
	}
	if (!variable_set_arg && !sqlparser_patch_node_is_value_expression(*value_slot)) {
		sqlparser_free_proto_node(replacement);
		sqlparser_handle_discard_dialect_state(handle, dialect_state);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "value selector does not target an expression node");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}

	sqlparser_free_proto_node(*value_slot);
	*value_slot = replacement;
	replacement = NULL;
	return sqlparser_handle_commit_ast_with_dialect_state(
		handle, dialect_state, out_error);
}

static sqlparser_status_t sqlparser_patch_set_legacy_literal_sql(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const char *sql_text,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t value_selector;
	size_t node_index;
	sqlparser_status_t status;

	if (selector == NULL ||
	    (selector->kind != SQLPARSER_SELECTOR_KIND_LITERAL &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_WHERE_LITERAL)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"selector kind must be literal or where_literal");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_find_statement_literal_node(
		handle,
		selector->statement_index,
		selector->item_index,
		selector->kind == SQLPARSER_SELECTOR_KIND_WHERE_LITERAL,
		NULL,
		&node_index,
		NULL,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	memset(&value_selector, 0, sizeof(value_selector));
	value_selector.kind = SQLPARSER_SELECTOR_KIND_VALUE;
	value_selector.statement_index = selector->statement_index;
	value_selector.item_index = node_index;
	return sqlparser_patch_set_value_sql(
		handle,
		&value_selector,
		sql_text,
		NULL,
		1,
		out_error);
}

static sqlparser_status_t sqlparser_patch_render_string_literal_sql(
	const char *value,
	int backslash_escapes,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	char *sql;
	size_t len;
	size_t escape_count;
	size_t index;
	size_t out_index;

	if (value == NULL || out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "string literal arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	len = strlen(value);
	escape_count = 0U;
	if (strchr(value, '\'') != NULL || (backslash_escapes && strchr(value, '\\') != NULL)) {
		for (index = 0U; index < len; index++) {
			if (value[index] == '\'' || (backslash_escapes && value[index] == '\\')) escape_count++;
		}
	}
	if (len > SIZE_MAX - escape_count - 3U) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "literal SQL is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	sql = (char *)malloc(len + escape_count + 3U);
	if (sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	out_index = 0U;
	sql[out_index++] = '\'';
	if (escape_count == 0U) {
		memcpy(sql + out_index, value, len);
		out_index += len;
	} else {
		for (index = 0U; index < len; index++) {
			sql[out_index++] = value[index];
			if (value[index] == '\'' || (backslash_escapes && value[index] == '\\')) {
				sql[out_index++] = value[index];
			}
		}
	}
	sql[out_index++] = '\'';
	sql[out_index] = '\0';
	*out_sql = sql;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_render_typed_string_sql(
	sqlparser_dialect_t dialect, const sqlparser_literal_value_t *value,
	char **out_sql, sqlparser_error_t *out_error)
{
	const char *charset = sqlparser_dialect_string_charset(value->string_type);
	const char *prefix = "", *suffix = "";
	const char *text = value->string_value;
	uint8_t type = value->string_type;
	char *quoted = NULL, *sql;
	char delimiter[48];
	size_t length, prefix_length, suffix_length, charset_length, i;
	int mysql = sqlparser_dialect_is_mysql_compatible(dialect);
	int postgres = dialect == SQLPARSER_DIALECT_POSTGRESQL || dialect == SQLPARSER_DIALECT_VASTBASE_POSTGRESQL ||
		dialect == SQLPARSER_DIALECT_KINGBASE_POSTGRESQL || dialect == SQLPARSER_DIALECT_KINGBASE_ORACLE;
	int oracle = sqlparser_dialect_is_oracle_or_dameng_compatible(dialect);
	int raw = 0;
	sqlparser_status_t status;
	if (text == NULL) goto invalid;
	if (charset != NULL) {
		unsigned form = (type - 13U) % 5U;
		if (!mysql) goto unsupported;
		type = form == 0U ? SQLPARSER_STRING_TYPE_PLAIN : (uint8_t)(SQLPARSER_STRING_TYPE_HEX + form - 1U);
	}
	switch (type) {
		case SQLPARSER_STRING_TYPE_AUTO:
		case SQLPARSER_STRING_TYPE_PLAIN: break;
		case SQLPARSER_STRING_TYPE_NATIONAL: prefix = "N"; break;
		case SQLPARSER_STRING_TYPE_ORACLE_U:
			if (dialect != SQLPARSER_DIALECT_ORACLE) goto unsupported;
			prefix = "U"; break;
		case SQLPARSER_STRING_TYPE_ALTERNATIVE:
		case SQLPARSER_STRING_TYPE_NATIONAL_ALTERNATIVE:
			if (!oracle) goto unsupported;
			prefix = type == SQLPARSER_STRING_TYPE_ALTERNATIVE ? "q'[" : "nq'[";
			suffix = "]'"; raw = 1;
			if (strstr(text, suffix) != NULL) {
				static const char delimiters[] = "!~^#|%/";
				for (i = 0U; delimiters[i] != '\0'; i++) {
					char close[3] = {delimiters[i], '\'', '\0'};
					if (strstr(text, close) == NULL) break;
				}
				if (delimiters[i] == '\0') goto invalid;
				(void)snprintf(delimiter, sizeof(delimiter), "%sq'%c", type == SQLPARSER_STRING_TYPE_NATIONAL_ALTERNATIVE ? "n" : "", delimiters[i]);
				prefix = delimiter;
				delimiter[16] = delimiters[i]; delimiter[17] = '\''; delimiter[18] = '\0'; suffix = delimiter + 16;
			}
			break;
		case SQLPARSER_STRING_TYPE_ESCAPE:
			if (!postgres) goto unsupported;
			prefix = "E"; break;
		case SQLPARSER_STRING_TYPE_UNICODE_ESCAPE:
			if (!postgres) goto unsupported;
			prefix = "U&"; break;
		case SQLPARSER_STRING_TYPE_DOLLAR:
			if (!postgres) goto unsupported;
			prefix = suffix = "$$"; raw = 1;
			if (strstr(text, "$$") != NULL) {
				for (i = 0U;; i++) {
					(void)snprintf(delimiter, sizeof(delimiter), "$literal%lu$", (unsigned long)i);
					if (strstr(text, delimiter) == NULL) break;
				}
				prefix = suffix = delimiter;
			}
			break;
		case SQLPARSER_STRING_TYPE_HEX:
		case SQLPARSER_STRING_TYPE_BIT:
			if (!mysql && !postgres) goto unsupported;
			prefix = type == SQLPARSER_STRING_TYPE_HEX ? "X'" : "B'"; suffix = "'"; raw = 1; break;
		case SQLPARSER_STRING_TYPE_HEX_0X:
			if (!mysql && !sqlparser_dialect_is_sqlserver_compatible(dialect) && dialect != SQLPARSER_DIALECT_DAMENG) goto unsupported;
			prefix = "0x"; raw = 1; break;
		case SQLPARSER_STRING_TYPE_BIT_0B:
			if (!mysql) goto unsupported;
			prefix = "0b"; raw = 1; break;
		default: goto invalid;
	}
	length = strlen(text);
	if (type >= SQLPARSER_STRING_TYPE_HEX && type <= SQLPARSER_STRING_TYPE_BIT_0B) {
		for (i = 0U; i < length; i++) {
			if (type >= SQLPARSER_STRING_TYPE_BIT ? text[i] != '0' && text[i] != '1' : !isxdigit((unsigned char)text[i])) goto invalid;
		}
		if ((mysql && type == SQLPARSER_STRING_TYPE_HEX && (length & 1U)) ||
		    ((type == SQLPARSER_STRING_TYPE_HEX_0X || type == SQLPARSER_STRING_TYPE_BIT_0B) && length == 0U)) goto invalid;
	}
	if (!raw) {
		status = sqlparser_patch_render_string_literal_sql(text,
			mysql || type == SQLPARSER_STRING_TYPE_ESCAPE || type == SQLPARSER_STRING_TYPE_UNICODE_ESCAPE,
			&quoted, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		text = quoted; length = strlen(text);
	}
	prefix_length = strlen(prefix); suffix_length = strlen(suffix);
	charset_length = charset != NULL ? strlen(charset) + 1U + (type == SQLPARSER_STRING_TYPE_PLAIN ? 0U : 1U) : 0U;
	if (length > SIZE_MAX - prefix_length - suffix_length - charset_length - 1U) {
		free(quoted); sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "literal SQL is too large"); return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	sql = (char *)malloc(charset_length + prefix_length + length + suffix_length + 1U);
	if (sql == NULL) { free(quoted); sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory"); return SQLPARSER_STATUS_NO_MEMORY; }
	i = 0U;
	if (charset != NULL) { sql[i++] = '_'; memcpy(sql + i, charset, strlen(charset)); i += strlen(charset); if (type != SQLPARSER_STRING_TYPE_PLAIN) sql[i++] = ' '; }
	memcpy(sql + i, prefix, prefix_length); i += prefix_length;
	memcpy(sql + i, text, length); i += length;
	memcpy(sql + i, suffix, suffix_length); sql[i + suffix_length] = '\0';
	free(quoted); *out_sql = sql; return SQLPARSER_STATUS_OK;
unsupported:
	sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "string_type is not supported by this dialect"); return SQLPARSER_STATUS_UNSUPPORTED;
invalid:
	sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "string_type or string literal content is invalid"); return SQLPARSER_STATUS_INVALID_ARGUMENT;
}

static sqlparser_status_t sqlparser_patch_render_literal_sql(
	sqlparser_dialect_t dialect,
	const sqlparser_literal_value_t *value,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	char buffer[64];

	if (out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "literal SQL output must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (value == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "literal must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	switch (value->kind) {
		case SQLPARSER_LITERAL_KIND_NULL:
			*out_sql = sqlparser_strdup("NULL");
			break;
		case SQLPARSER_LITERAL_KIND_STRING:
			if (value->string_type != SQLPARSER_STRING_TYPE_AUTO)
				return sqlparser_patch_render_typed_string_sql(dialect, value, out_sql, out_error);
			return sqlparser_patch_render_string_literal_sql(value->string_value,
				sqlparser_dialect_is_mysql_compatible(dialect), out_sql, out_error);
		case SQLPARSER_LITERAL_KIND_INTEGER:
			(void)snprintf(buffer, sizeof(buffer), "%lld", value->integer_value);
			*out_sql = sqlparser_strdup(buffer);
			break;
		case SQLPARSER_LITERAL_KIND_FLOAT:
			if (value->float_value == NULL) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "float literal requires float_value");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			*out_sql = sqlparser_strdup(value->float_value);
			break;
		case SQLPARSER_LITERAL_KIND_BOOLEAN:
			*out_sql = sqlparser_strdup(value->boolean_value ? "TRUE" : "FALSE");
			break;
		case SQLPARSER_LITERAL_KIND_UNKNOWN:
		default:
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "literal kind is invalid");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (*out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_portable_literal_sql(
	const sqlparser_handle_t *handle,
	const char *sql)
{
	const char *cursor;
	int digits = 0;

	if (sql[0] == '\'' &&
	    !(sqlparser_dialect_is_mysql_compatible(handle->dialect) && strchr(sql, '\\') != NULL)) {
		return sqlparser_public_skip_quoted_or_comment(handle->dialect, sql, 0U) == strlen(sql);
	}
	cursor = sql;
	if (*cursor == '+' || *cursor == '-') cursor++;
	while (*cursor >= '0' && *cursor <= '9') { cursor++; digits = 1; }
	if (*cursor == '.') {
		cursor++;
		while (*cursor >= '0' && *cursor <= '9') { cursor++; digits = 1; }
	}
	if (!digits) return 0;
	if (*cursor == 'e' || *cursor == 'E') {
		cursor++;
		if (*cursor == '+' || *cursor == '-') cursor++;
		if (*cursor < '0' || *cursor > '9') return 0;
		while (*cursor >= '0' && *cursor <= '9') cursor++;
	}
	return *cursor == '\0';
}

static sqlparser_status_t sqlparser_patch_render_source_selector_sql(
	const sqlparser_handle_t *handle,
	const char *selector_text,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	sqlparser_status_t status;

	if (handle == NULL || selector_text == NULL || out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "source selector arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	status = sqlparser_patch_parse_selector(selector_text, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	switch (selector.kind) {
		case SQLPARSER_SELECTOR_KIND_INSERT_CELL:
			return sqlparser_selector_insert_cell_sql(handle, &selector, out_sql, out_error);
		case SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL:
			return sqlparser_patch_render_merge_insert_cell_source_sql(
				handle,
				&selector,
				out_sql,
				out_error);
		case SQLPARSER_SELECTOR_KIND_SELECT_TARGET:
			return sqlparser_selector_select_target_sql(handle, &selector, out_sql, out_error);
		case SQLPARSER_SELECTOR_KIND_DML_RESULT_TARGET:
			return sqlparser_dml_result_target_sql(handle, &selector, out_sql, out_error);
		case SQLPARSER_SELECTOR_KIND_ASSIGNMENT:
		case SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT:
			return sqlparser_selector_update_assignment_sql(handle, &selector, out_sql, out_error);
		default:
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "source_selector kind cannot be cloned");
			return SQLPARSER_STATUS_UNSUPPORTED;
	}
}

static sqlparser_status_t sqlparser_patch_render_cloned_assignment_sql(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t source_selector;
	char *source_sql;
	char *assignment_sql;
	size_t name_length;
	size_t source_length;
	sqlparser_status_t status;

	if (handle == NULL || patch == NULL || patch->name == NULL ||
	    patch->name[0] == '\0' || patch->source_selector == NULL ||
	    patch->source_selector[0] == '\0' || out_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"cloned assignment requires name and source_selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	memset(&source_selector, 0, sizeof(source_selector));
	status = sqlparser_patch_parse_selector(
		patch->source_selector,
		&source_selector,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (source_selector.kind != SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
	    source_selector.kind != SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"source_selector must be an assignment selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	source_sql = NULL;
	status = sqlparser_assignment_sql_by_selector(
		handle,
		&source_selector,
		&source_sql,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	name_length = strlen(patch->name);
	source_length = strlen(source_sql);
	if (name_length > SIZE_MAX - 4U ||
	    source_length > SIZE_MAX - name_length - 4U) {
		free(source_sql);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"assignment SQL is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	assignment_sql = (char *)malloc(name_length + source_length + 4U);
	if (assignment_sql == NULL) {
		free(source_sql);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	memcpy(assignment_sql, patch->name, name_length);
	memcpy(assignment_sql + name_length, " = ", 3U);
	memcpy(
		assignment_sql + name_length + 3U,
		source_sql,
		source_length + 1U);
	free(source_sql);
	*out_sql = assignment_sql;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_render_structured_sql(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const char *text_sql,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	int source_count;

	if (patch == NULL || out_sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "patch SQL arguments must not be NULL");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	source_count = 0;
	if (text_sql != NULL) {
		source_count++;
	}
	if (patch->source_selector != NULL) {
		source_count++;
	}
	if (patch->literal != NULL) {
		source_count++;
	}
	if (patch->bind != NULL) {
		source_count++;
	}
	if (source_count != 1) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "patch must provide exactly one SQL, literal, or bind value");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (text_sql != NULL) {
		*out_sql = sqlparser_strdup(text_sql);
		if (*out_sql == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		return SQLPARSER_STATUS_OK;
	}
	if (patch->source_selector != NULL) {
		return sqlparser_patch_render_source_selector_sql(handle, patch->source_selector, out_sql, out_error);
	}
	if (patch->literal != NULL) {
		return sqlparser_patch_render_literal_sql(handle->dialect, patch->literal, out_sql, out_error);
	}
	return sqlparser_render_bind_value_sql(handle, patch->bind, out_sql, out_error);
}

/* Source edits replace a complete token, including its character-set prefix.
 * Inherit only from that string, never from a surrounding expression. */
static sqlparser_status_t sqlparser_patch_inherit_string_prefix(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	size_t source_start,
	size_t source_end,
	char **in_out_sql,
	size_t *in_out_length,
	sqlparser_error_t *out_error)
{
	size_t start, end, depth = 0U, length, prefix_length;
	char *sql;

	if (patch->op != SQLPARSER_PATCH_REPLACE || patch->literal == NULL ||
	    patch->literal->kind != SQLPARSER_LITERAL_KIND_STRING || patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO ||
	    in_out_sql == NULL || *in_out_sql == NULL ||
	    source_start >= source_end || source_end > handle->sql_len) {
		return SQLPARSER_STATUS_OK;
	}
	start = source_start;
	while (start < source_end && handle->sql[start] == '(') {
		depth++;
		start = sqlparser_public_skip_trivia(handle->dialect, handle->sql, start + 1U);
	}
	if (start >= source_end || source_end - start < 3U ||
	    (handle->sql[start] != 'N' && handle->sql[start] != 'n' &&
	     handle->sql[start] != 'U' && handle->sql[start] != 'u' && handle->sql[start] != '_')) {
		return SQLPARSER_STATUS_OK;
	}
	prefix_length = sqlparser_dialect_string_prefix_length(handle->dialect, handle->sql + start);
	if (prefix_length != 0U) {
		end = sqlparser_public_skip_quoted_or_comment(handle->dialect, handle->sql, start + prefix_length);
	} else if (handle->sql[start] == 'N' || handle->sql[start] == 'n') {
		/* Retain the existing NQ national-string behavior. */
		prefix_length = 1U;
		end = sqlparser_public_skip_quoted_or_comment(handle->dialect, handle->sql, start);
	} else {
		return SQLPARSER_STATUS_OK;
	}
	if (end <= start || end > source_end) {
		return SQLPARSER_STATUS_OK;
	}
	while (depth > 0U && end < source_end) {
		end = sqlparser_public_skip_trivia(handle->dialect, handle->sql, end);
		if (end >= source_end || handle->sql[end] != ')') break;
		end++;
		depth--;
	}
	if (depth != 0U || end != source_end) return SQLPARSER_STATUS_OK;
	length = *in_out_length;
	if (prefix_length >= SIZE_MAX || length > SIZE_MAX - prefix_length - 1U) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "literal SQL is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	sql = (char *)realloc(*in_out_sql, length + prefix_length + 1U);
	if (sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	memmove(sql + prefix_length, sql, length + 1U);
	if (prefix_length == 1U) sql[0] = (handle->sql[start] == 'u' || handle->sql[start] == 'U') ? 'U' : 'N';
	else memcpy(sql, handle->sql + start, prefix_length);
	*in_out_sql = sql;
	*in_out_length = length + prefix_length;
	return sqlparser_validate_handle_sql_input(handle, sql, "literal SQL", out_error);
}

static int sqlparser_patch_is_name_only_insert_column(
	const sqlparser_patch_t *patch)
{
	return patch != NULL &&
		patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
		patch->name != NULL && patch->name[0] != '\0' &&
		patch->sql == NULL && patch->default_sql == NULL &&
		patch->source_selector == NULL && patch->literal == NULL &&
		patch->bind == NULL && patch->bool_operator == 0;
}

static sqlparser_status_t sqlparser_patch_merge_insert_payload(
	const sqlparser_patch_t *patch,
	int *out_insert_target,
	int *out_insert_value,
	sqlparser_error_t *out_error)
{
	int value_source_count;

	if (patch == NULL || out_insert_target == NULL ||
	    out_insert_value == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT payload arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_insert_target = 0;
	*out_insert_value = 0;
	value_source_count = 0;
	if (patch->default_sql != NULL) {
		value_source_count++;
	}
	if (patch->source_selector != NULL) {
		value_source_count++;
	}
	if (patch->literal != NULL) {
		value_source_count++;
	}
	if (patch->bind != NULL) {
		value_source_count++;
	}
	if (patch->sql != NULL || patch->bool_operator != 0 ||
	    (patch->name != NULL && patch->name[0] == '\0') ||
	    value_source_count > 1 ||
	    (patch->name == NULL && value_source_count == 0)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT insertion requires a column name, one value source, or both");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_insert_target = patch->name != NULL;
	*out_insert_value = value_source_count == 1;
	return SQLPARSER_STATUS_OK;
}

typedef struct {
	size_t start;
	size_t end;
} sqlparser_patch_source_span_t;

typedef struct {
	size_t raw_start;
	size_t leading_space_end;
	size_t value_start;
	size_t value_end;
	size_t insertion_end;
	size_t raw_end;
} sqlparser_patch_expression_arg_span_t;

typedef struct {
	sqlparser_patch_expression_arg_span_t *arguments;
	size_t argument_count;
	size_t open;
	size_t close;
} sqlparser_patch_expression_args_surface_t;

static void sqlparser_patch_expression_args_surface_clear(
	sqlparser_patch_expression_args_surface_t *surface)
{
	if (surface == NULL) {
		return;
	}
	free(surface->arguments);
	memset(surface, 0, sizeof(*surface));
}

static int sqlparser_patch_source_comment_at(
	const sqlparser_handle_t *handle,
	size_t position)
{
	if (handle == NULL || position >= handle->sql_len) {
		return 0;
	}
	if (position + 1U < handle->sql_len &&
	    ((handle->sql[position] == '/' &&
	      handle->sql[position + 1U] == '*') ||
	     (handle->sql[position] == '-' &&
	      handle->sql[position + 1U] == '-'))) {
		return 1;
	}
	return handle->sql[position] == '#' &&
	       sqlparser_dialect_is_mysql_compatible(handle->dialect);
}

static int sqlparser_patch_source_line_comment_at(
	const sqlparser_handle_t *handle,
	size_t position)
{
	if (handle == NULL || position >= handle->sql_len) {
		return 0;
	}
	return (position + 1U < handle->sql_len &&
		handle->sql[position] == '-' &&
		handle->sql[position + 1U] == '-') ||
	       (handle->sql[position] == '#' &&
		sqlparser_dialect_is_mysql_compatible(handle->dialect));
}

static int sqlparser_patch_expression_arg_span(
	const sqlparser_handle_t *handle,
	size_t raw_start,
	size_t raw_end,
	sqlparser_patch_expression_arg_span_t *out_span)
{
	size_t last_code_end;
	size_t position;
	size_t skipped;
	int trailing_line_comment;

	if (handle == NULL || out_span == NULL || raw_start > raw_end ||
	    raw_end > handle->sql_len) {
		return 0;
	}
	memset(out_span, 0, sizeof(*out_span));
	out_span->raw_start = raw_start;
	out_span->raw_end = raw_end;
	position = raw_start;
	while (position < raw_end &&
	       isspace((unsigned char)handle->sql[position])) {
		position++;
	}
	out_span->leading_space_end = position;
	position = sqlparser_public_skip_trivia(
		handle->dialect, handle->sql, raw_start);
	if (position > raw_end) {
		return 0;
	}
	out_span->value_start = position;
	last_code_end = position;
	trailing_line_comment = 0;
	while (position < raw_end) {
		if (isspace((unsigned char)handle->sql[position])) {
			position++;
			continue;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect, handle->sql, position);
		if (skipped != position) {
			if (skipped > raw_end) {
				return 0;
			}
			if (sqlparser_patch_source_comment_at(
				    handle, position)) {
				if (sqlparser_patch_source_line_comment_at(
					    handle, position)) {
					trailing_line_comment = 1;
				}
			} else {
				last_code_end = skipped;
				trailing_line_comment = 0;
			}
			position = skipped;
			continue;
		}
		last_code_end = position + 1U;
		trailing_line_comment = 0;
		position++;
	}
	if (out_span->value_start >= last_code_end) {
		return 0;
	}
	out_span->value_end = last_code_end;
	position = raw_end;
	if (!trailing_line_comment) {
		while (position > raw_start &&
		       isspace((unsigned char)handle->sql[position - 1U])) {
			position--;
		}
	}
	out_span->insertion_end = position;
	return 1;
}

static int sqlparser_patch_expression_argument_spans(
	const sqlparser_handle_t *handle,
	size_t open,
	size_t close,
	size_t expected_count,
	sqlparser_patch_expression_args_surface_t *out_surface)
{
	size_t brace_depth;
	size_t bracket_depth;
	size_t count;
	size_t item_start;
	size_t paren_depth;
	size_t position;
	size_t skipped;

	if (handle == NULL || out_surface == NULL || open >= close ||
	    close >= handle->sql_len || handle->sql[open] != '(' ||
	    handle->sql[close] != ')') {
		return 0;
	}
	memset(out_surface, 0, sizeof(*out_surface));
	out_surface->open = open;
	out_surface->close = close;
	if (expected_count > 0U) {
		if (expected_count > SIZE_MAX / sizeof(*out_surface->arguments)) {
			return 0;
		}
		out_surface->arguments =
			(sqlparser_patch_expression_arg_span_t *)calloc(
				expected_count,
				sizeof(*out_surface->arguments));
		if (out_surface->arguments == NULL) {
			return -1;
		}
	}
	brace_depth = 0U;
	bracket_depth = 0U;
	count = 0U;
	item_start = open + 1U;
	paren_depth = 0U;
	for (position = item_start; position <= close; position++) {
		if (position < close) {
			skipped = sqlparser_public_skip_quoted_or_comment(
				handle->dialect,
				handle->sql,
				position);
			if (skipped != position) {
				if (skipped > close) {
					goto unsupported;
				}
				position = skipped - 1U;
				continue;
			}
			if (handle->sql[position] == '(') {
				paren_depth++;
				continue;
			}
			if (handle->sql[position] == '[') {
				bracket_depth++;
				continue;
			}
			if (handle->sql[position] == '{') {
				brace_depth++;
				continue;
			}
			if (handle->sql[position] == ')' && paren_depth > 0U) {
				paren_depth--;
				continue;
			}
			if (handle->sql[position] == ']' && bracket_depth > 0U) {
				bracket_depth--;
				continue;
			}
			if (handle->sql[position] == '}' && brace_depth > 0U) {
				brace_depth--;
				continue;
			}
			if (handle->sql[position] != ',' || paren_depth != 0U ||
			    bracket_depth != 0U || brace_depth != 0U) {
				continue;
			}
		} else if (paren_depth != 0U || bracket_depth != 0U ||
			   brace_depth != 0U) {
			goto unsupported;
		}
		if (position == close && expected_count == 0U &&
		    sqlparser_public_skip_trivia(
			    handle->dialect,
			    handle->sql,
			    item_start) >= close) {
			break;
		}
		if (count >= expected_count ||
		    !sqlparser_patch_expression_arg_span(
			    handle,
			    item_start,
			    position,
			    &out_surface->arguments[count])) {
			goto unsupported;
		}
		count++;
		item_start = position + 1U;
	}
	if (count != expected_count) {
		goto unsupported;
	}
	out_surface->argument_count = count;
	return 1;

unsupported:
	sqlparser_patch_expression_args_surface_clear(out_surface);
	return 0;
}

static sqlparser_status_t sqlparser_patch_expression_separator(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_expression_args_surface_t *surface,
	char **out_separator,
	sqlparser_error_t *out_error)
{
	size_t end;
	size_t start;

	if (handle == NULL || surface == NULL || out_separator == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"expression separator arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_separator = NULL;
	if (surface->argument_count < 2U) {
		*out_separator = sqlparser_strdup(", ");
	} else {
		start = surface->arguments[0].raw_end;
		if (start >= handle->sql_len || handle->sql[start] != ',') {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_UNSUPPORTED,
				"function argument separator is unavailable");
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
		end = start + 1U;
		while (end < surface->arguments[1].leading_space_end &&
		       isspace((unsigned char)handle->sql[end])) {
			end++;
		}
		*out_separator =
			sqlparser_strndup(handle->sql + start, end - start);
	}
	if (*out_separator == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_expression_argument_insertion(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_expression_args_surface_t *surface,
	size_t index,
	const char *sql_text,
	size_t *out_offset,
	char **out_text,
	sqlparser_error_t *out_error)
{
	char *separator;
	char *text;
	size_t separator_length;
	size_t sql_length;
	sqlparser_status_t status;

	if (handle == NULL || surface == NULL || index > surface->argument_count ||
	    sql_text == NULL || sql_text[0] == '\0' || out_offset == NULL ||
	    out_text == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"expression argument insertion is invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_text = NULL;
	if (surface->argument_count == 0U) {
		*out_offset = surface->open + 1U;
		*out_text = sqlparser_strdup(sql_text);
		if (*out_text == NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_NO_MEMORY,
				"out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		return SQLPARSER_STATUS_OK;
	}
	separator = NULL;
	status = sqlparser_patch_expression_separator(
		handle, surface, &separator, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	sql_length = strlen(sql_text);
	separator_length = strlen(separator);
	if (sql_length > SIZE_MAX - separator_length - 1U) {
		free(separator);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"expression argument SQL is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	text = (char *)malloc(sql_length + separator_length + 1U);
	if (text == NULL) {
		free(separator);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	if (index < surface->argument_count) {
		memcpy(text, sql_text, sql_length);
		memcpy(text + sql_length, separator, separator_length + 1U);
		*out_offset = surface->arguments[index].leading_space_end;
	} else {
		memcpy(text, separator, separator_length);
		memcpy(
			text + separator_length,
			sql_text,
			sql_length + 1U);
		*out_offset = surface->arguments[index - 1U].insertion_end;
	}
	free(separator);
	*out_text = text;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_expression_argument_deletion(
	const sqlparser_patch_expression_args_surface_t *surface,
	size_t index,
	size_t *out_start,
	size_t *out_end)
{
	if (surface == NULL || index >= surface->argument_count ||
	    out_start == NULL || out_end == NULL) {
		return 0;
	}
	if (surface->argument_count == 1U) {
		*out_start = surface->open + 1U;
		*out_end = surface->close;
		return 1;
	}
	if (index == 0U) {
		*out_start = surface->open + 1U;
		*out_end = surface->arguments[1].leading_space_end;
		return *out_start < *out_end;
	}
	*out_start = surface->arguments[index - 1U].raw_end;
	*out_end = surface->arguments[index].raw_end;
	return *out_start < *out_end;
}

typedef struct {
	PgQuery__MergeWhenClause *clause;
	sqlparser_patch_source_span_t *target_spans;
	sqlparser_patch_source_span_t *value_spans;
	size_t target_list_offset;
	size_t target_count;
	size_t value_count;
} sqlparser_patch_merge_insert_surface_t;

static void sqlparser_patch_merge_insert_surface_clear(
	sqlparser_patch_merge_insert_surface_t *surface)
{
	if (surface == NULL) {
		return;
	}
	free(surface->target_spans);
	free(surface->value_spans);
	memset(surface, 0, sizeof(*surface));
}

static int sqlparser_patch_matching_parenthesis(
	const sqlparser_handle_t *handle,
	size_t open,
	size_t *out_close)
{
	size_t depth;
	size_t pos;
	size_t skipped;

	if (handle == NULL || out_close == NULL || open >= handle->sql_len ||
	    handle->sql[open] != '(') {
		return 0;
	}
	depth = 0U;
	for (pos = open; pos < handle->sql_len; pos++) {
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > handle->sql_len) {
				return 0;
			}
			pos = skipped - 1U;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
		} else if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				return 0;
			}
			depth--;
			if (depth == 0U) {
				*out_close = pos;
				return 1;
			}
		}
	}
	return 0;
}

static int sqlparser_patch_list_item_spans(
	const sqlparser_handle_t *handle,
	size_t open,
	size_t close,
	sqlparser_patch_source_span_t *spans,
	size_t expected_count)
{
	size_t brace_depth;
	size_t bracket_depth;
	size_t count;
	size_t item_start;
	size_t paren_depth;
	size_t pos;
	size_t skipped;

	if (handle == NULL || spans == NULL || expected_count == 0U ||
	    open >= close || close >= handle->sql_len ||
	    handle->sql[open] != '(' || handle->sql[close] != ')') {
		return 0;
	}
	brace_depth = 0U;
	bracket_depth = 0U;
	count = 0U;
	item_start = open + 1U;
	paren_depth = 0U;
	for (pos = item_start; pos <= close; pos++) {
		size_t item_end;
		size_t trimmed_start;

		if (pos < close) {
			skipped = sqlparser_public_skip_quoted_or_comment(
				handle->dialect,
				handle->sql,
				pos);
			if (skipped != pos) {
				if (skipped > close) {
					return 0;
				}
				pos = skipped - 1U;
				continue;
			}
			if (handle->sql[pos] == '(') {
				paren_depth++;
				continue;
			}
			if (handle->sql[pos] == '[') {
				bracket_depth++;
				continue;
			}
			if (handle->sql[pos] == '{') {
				brace_depth++;
				continue;
			}
			if (handle->sql[pos] == ')' && paren_depth > 0U) {
				paren_depth--;
				continue;
			}
			if (handle->sql[pos] == ']' && bracket_depth > 0U) {
				bracket_depth--;
				continue;
			}
			if (handle->sql[pos] == '}' && brace_depth > 0U) {
				brace_depth--;
				continue;
			}
			if (handle->sql[pos] != ',' || paren_depth != 0U ||
			    bracket_depth != 0U || brace_depth != 0U) {
				continue;
			}
		} else if (paren_depth != 0U || bracket_depth != 0U ||
			   brace_depth != 0U) {
			return 0;
		}
		trimmed_start = item_start;
		while (trimmed_start < pos &&
		       isspace((unsigned char)handle->sql[trimmed_start])) {
			trimmed_start++;
		}
		item_end = pos;
		while (item_end > trimmed_start &&
		       isspace((unsigned char)handle->sql[item_end - 1U])) {
			item_end--;
		}
		if (trimmed_start >= item_end || count >= expected_count) {
			return 0;
		}
		spans[count].start = trimmed_start;
		spans[count].end = item_end;
		count++;
		item_start = pos + 1U;
	}
	return count == expected_count;
}

static sqlparser_status_t sqlparser_patch_sqlserver_result_sink_source_span(
	const sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	size_t *out_start,
	size_t *out_end,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const char *column_sql;
	sqlparser_dialect_dml_result_channel_t channel;
	sqlparser_patch_source_span_t *column_spans;
	sqlparser_sqlserver_scanner_t scanner;
	sqlparser_sqlserver_token_t token;
	size_t after_close;
	size_t close;
	size_t column_index;
	size_t column_length;
	size_t relation_end;
	size_t relation_length;
	size_t relation_start;
	size_t output_index;
	size_t pos;
	sqlparser_status_t status;

	*out_supported = 0;
	if (handle == NULL || selector == NULL || out_start == NULL ||
	    out_end == NULL ||
	    (selector->kind != SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK_COLUMN) ||
	    !sqlparser_dialect_is_sqlserver_compatible(handle->dialect) ||
	    !sqlparser_dialect_dml_result_channel_at(
		    handle,
		    selector->statement_index,
		    selector->item_index,
		    selector->row_index,
		    &channel) ||
	    channel.kind != SQLPARSER_GRAPH_DML_RESULT_SINK ||
	    channel.sink_sql == NULL || channel.sink_sql[0] == '\0') {
		return SQLPARSER_STATUS_OK;
	}

	status = sqlparser_sqlserver_scanner_init(
		&scanner,
		handle->sql,
		0U,
		handle->sql_len,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	output_index = 0U;
	for (;;) {
		status = sqlparser_sqlserver_scanner_next(
			&scanner, &token, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (token.kind == SQLPARSER_SQLSERVER_TOKEN_EOF) {
			return SQLPARSER_STATUS_OK;
		}
		if (token.paren_depth != 0U || token.block_depth != 0U ||
		    token.case_depth != 0U ||
		    !sqlparser_sqlserver_token_word_equal(
			    handle->sql, &token, "output")) {
			continue;
		}
		if (output_index == selector->row_index) {
			break;
		}
		output_index++;
	}

	for (;;) {
		status = sqlparser_sqlserver_scanner_next(
			&scanner, &token, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (token.kind == SQLPARSER_SQLSERVER_TOKEN_EOF) {
			return SQLPARSER_STATUS_OK;
		}
		if (token.paren_depth != 0U || token.block_depth != 0U ||
		    token.case_depth != 0U) {
			continue;
		}
		if (sqlparser_sqlserver_token_word_equal(
			    handle->sql, &token, "into")) {
			break;
		}
		if (sqlparser_sqlserver_token_word_equal(
			    handle->sql, &token, "output") ||
		    sqlparser_sqlserver_token_word_equal(
			    handle->sql, &token, "values")) {
			return SQLPARSER_STATUS_OK;
		}
	}
	status = sqlparser_sqlserver_scanner_next(&scanner, &token, out_error);
	if (status != SQLPARSER_STATUS_OK ||
	    token.kind == SQLPARSER_SQLSERVER_TOKEN_EOF) {
		return status;
	}
	relation_start = token.start;
	relation_length = strlen(channel.sink_sql);
	if (relation_length > handle->sql_len - relation_start ||
	    memcmp(
		    handle->sql + relation_start,
		    channel.sink_sql,
		    relation_length) != 0) {
		return SQLPARSER_STATUS_OK;
	}
	relation_end = relation_start + relation_length;
	if (selector->kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK) {
		*out_start = relation_start;
		*out_end = relation_end;
		*out_supported = 1;
		return SQLPARSER_STATUS_OK;
	}

	if (channel.sink_column_count == 0U ||
	    selector->column_index >= channel.sink_column_count) {
		return SQLPARSER_STATUS_OK;
	}
	pos = relation_end;
	while (pos < handle->sql_len &&
	       isspace((unsigned char)handle->sql[pos])) {
		pos++;
	}
	if (pos >= handle->sql_len || handle->sql[pos] != '(' ||
	    !sqlparser_sqlserver_find_matching_paren(
		    handle->sql, pos, &close, &after_close)) {
		return SQLPARSER_STATUS_OK;
	}
	(void)after_close;
	if (channel.sink_column_count >
	    SIZE_MAX / sizeof(*column_spans)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"DML result sink column list is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	column_spans = (sqlparser_patch_source_span_t *)malloc(
		channel.sink_column_count * sizeof(*column_spans));
	if (column_spans == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	if (!sqlparser_patch_list_item_spans(
		    handle,
		    pos,
		    close,
		    column_spans,
		    channel.sink_column_count)) {
		free(column_spans);
		return SQLPARSER_STATUS_OK;
	}
	for (column_index = 0U;
	     column_index < channel.sink_column_count;
	     column_index++) {
		column_sql = sqlparser_dialect_dml_result_sink_column_at(
			handle->dialect,
			handle->dialect_state,
			selector->statement_index,
			selector->item_index,
			selector->row_index,
			column_index);
		column_length = column_sql != NULL ? strlen(column_sql) : 0U;
		if (column_sql == NULL ||
		    column_length !=
			    column_spans[column_index].end -
				    column_spans[column_index].start ||
		    memcmp(
			    handle->sql + column_spans[column_index].start,
			    column_sql,
			    column_length) != 0) {
			free(column_spans);
			return SQLPARSER_STATUS_OK;
		}
	}
	*out_start = column_spans[selector->column_index].start;
	*out_end = column_spans[selector->column_index].end;
	*out_supported = 1;
	free(column_spans);
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_span_content(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_source_span_t *span,
	size_t *out_start,
	size_t *out_end)
{
	size_t content_end;
	size_t content_start;
	size_t pos;
	size_t skipped;

	if (handle == NULL || span == NULL || out_start == NULL ||
	    out_end == NULL || span->start >= span->end ||
	    span->end > handle->sql_len) {
		return 0;
	}
	content_start = sqlparser_public_skip_trivia(
		handle->dialect,
		handle->sql,
		span->start);
	if (content_start >= span->end) {
		return 0;
	}
	content_end = content_start;
	for (pos = content_start; pos < span->end;) {
		if (sqlparser_patch_comment_starts_at(
			    handle->dialect,
			    handle->sql,
			    pos)) {
			skipped = sqlparser_public_skip_quoted_or_comment(
				handle->dialect,
				handle->sql,
				pos);
			if (skipped <= pos || skipped > span->end) {
				return 0;
			}
			pos = skipped;
			continue;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > span->end) {
				return 0;
			}
			content_end = skipped;
			pos = skipped;
			continue;
		}
		if (!isspace((unsigned char)handle->sql[pos])) {
			content_end = pos + 1U;
		}
		pos++;
	}
	if (content_start >= content_end) {
		return 0;
	}
	*out_start = content_start;
	*out_end = content_end;
	return 1;
}

static sqlparser_status_t sqlparser_patch_merge_source_start(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const PgQuery__MergeStmt *merge_stmt,
	size_t *out_start,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	sqlparser_dialect_dml_result_dml_t dml;
	int32_t parser_location;
	size_t anchor;
	size_t dml_count;
	size_t duplicate_ordinal;
	size_t index;
	size_t pos;
	size_t statement_index;
	size_t skipped;
	size_t source_length;
	sqlparser_status_t status;
	int anchor_supported;

	if (handle == NULL || selector == NULL || merge_stmt == NULL ||
	    out_start == NULL || out_supported == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE source location arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_supported = 0;
	if (sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	    sqlparser_dialect_dml_result_dml_at(
		    handle,
		    selector->statement_index,
		    selector->row_index,
		    &dml) &&
	    dml.kind == SQLPARSER_GRAPH_DML_MERGE &&
	    dml.source_sql != NULL && dml.source_sql[0] != '\0') {
		source_length = strlen(dml.source_sql);
		duplicate_ordinal = 0U;
		for (statement_index = 0U;
		     statement_index <= selector->statement_index;
		     statement_index++) {
			dml_count = statement_index == selector->statement_index ?
				selector->row_index :
				sqlparser_dialect_dml_result_count(
					handle,
					statement_index);
			for (index = 0U; index < dml_count; index++) {
				sqlparser_dialect_dml_result_dml_t previous;

				if (sqlparser_dialect_dml_result_dml_at(
					    handle,
					    statement_index,
					    index,
					    &previous) &&
				    previous.kind == SQLPARSER_GRAPH_DML_MERGE &&
				    previous.source_sql != NULL &&
				    strcmp(previous.source_sql, dml.source_sql) == 0) {
					duplicate_ordinal++;
				}
			}
		}
		for (pos = 0U; pos < handle->sql_len;) {
			skipped = sqlparser_public_skip_quoted_or_comment(
				handle->dialect,
				handle->sql,
				pos);
			if (skipped != pos) {
				pos = skipped;
				continue;
			}
			if (source_length < handle->sql_len - pos &&
			    sqlparser_patch_source_word_at(
				    handle->sql,
				    handle->sql_len,
				    pos,
				    "merge") &&
			    memcmp(handle->sql + pos, dml.source_sql, source_length) == 0 &&
			    handle->sql[pos + source_length] == ')') {
				if (duplicate_ordinal == 0U) {
					*out_start = pos;
					*out_supported = 1;
					return SQLPARSER_STATUS_OK;
				}
				duplicate_ordinal--;
				pos += source_length;
				continue;
			}
			pos++;
		}
		return SQLPARSER_STATUS_OK;
	}
	if (merge_stmt->relation == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	parser_location = merge_stmt->relation->location;
	anchor = 0U;
	anchor_supported = 0;
	status = sqlparser_patch_source_offset(
		handle,
		parser_location,
		&anchor,
		&anchor_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !anchor_supported) {
		return status;
	}
	for (pos = 0U; pos < anchor;) {
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			if (skipped > anchor) {
				return SQLPARSER_STATUS_OK;
			}
			pos = skipped;
			continue;
		}
		if (sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "merge")) {
			*out_start = pos;
			*out_supported = 1;
			pos += strlen("merge");
			continue;
		}
		pos++;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_merge_insert_surface(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	int need_targets,
	int need_values,
	sqlparser_patch_merge_insert_surface_t *out_surface,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__MergeStmt *merge_stmt;
	PgQuery__MergeWhenClause *clause;
	size_t case_depth;
	size_t depth;
	size_t insert_pos;
	size_t merge_pos;
	size_t pos;
	size_t skipped;
	size_t target_close;
	size_t target_open;
	size_t values_close;
	size_t values_open;
	size_t when_ordinal;
	sqlparser_status_t status;
	int has_target_list;
	int merge_supported;

	if ((!need_targets && !need_values) || out_surface == NULL ||
	    out_supported == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT surface output is invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	memset(out_surface, 0, sizeof(*out_surface));
	*out_supported = 0;
	merge_stmt = NULL;
	clause = NULL;
	status = sqlparser_patch_merge_insert_clause(
		handle,
		selector,
		&merge_stmt,
		&clause,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	has_target_list = clause->n_target_list > 0U;
	if ((has_target_list && clause->target_list == NULL) ||
	    (need_values &&
	     (clause->n_values == 0U || clause->values == NULL))) {
		return SQLPARSER_STATUS_OK;
	}
	merge_pos = 0U;
	merge_supported = 0;
	status = sqlparser_patch_merge_source_start(
		handle,
		selector,
		merge_stmt,
		&merge_pos,
		&merge_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !merge_supported) {
		return status;
	}
	insert_pos = SIZE_MAX;
	case_depth = 0U;
	depth = 0U;
	when_ordinal = 0U;
	for (pos = merge_pos + strlen("merge"); pos < handle->sql_len;) {
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		if (skipped != pos) {
			pos = skipped;
			continue;
		}
		if (handle->sql[pos] == '(') {
			depth++;
			pos++;
			continue;
		}
		if (handle->sql[pos] == ')') {
			if (depth == 0U) {
				break;
			}
			depth--;
			pos++;
			continue;
		}
		if (sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "case")) {
			case_depth++;
			pos += strlen("case");
			continue;
		}
		if (case_depth > 0U &&
		    sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "end")) {
			case_depth--;
			pos += strlen("end");
			continue;
		}
		if (depth == 0U && case_depth == 0U &&
		    handle->sql[pos] == ';') {
			break;
		}
		if (depth == 0U && case_depth == 0U &&
		    sqlparser_patch_merge_when_at(
			    handle->dialect,
			    handle->sql,
			    handle->sql_len,
			    pos)) {
			if (when_ordinal == selector->item_index) {
				size_t action_case_depth;
				size_t action_depth;
				size_t action_pos;

				action_case_depth = 0U;
				action_depth = 0U;
				for (action_pos = pos + strlen("when");
				     action_pos < handle->sql_len;) {
					skipped =
						sqlparser_public_skip_quoted_or_comment(
							handle->dialect,
							handle->sql,
							action_pos);
					if (skipped != action_pos) {
						action_pos = skipped;
						continue;
					}
					if (handle->sql[action_pos] == '(') {
						action_depth++;
						action_pos++;
						continue;
					}
					if (handle->sql[action_pos] == ')') {
						if (action_depth == 0U) {
							break;
						}
						action_depth--;
						action_pos++;
						continue;
					}
					if (sqlparser_patch_source_word_at(
						    handle->sql,
						    handle->sql_len,
						    action_pos,
						    "case")) {
						action_case_depth++;
						action_pos += strlen("case");
						continue;
					}
					if (action_case_depth > 0U &&
					    sqlparser_patch_source_word_at(
						    handle->sql,
						    handle->sql_len,
						    action_pos,
						    "end")) {
						action_case_depth--;
						action_pos += strlen("end");
						continue;
					}
					if (action_depth == 0U &&
					    action_case_depth == 0U &&
					    (handle->sql[action_pos] == ';' ||
					     sqlparser_patch_merge_when_at(
						     handle->dialect,
						     handle->sql,
						     handle->sql_len,
						     action_pos))) {
						break;
					}
					if (action_depth == 0U &&
					    action_case_depth == 0U &&
					    sqlparser_patch_source_word_at(
						    handle->sql,
						    handle->sql_len,
						    action_pos,
						    "then")) {
						size_t after_then;

						after_then = sqlparser_public_skip_trivia(
							handle->dialect,
							handle->sql,
							action_pos + strlen("then"));
						if (sqlparser_patch_source_word_at(
							    handle->sql,
							    handle->sql_len,
							    after_then,
							    "insert")) {
							insert_pos = after_then;
							break;
						}
					}
					action_pos++;
				}
				break;
			}
			when_ordinal++;
			pos += strlen("when");
			continue;
		}
		pos++;
	}
	if (insert_pos == SIZE_MAX) {
		return SQLPARSER_STATUS_OK;
	}
	pos = sqlparser_public_skip_trivia(
		handle->dialect,
		handle->sql,
		insert_pos + strlen("insert"));
	out_surface->target_list_offset = pos;
	target_open = SIZE_MAX;
	target_close = SIZE_MAX;
	if (has_target_list) {
		if (pos >= handle->sql_len || handle->sql[pos] != '(' ||
		    !sqlparser_patch_matching_parenthesis(
			    handle,
			    pos,
			    &target_close)) {
			return SQLPARSER_STATUS_OK;
		}
		target_open = pos;
		pos = target_close + 1U;
	}
	out_surface->clause = clause;
	out_surface->target_count = clause->n_target_list;
	out_surface->value_count = clause->n_values;
	if (need_targets && clause->n_target_list > 0U) {
		if (clause->n_target_list >
		    SIZE_MAX / sizeof(*out_surface->target_spans)) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_RESOURCE_LIMIT,
				"MERGE INSERT column list is too large");
			return SQLPARSER_STATUS_RESOURCE_LIMIT;
		}
		out_surface->target_spans =
			(sqlparser_patch_source_span_t *)calloc(
				clause->n_target_list,
				sizeof(*out_surface->target_spans));
		if (out_surface->target_spans == NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_NO_MEMORY,
				"out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		if (!sqlparser_patch_list_item_spans(
			    handle,
			    target_open,
			    target_close,
			    out_surface->target_spans,
			    clause->n_target_list)) {
			sqlparser_patch_merge_insert_surface_clear(out_surface);
			return SQLPARSER_STATUS_OK;
		}
	}
	if (!need_values) {
		*out_supported = 1;
		return SQLPARSER_STATUS_OK;
	}
	for (;;) {
		pos = sqlparser_public_skip_trivia(
			handle->dialect,
			handle->sql,
			pos);
		if (pos >= handle->sql_len || handle->sql[pos] == ';' ||
		    sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "when")) {
			sqlparser_patch_merge_insert_surface_clear(out_surface);
			return SQLPARSER_STATUS_OK;
		}
		if (sqlparser_patch_source_word_at(
			    handle->sql,
			    handle->sql_len,
			    pos,
			    "values")) {
			pos += strlen("values");
			break;
		}
		skipped = sqlparser_public_skip_quoted_or_comment(
			handle->dialect,
			handle->sql,
			pos);
		pos = skipped != pos ? skipped : pos + 1U;
	}
	values_open = sqlparser_public_skip_trivia(
		handle->dialect,
		handle->sql,
		pos);
	if (values_open >= handle->sql_len ||
	    handle->sql[values_open] != '(' ||
	    !sqlparser_patch_matching_parenthesis(
		    handle,
		    values_open,
		    &values_close)) {
		sqlparser_patch_merge_insert_surface_clear(out_surface);
		return SQLPARSER_STATUS_OK;
	}
	if (clause->n_values > SIZE_MAX / sizeof(*out_surface->value_spans)) {
		sqlparser_patch_merge_insert_surface_clear(out_surface);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"MERGE INSERT value list is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	out_surface->value_spans =
		(sqlparser_patch_source_span_t *)calloc(
			clause->n_values,
			sizeof(*out_surface->value_spans));
	if (out_surface->value_spans == NULL) {
		sqlparser_patch_merge_insert_surface_clear(out_surface);
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	if (!sqlparser_patch_list_item_spans(
		    handle,
		    values_open,
		    values_close,
		    out_surface->value_spans,
		    clause->n_values)) {
		sqlparser_patch_merge_insert_surface_clear(out_surface);
		return SQLPARSER_STATUS_OK;
	}
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_render_merge_insert_cell_source_sql(
	const sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	char **out_sql,
	sqlparser_error_t *out_error)
{
	sqlparser_patch_merge_insert_surface_t surface;
	PgQuery__MergeWhenClause *clause;
	PgQuery__Node *value_node;
	char *core_sql;
	size_t source_end;
	size_t source_start;
	sqlparser_status_t status;
	int surface_supported;

	if (handle == NULL || selector == NULL || out_sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT source cell arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_sql = NULL;
	if (handle->generation == 0UL ||
	    (handle->surface_source_complete &&
	     handle->surface_source_edits.count == 0U)) {
		memset(&surface, 0, sizeof(surface));
		surface_supported = 0;
		status = sqlparser_patch_merge_insert_surface(
			(sqlparser_handle_t *)handle,
			selector,
			0,
			1,
			&surface,
			&surface_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_patch_merge_insert_surface_clear(&surface);
			return status;
		}
		if (surface_supported &&
		    selector->column_index < surface.value_count &&
		    sqlparser_patch_span_content(
			    handle,
			    &surface.value_spans[selector->column_index],
			    &source_start,
			    &source_end)) {
			*out_sql = sqlparser_strndup(
				handle->sql + source_start,
				source_end - source_start);
			sqlparser_patch_merge_insert_surface_clear(&surface);
			if (*out_sql == NULL) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_NO_MEMORY,
					"out of memory");
				return SQLPARSER_STATUS_NO_MEMORY;
			}
			return SQLPARSER_STATUS_OK;
		}
		sqlparser_patch_merge_insert_surface_clear(&surface);
	}

	clause = NULL;
	status = sqlparser_patch_merge_insert_clause(
		(sqlparser_handle_t *)handle,
		selector,
		NULL,
		&clause,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (clause->values == NULL ||
	    selector->column_index >= clause->n_values) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT cell index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	value_node = clause->values[selector->column_index];
	core_sql = NULL;
	status = sqlparser_render_insert_cell_node_sql(
		handle,
		value_node,
		&core_sql,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_postprocess_handle_sql_fragment(
		handle,
		selector->statement_index,
		core_sql,
		SQLPARSER_FRAGMENT_CONTEXT_EXPRESSION,
		(ProtobufCMessage *const *)&value_node,
		1U,
		"MERGE INSERT cell SQL",
		out_sql,
		out_error);
	free(core_sql);
	return status;
}

static sqlparser_status_t sqlparser_patch_list_insertion(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_source_span_t *spans,
	size_t count,
	size_t index,
	const char *sql_text,
	size_t *out_offset,
	char **out_text,
	sqlparser_error_t *out_error)
{
	const char *separator;
	size_t separator_end;
	size_t separator_length;
	size_t separator_start;
	size_t sql_length;
	char *text;

	if (handle == NULL || spans == NULL || count == 0U || index > count ||
	    sql_text == NULL || sql_text[0] == '\0' || out_offset == NULL ||
	    out_text == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"list insertion arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_text = NULL;
	separator = ", ";
	separator_length = 2U;
	if (count > 1U) {
		if (index == 0U) {
			separator_start = spans[0].end;
			separator_end = spans[1].start;
		} else if (index < count) {
			separator_start = spans[index - 1U].end;
			separator_end = spans[index].start;
		} else {
			separator_start = spans[count - 2U].end;
			separator_end = spans[count - 1U].start;
		}
		if (separator_start > separator_end ||
		    !sqlparser_patch_target_gap_is_separator(
			    handle->sql,
			    separator_start,
			    separator_end)) {
			return SQLPARSER_STATUS_OK;
		}
		separator = handle->sql + separator_start;
		separator_length = separator_end - separator_start;
	}
	sql_length = strlen(sql_text);
	if (sql_length > SIZE_MAX - separator_length - 1U) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"patch SQL is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	text = (char *)malloc(sql_length + separator_length + 1U);
	if (text == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	if (index < count) {
		memcpy(text, sql_text, sql_length);
		memcpy(text + sql_length, separator, separator_length);
		*out_offset = spans[index].start;
	} else {
		memcpy(text, separator, separator_length);
		memcpy(text + separator_length, sql_text, sql_length);
		*out_offset = spans[count - 1U].end;
	}
	text[sql_length + separator_length] = '\0';
	*out_text = text;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_merge_list_deletion(
	const sqlparser_handle_t *handle,
	const sqlparser_patch_source_span_t *spans,
	size_t count,
	size_t index,
	size_t *out_start,
	size_t *out_end)
{
	if (handle == NULL || spans == NULL || count <= 1U || index >= count ||
	    out_start == NULL || out_end == NULL) {
		return 0;
	}
	if (index + 1U < count) {
		if (!sqlparser_patch_target_gap_is_separator(
			    handle->sql,
			    spans[index].end,
			    spans[index + 1U].start)) {
			return 0;
		}
		*out_start = spans[index].start;
		*out_end = spans[index + 1U].start;
	} else {
		if (!sqlparser_patch_target_gap_is_separator(
			    handle->sql,
			    spans[index - 1U].end,
			    spans[index].start)) {
			return 0;
		}
		*out_start = spans[index - 1U].end;
		*out_end = spans[index].end;
	}
	return 1;
}

static int sqlparser_patch_surface_ranges_overlap(
	size_t left_start,
	size_t left_end,
	size_t right_start,
	size_t right_end)
{
	if (left_start == left_end) {
		return left_start >= right_start && left_start <= right_end;
	}
	if (right_start == right_end) {
		return right_start >= left_start && right_start <= left_end;
	}
	return left_start < right_end && right_start < left_end;
}

static sqlparser_status_t sqlparser_patch_insert_column_source_span(
	const sqlparser_handle_t *handle,
	const PgQuery__InsertStmt *stmt,
	size_t column_index,
	sqlparser_patch_source_span_t *out_span,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	const PgQuery__Node *column_node;
	const PgQuery__ResTarget *column;
	size_t source_start;
	sqlparser_status_t status;
	int source_supported;

	if (handle == NULL || stmt == NULL || out_span == NULL ||
	    out_supported == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"insert column source span arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_supported = 0;
	if (column_index >= stmt->n_cols || stmt->cols == NULL ||
	    (column_node = stmt->cols[column_index]) == NULL ||
	    column_node->node_case != PG_QUERY__NODE__NODE_RES_TARGET ||
	    (column = column_node->res_target) == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	source_start = 0U;
	source_supported = 0;
	status = sqlparser_patch_source_offset(
		handle,
		column->location,
		&source_start,
		&source_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !source_supported) {
		return status;
	}
	out_span->start = source_start;
	out_span->end = sqlparser_patch_identifier_token_end(
		handle, source_start);
	if (out_span->end <= out_span->start ||
	    out_span->end > handle->sql_len) {
		memset(out_span, 0, sizeof(*out_span));
		return SQLPARSER_STATUS_OK;
	}
	*out_supported = 1;
	return SQLPARSER_STATUS_OK;
}

static int sqlparser_patch_surface_insertion_available(
	const sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const sqlparser_surface_source_edits_t *edits,
	size_t offset)
{
	size_t edit_index;

	if (handle == NULL || selector == NULL || edits == NULL ||
	    !sqlparser_patch_control_surface_span_is_local(
		    handle,
		    selector->statement_index,
		    offset,
		    offset)) {
		return 0;
	}
	for (edit_index = 0U; edit_index < edits->count; edit_index++) {
		const sqlparser_surface_source_edit_t *edit;

		edit = &edits->items[edit_index];
		if (sqlparser_patch_surface_ranges_overlap(
			    edit->source_start,
			    edit->source_end,
			    offset,
			    offset)) {
			return 0;
		}
	}
	return 1;
}

static sqlparser_status_t sqlparser_patch_plan_insert_columns_surface_edit(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	sqlparser_surface_source_edits_t *edits,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__InsertStmt *stmt;
	PgQuery__SelectStmt *values_stmt;
	sqlparser_patch_source_span_t span;
	sqlparser_view_expression_source_cache_t source_cache;
	char *insertion;
	char *rendered_default;
	size_t *offsets;
	size_t anchor_index;
	size_t edit_index;
	size_t insert_index;
	size_t plan_count;
	size_t row_index;
	size_t source_offset;
	sqlparser_status_t status;
	int edit_supported;
	int source_result;
	int span_supported;

	if (handle == NULL || patch == NULL || selector == NULL ||
	    edits == NULL || out_supported == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"insert column surface edit arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_supported = 0;
	if (selector->kind != SQLPARSER_SELECTOR_KIND_INSERT_COLUMNS ||
	    sqlparser_patch_is_name_only_insert_column(patch) ||
	    sqlparser_dialect_state_has_multi_insert(
		    handle->dialect, handle->dialect_state)) {
		return SQLPARSER_STATUS_OK;
	}
	stmt = NULL;
	status = sqlparser_get_insert_stmt(
		handle, selector->statement_index, &stmt, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (!sqlparser_patch_insert_values_shape(stmt)) {
		return SQLPARSER_STATUS_OK;
	}
	values_stmt = stmt->select_stmt->select_stmt;
	if (values_stmt->n_values_lists == SIZE_MAX ||
	    values_stmt->n_values_lists + 1U >
		    SIZE_MAX / sizeof(*offsets)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"insert row count is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	plan_count = values_stmt->n_values_lists + 1U;
	offsets = (size_t *)calloc(plan_count, sizeof(*offsets));
	if (offsets == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_NO_MEMORY,
			"out of memory");
		return SQLPARSER_STATUS_NO_MEMORY;
	}
	insertion = NULL;
	rendered_default = NULL;
	insert_index = patch->index < stmt->n_cols ?
		patch->index : stmt->n_cols;
	anchor_index = insert_index < stmt->n_cols ?
		insert_index : stmt->n_cols - 1U;
	span_supported = 0;
	status = sqlparser_patch_insert_column_source_span(
		handle,
		stmt,
		anchor_index,
		&span,
		&span_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !span_supported) {
		goto done;
	}
	offsets[0] = insert_index < stmt->n_cols ?
		span.start : span.end;
	if (!sqlparser_patch_surface_insertion_available(
		    handle, selector, edits, offsets[0])) {
		goto done;
	}
	memset(&source_cache, 0, sizeof(source_cache));
	for (row_index = 0U;
	     row_index < values_stmt->n_values_lists;
	     row_index++) {
		source_result = sqlparser_view_insert_cell_source_span(
			handle,
			edits,
			&source_cache,
			insert_index < stmt->n_cols,
			selector->statement_index,
			row_index,
			anchor_index,
			&span.start,
			&span.end,
			out_error);
		if (source_result < 0) {
			status = out_error != NULL ? out_error->code :
				SQLPARSER_STATUS_INTERNAL_ERROR;
			goto done;
		}
		if (source_result == 0) {
			goto done;
		}
		offsets[row_index + 1U] = insert_index < stmt->n_cols ?
			span.start : span.end;
		if (offsets[row_index + 1U] <= offsets[row_index] ||
		    !sqlparser_patch_surface_insertion_available(
			    handle,
			    selector,
			    edits,
			    offsets[row_index + 1U])) {
			goto done;
		}
	}
	if (patch->name == NULL || patch->name[0] == '\0') {
		goto done;
	}
	status = sqlparser_patch_render_structured_sql(
		handle,
		patch,
		patch->default_sql,
		&rendered_default,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		goto done;
	}
	for (edit_index = 0U; edit_index < plan_count; edit_index++) {
		const char *sql_text;

		sql_text = edit_index == 0U ? patch->name : rendered_default;
		span.start = offsets[edit_index];
		span.end = offsets[edit_index];
		status = sqlparser_patch_list_insertion(
			handle,
			&span,
			1U,
			insert_index == stmt->n_cols ? 1U : 0U,
			sql_text,
			&source_offset,
			&insertion,
			out_error);
		if (status != SQLPARSER_STATUS_OK || insertion == NULL ||
		    source_offset != offsets[edit_index]) {
			goto done;
		}
		edit_supported = 0;
		status = sqlparser_surface_source_edits_insert(
			edits,
			offsets[edit_index],
			offsets[edit_index],
			insertion,
			strlen(insertion),
			&edit_supported,
			out_error);
		free(insertion);
		insertion = NULL;
		if (status != SQLPARSER_STATUS_OK) {
			goto done;
		}
		if (!edit_supported) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INTERNAL_ERROR,
				"insert column source edits overlap unexpectedly");
			status = SQLPARSER_STATUS_INTERNAL_ERROR;
			goto done;
		}
	}
	*out_supported = 1;
done:
	free(insertion);
	free(rendered_default);
	free(offsets);
	return status;
}

static sqlparser_status_t sqlparser_patch_plan_merge_insert_surface_edit(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	sqlparser_surface_source_edits_t *edits,
	size_t *in_out_sql_length,
	int *in_out_preserves_ordinals,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	sqlparser_patch_merge_insert_surface_t surface;
	char *rendered_value;
	char *target_insertion;
	char *value_insertion;
	const char *first_replacement;
	const char *replacement;
	const char *second_replacement;
	size_t edit_index;
	size_t first_end;
	size_t first_start;
	size_t replacement_length;
	size_t second_end;
	size_t second_start;
	size_t source_end;
	size_t source_start;
	size_t target_sql_length;
	sqlparser_status_t status;
	int edit_supported;
	int insert_target;
	int insert_value;
	int need_targets;
	int need_values;
	int surface_supported;

	memset(&surface, 0, sizeof(surface));
	*out_supported = 0;
	rendered_value = NULL;
	target_insertion = NULL;
	value_insertion = NULL;
	first_replacement = NULL;
	second_replacement = NULL;
	insert_target = 0;
	insert_value = 0;
	if (patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
	    selector->kind ==
		    SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS) {
		status = sqlparser_patch_merge_insert_payload(
			patch,
			&insert_target,
			&insert_value,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
	}
	need_targets =
		selector->kind ==
			SQLPARSER_SELECTOR_KIND_MERGE_INSERT_COLUMN ||
		patch->op == SQLPARSER_PATCH_DELETE_COLUMN || insert_target;
	need_values =
		selector->kind == SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL ||
		patch->op == SQLPARSER_PATCH_DELETE_COLUMN || insert_value;
	status = sqlparser_patch_merge_insert_surface(
		handle,
		selector,
		need_targets,
		need_values,
		&surface,
		&surface_supported,
		out_error);
	if (status != SQLPARSER_STATUS_OK || !surface_supported) {
		return status;
	}
	replacement = NULL;
	replacement_length = 0U;
	source_start = 0U;
	source_end = 0U;
	if (patch->op == SQLPARSER_PATCH_REPLACE &&
	    selector->kind == SQLPARSER_SELECTOR_KIND_MERGE_INSERT_COLUMN) {
		PgQuery__Node *target_node;
		PgQuery__ResTarget *target;
		int source_supported;

		if (patch->sql == NULL ||
		    selector->column_index >= surface.target_count ||
		    surface.target_spans == NULL ||
		    surface.clause->target_list == NULL) {
			goto done;
		}
		target_node = surface.clause->target_list[selector->column_index];
		if (target_node == NULL ||
		    target_node->node_case != PG_QUERY__NODE__NODE_RES_TARGET ||
		    (target = target_node->res_target) == NULL) {
			goto done;
		}
		status = sqlparser_patch_source_offset(
			handle,
			target->location,
			&source_start,
			&source_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !source_supported) {
			goto done;
		}
		source_end = sqlparser_patch_identifier_token_end(
			handle,
			source_start);
		if (!sqlparser_patch_span_content(
			    handle,
			    &surface.target_spans[selector->column_index],
			    &first_start,
			    &first_end) ||
		    source_start != first_start || source_end != first_end) {
			goto done;
		}
		replacement = patch->sql;
		replacement_length = strlen(patch->sql);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   selector->kind ==
			   SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL) {
		if (selector->column_index >= surface.value_count) {
			goto done;
		}
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered_value,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			goto done;
		}
		if (!sqlparser_patch_span_content(
			    handle,
			    &surface.value_spans[selector->column_index],
			    &source_start,
			    &source_end)) {
			goto done;
		}
		replacement_length = strlen(rendered_value);
		status = sqlparser_patch_inherit_string_prefix(
			handle, patch, source_start, source_end, &rendered_value, &replacement_length, out_error);
		if (status != SQLPARSER_STATUS_OK) goto done;
		replacement = rendered_value;
	} else if (patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
		   selector->kind ==
			   SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS) {
		if ((insert_target && patch->index > surface.target_count) ||
		    (insert_value && patch->index > surface.value_count)) {
			goto done;
		}
		if (insert_target) {
			if (surface.target_count > 0U) {
				status = sqlparser_patch_list_insertion(
					handle,
					surface.target_spans,
					surface.target_count,
					patch->index,
					patch->name,
					&first_start,
					&target_insertion,
					out_error);
				if (status != SQLPARSER_STATUS_OK ||
				    target_insertion == NULL) {
					goto done;
				}
			} else {
				target_sql_length = strlen(patch->name);
				if (target_sql_length > SIZE_MAX - 4U) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_RESOURCE_LIMIT,
						"MERGE INSERT column SQL is too large");
					status = SQLPARSER_STATUS_RESOURCE_LIMIT;
					goto done;
				}
				target_insertion =
					(char *)malloc(target_sql_length + 4U);
				if (target_insertion == NULL) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_NO_MEMORY,
						"out of memory");
					status = SQLPARSER_STATUS_NO_MEMORY;
					goto done;
				}
				target_insertion[0] = '(';
				memcpy(
					target_insertion + 1U,
					patch->name,
					target_sql_length);
				target_insertion[target_sql_length + 1U] = ')';
				target_insertion[target_sql_length + 2U] = ' ';
				target_insertion[target_sql_length + 3U] = '\0';
				first_start = surface.target_list_offset;
			}
			first_end = first_start;
		}
		if (insert_value) {
			status = sqlparser_patch_render_structured_sql(
				handle,
				patch,
				patch->default_sql,
				&rendered_value,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				goto done;
			}
			status = sqlparser_patch_list_insertion(
				handle,
				surface.value_spans,
				surface.value_count,
				patch->index,
				rendered_value,
				&second_start,
				&value_insertion,
				out_error);
			if (status != SQLPARSER_STATUS_OK ||
			    value_insertion == NULL) {
				goto done;
			}
			second_end = second_start;
		}
		if (insert_target && insert_value) {
			first_replacement = target_insertion;
			second_replacement = value_insertion;
			goto add_pair;
		}
		if (insert_target) {
			source_start = first_start;
			source_end = first_end;
			replacement = target_insertion;
			replacement_length = strlen(target_insertion);
		} else {
			source_start = second_start;
			source_end = second_end;
			replacement = value_insertion;
			replacement_length = strlen(value_insertion);
		}
	} else if (patch->op == SQLPARSER_PATCH_DELETE_COLUMN &&
		   selector->kind ==
			   SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS) {
		if (surface.target_count != surface.value_count ||
		    patch->index >= surface.target_count ||
		    !sqlparser_patch_merge_list_deletion(
			    handle,
			    surface.target_spans,
			    surface.target_count,
			    patch->index,
			    &first_start,
			    &first_end) ||
		    !sqlparser_patch_merge_list_deletion(
			    handle,
			    surface.value_spans,
			    surface.value_count,
			    patch->index,
			    &second_start,
			    &second_end)) {
			goto done;
		}
		first_replacement = "";
		second_replacement = "";
add_pair:
		if (!sqlparser_patch_control_surface_span_is_local(
			    handle,
			    selector->statement_index,
			    first_start,
			    first_end) ||
		    !sqlparser_patch_control_surface_span_is_local(
			    handle,
			    selector->statement_index,
			    second_start,
			    second_end)) {
			goto done;
		}
		for (edit_index = 0U; edit_index < edits->count; edit_index++) {
			const sqlparser_surface_source_edit_t *edit;

			edit = &edits->items[edit_index];
			if (sqlparser_patch_surface_ranges_overlap(
				    edit->source_start,
				    edit->source_end,
				    first_start,
				    first_end) ||
			    sqlparser_patch_surface_ranges_overlap(
				    edit->source_start,
				    edit->source_end,
				    second_start,
				    second_end)) {
				goto done;
			}
		}
		if (sqlparser_patch_surface_ranges_overlap(
			    first_start,
			    first_end,
			    second_start,
			    second_end)) {
			goto done;
		}
		edit_supported = 0;
		status = sqlparser_surface_source_edits_insert(
			edits,
			first_start,
			first_end,
			first_replacement,
			strlen(first_replacement),
			&edit_supported,
			out_error);
		if (status != SQLPARSER_STATUS_OK || !edit_supported) {
			goto done;
		}
		edit_supported = 0;
		status = sqlparser_surface_source_edits_insert(
			edits,
			second_start,
			second_end,
			second_replacement,
			strlen(second_replacement),
			&edit_supported,
			out_error);
		if (status == SQLPARSER_STATUS_OK && edit_supported) {
			*out_supported = 1;
		}
		goto done;
	} else {
		goto done;
	}
	if (!sqlparser_patch_control_surface_span_is_local(
		    handle,
		    selector->statement_index,
		    source_start,
		    source_end)) {
		goto done;
	}
	edit_supported = 0;
	if (in_out_sql_length != NULL) {
		status = sqlparser_patch_validate_expression_sql(handle, selector->statement_index,
			replacement, patch->literal, selector->kind, 0, in_out_preserves_ordinals, out_error);
		if (status == SQLPARSER_STATUS_RESOURCE_LIMIT && *in_out_preserves_ordinals == 2) {
			sqlparser_error_clear(out_error);
			status = SQLPARSER_STATUS_OK;
			goto done;
		}
		if (status == SQLPARSER_STATUS_OK)
			status = sqlparser_patch_batch_surface_edit(handle, edits, source_start, source_end,
				replacement, replacement_length, NULL, in_out_sql_length, *in_out_preserves_ordinals == 2, &edit_supported, out_error);
	} else {
		status = sqlparser_patch_surface_edit_insert_deduplicated(
			edits, source_start, source_end, replacement, replacement_length, NULL, &edit_supported, out_error);
	}
	if (status == SQLPARSER_STATUS_OK && edit_supported) {
		*out_supported = 1;
	}
done:
	free(value_insertion);
	free(target_insertion);
	free(rendered_value);
	sqlparser_patch_merge_insert_surface_clear(&surface);
	return status;
}

/* With identity source/parser offsets, prove the target token directly from
 * its already-resolved literal node. Keep the generic planner's attached-comment
 * and overlapping-edit fallbacks; untouched mixed cells need no source scan. */
static int sqlparser_patch_certified_insert_cell_span(
    const sqlparser_handle_t *handle,
    const sqlparser_surface_source_edits_t *edits,
    const PgQuery__Node *node, size_t *out_start, size_t *out_end)
{
    size_t start, end, content_length, left, right, index;
    if (node == NULL || node->a_const == NULL || node->a_const->location < 0 ||
        node->a_const->sval == NULL || node->a_const->sval->sval == NULL) return 0;
    start = (size_t)node->a_const->location;
    content_length = strlen(node->a_const->sval->sval);
    if (start > handle->sql_len || handle->sql_len - start < 2U ||
        content_length > handle->sql_len - start - 2U) return 0;
    end = start + content_length + 2U;
    if (handle->sql[start] != '\'' || handle->sql[end - 1U] != '\'' ||
        memcmp(handle->sql + start + 1U, node->a_const->sval->sval, content_length) != 0) return 0;
    left = start; right = end;

    while (left > 0U && isspace((unsigned char)handle->sql[left - 1U])) left--;
    while (right < handle->sql_len && isspace((unsigned char)handle->sql[right])) right++;
    if (left == 0U || (handle->sql[left - 1U] != '(' && handle->sql[left - 1U] != ',') ||
        right >= handle->sql_len || (handle->sql[right] != ',' && handle->sql[right] != ')')) return 0;
    if (edits != NULL && edits->count > 0U &&
        edits->items[edits->count - 1U].source_end >= start) {
        for (index = 0U; index < edits->count && edits->items[index].source_start <= end; index++) {
            const sqlparser_surface_source_edit_t *edit = &edits->items[index];
            if (edit->replacement == NULL || edit->source_start > edit->source_end ||
                edit->source_end > handle->sql_len ||
                (edit->source_start == edit->source_end ?
                 edit->source_start >= start && edit->source_start <= end :
                 edit->source_start < end && start < edit->source_end)) return 0;
        }
    }
    *out_start = start;
    *out_end = end;
    return 1;
}

static sqlparser_status_t sqlparser_patch_plan_surface_edit_with_oracle_batch(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *parsed_selector,
	sqlparser_surface_source_edits_t *edits,
	sqlparser_view_expression_source_cache_t *source_cache,
	sqlparser_patch_sqlserver_surface_cache_t *sqlserver_surface_cache,
	PgQuery__Node *known_node,
	ProtobufCMessage *known_parent,
	size_t *in_out_sql_length,
	int raw_plain_verified,
	int certified_insert_source,
	const sqlparser_wire_scalar_insert_t *certified_wire_string_target,
	const sqlparser_wire_scalar_batch_t *certified_wire_batch_target,
	sqlparser_oracle_readonly_batch_t *oracle_readonly_batch,
	int *in_out_preserves_ordinals,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	PgQuery__SelectStmt *stmt;
	char *rendered;
	char *insertion;
	const char *replacement;
	const char *source_sql;
	size_t insertion_length;
	size_t node_index;
	size_t replacement_length;
	size_t source_end;
	size_t source_start;
	size_t target_count;
	size_t target_index;
	size_t value_start;
	sqlparser_selector_t selector;
	sqlparser_status_t status;
	int source_result;
	int merge_insert_surface;
	int span_supported;
	int surface_eligible;

	*out_supported = 0;
	if (patch == NULL || patch->selector == NULL) {
		return SQLPARSER_STATUS_OK;
	}
	if (parsed_selector != NULL) {
		selector = *parsed_selector;
	} else {
		status = sqlparser_patch_parse_selector(
			patch->selector,
			&selector,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
	}
	if (handle->dialect == SQLPARSER_DIALECT_DAMENG &&
	    selector.kind == SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
	    (patch->op == SQLPARSER_PATCH_REPLACE_ASSIGNMENT ||
	     patch->op == SQLPARSER_PATCH_INSERT_ASSIGNMENT)) {
		size_t target_relation_index;

		target_relation_index = 0U;
		if (sqlparser_dameng_statement_multi_update_target_index(
			    handle->dialect_state,
			    selector.statement_index,
			    &target_relation_index)) {
			return SQLPARSER_STATUS_OK;
		}
	}
	if (patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
	    selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_TARGETS &&
	    (patch->name != NULL || patch->default_sql != NULL)) {
		return SQLPARSER_STATUS_OK;
	}
	merge_insert_surface =
		((patch->op == SQLPARSER_PATCH_REPLACE &&
		  (selector.kind ==
			   SQLPARSER_SELECTOR_KIND_MERGE_INSERT_COLUMN ||
		   selector.kind ==
			   SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL)) ||
		 ((patch->op == SQLPARSER_PATCH_INSERT_COLUMN ||
		   patch->op == SQLPARSER_PATCH_DELETE_COLUMN) &&
		  selector.kind ==
			  SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS &&
		  !sqlparser_dialect_state_has_multi_insert(
			  handle->dialect,
			  handle->dialect_state)));
	if (merge_insert_surface) {
		return sqlparser_patch_plan_merge_insert_surface_edit(
			handle,
			patch,
			&selector,
			edits,
			in_out_sql_length,
			in_out_preserves_ordinals,
			out_supported,
			out_error);
	}
	/* Only the strict wire planner supplies this certificate, after proving
	 * the selected cell is an ordinary String AConst. Binding a transient AST
	 * here would introduce owners into the state retained by the wire commit.
	 * Every generic/AST caller passes NULL and keeps its original checks. */
	if (certified_wire_string_target != NULL &&
	    (certified_wire_string_target != sqlparser_query_graph_wire_scalar_insert(handle) ||
	     certified_insert_source != 1 || handle->ast != NULL || handle->control != NULL ||
	     patch->op != SQLPARSER_PATCH_REPLACE || selector.kind != SQLPARSER_SELECTOR_KIND_INSERT_CELL ||
	     selector.statement_index != 0U || known_node == NULL ||
	     known_node->node_case != PG_QUERY__NODE__NODE_A_CONST || known_node->a_const == NULL ||
	     known_node->a_const->val_case != PG_QUERY__A__CONST__VAL_SVAL ||
	     in_out_preserves_ordinals == NULL || *in_out_preserves_ordinals != 2))
		return SQLPARSER_STATUS_OK;
	if (certified_wire_batch_target != NULL &&
	    (certified_wire_string_target != NULL ||
	     certified_wire_batch_target != sqlparser_query_graph_wire_scalar_batch(handle) ||
	     certified_insert_source != 1 || handle->ast != NULL || handle->control != NULL ||
	     patch->op != SQLPARSER_PATCH_REPLACE || selector.kind != SQLPARSER_SELECTOR_KIND_INSERT_CELL ||
	     selector.statement_index >= certified_wire_batch_target->statement_count || known_node == NULL ||
	     known_node->node_case != PG_QUERY__NODE__NODE_A_CONST || known_node->a_const == NULL ||
	     known_node->a_const->val_case != PG_QUERY__A__CONST__VAL_SVAL ||
	     in_out_preserves_ordinals == NULL || *in_out_preserves_ordinals != 2))
		return SQLPARSER_STATUS_OK;
	if (sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
	    certified_wire_string_target == NULL && certified_wire_batch_target == NULL) {
		status = sqlparser_handle_ensure_ast(handle, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (handle->control != NULL) {
			surface_eligible =
				sqlparser_patch_sqlserver_control_surface_eligible(
					handle,
					selector.statement_index);
		} else {
			const PgQuery__RawStmt *raw;
			int cacheable;

			/* Cache a string target within an immutable INSERT-cell surface run.
			 * Deferred source-only edits do not change the eligibility inputs.
			 * Materialization/new runs clear the proof; non-string and structural
			 * planners retain the original eligibility checks. */
			raw = handle->ast->n_stmts == 1U && handle->ast->stmts != NULL ?
				handle->ast->stmts[0] : NULL;
			cacheable = sqlserver_surface_cache != NULL &&
				patch->op == SQLPARSER_PATCH_REPLACE &&
				selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL &&
				selector.statement_index == 0U && known_node != NULL &&
				in_out_preserves_ordinals != NULL && *in_out_preserves_ordinals == 2 &&
				raw != NULL && raw->stmt != NULL &&
				raw->stmt->node_case == PG_QUERY__NODE__NODE_INSERT_STMT &&
				raw->stmt->insert_stmt != NULL &&
				raw->stmt->insert_stmt->n_returning_list == 0U;
			/* Broaden only proved raw strings and typed strings. Other raw text
			 * retains the SQL Server fragment preprocessor's diagnostics. */
			if (sqlserver_surface_cache != NULL && handle->ast->n_stmts > 1U &&
			    patch->op == SQLPARSER_PATCH_REPLACE &&
			    selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL &&
			    selector.statement_index < handle->ast->n_stmts &&
			    known_node != NULL && known_node->node_case == PG_QUERY__NODE__NODE_A_CONST &&
			    known_node->a_const != NULL && !known_node->a_const->isnull &&
			    known_node->a_const->val_case == PG_QUERY__A__CONST__VAL_SVAL &&
			    (patch->literal != NULL ||
			     (patch->sql != NULL && sqlparser_patch_plain_ascii_string_sql(patch->sql))) &&
			    in_out_preserves_ordinals != NULL && *in_out_preserves_ordinals == 2) {
				if (sqlserver_surface_cache->insert_batch == 0)
					sqlserver_surface_cache->insert_batch =
						sqlparser_patch_sqlserver_insert_batch_surface_eligible(handle) ? 2 : 1;
				if (sqlserver_surface_cache->insert_batch == 2) {
					surface_eligible = 1;
				} else {
					status = sqlparser_patch_sqlserver_surface_eligible(
						handle, selector.statement_index, &surface_eligible, out_error);
					if (status != SQLPARSER_STATUS_OK) return status;
				}
			} else if (cacheable && sqlserver_surface_cache->single_insert) {
				surface_eligible = 1;
			} else {
				status = sqlparser_patch_sqlserver_surface_eligible(
					handle, selector.statement_index, &surface_eligible, out_error);
				if (status != SQLPARSER_STATUS_OK) return status;
				if (cacheable && surface_eligible) sqlserver_surface_cache->single_insert = 1;
			}
		}
		if (!surface_eligible) {
			return SQLPARSER_STATUS_OK;
		}
	}
	if (patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
	    selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_COLUMNS) {
		return sqlparser_patch_plan_insert_columns_surface_edit(
			handle,
			patch,
			&selector,
			edits,
			out_supported,
			out_error);
	}
	rendered = NULL;
	insertion = NULL;
	replacement = NULL;
	replacement_length = 0U;
	source_start = 0U;
	source_end = 0U;
	span_supported = 0;
	if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_NAME &&
		   patch->sql != NULL) {
		status = sqlparser_patch_name_source_span(
			handle,
			&selector,
			patch->sql,
			&source_start,
			&source_end,
			&rendered,
			&span_supported,
			out_error);
		replacement = rendered != NULL ? rendered : patch->sql;
		replacement_length = strlen(replacement);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
		   sqlparser_dialect_is_oracle_or_dameng_compatible(
			   handle->dialect) &&
		   patch->sql != NULL) {
		status = sqlparser_patch_assignment_source_span(
			handle,
			&selector,
			&source_start,
			&source_end,
			&value_start,
			&span_supported,
			out_error);
		if (status == SQLPARSER_STATUS_OK && span_supported) {
			source_start = value_start;
		}
		replacement = patch->sql;
		replacement_length = strlen(patch->sql);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   (selector.kind ==
			    SQLPARSER_SELECTOR_KIND_MERGE_BRANCH_CONDITION ||
		    selector.kind ==
			    SQLPARSER_SELECTOR_KIND_MERGE_DELETE_CONDITION) &&
		   patch->sql != NULL) {
		source_sql = NULL;
		source_result = sqlparser_merge_condition_source_span(
			handle,
			selector.statement_index,
			selector.row_index,
			selector.item_index,
			selector.kind,
			&source_sql,
			&source_start,
			&source_end,
			out_error);
		if (source_result < 0) {
			return out_error != NULL ? out_error->code :
				SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		span_supported =
			source_result > 0 && source_sql == handle->sql &&
			source_start < source_end && source_end <= handle->sql_len;
		status = SQLPARSER_STATUS_OK;
		replacement = patch->sql;
		replacement_length = strlen(patch->sql);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   patch->literal != NULL &&
		   (selector.kind == SQLPARSER_SELECTOR_KIND_LITERAL ||
		    selector.kind == SQLPARSER_SELECTOR_KIND_WHERE_LITERAL ||
		    selector.kind == SQLPARSER_SELECTOR_KIND_ASSIGNMENT ||
		    selector.kind == SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT)) {
		sqlparser_selector_t value_selector;

		if (patch->sql != NULL || patch->default_sql != NULL ||
		    patch->source_selector != NULL || patch->bind != NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"literal replacement cannot combine literal with another value source");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		status = sqlparser_patch_render_literal_sql(
			handle->dialect,
			patch->literal,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (known_node != NULL) {
			status = SQLPARSER_STATUS_OK;
			node_index = 0U;
		} else if (selector.kind == SQLPARSER_SELECTOR_KIND_ASSIGNMENT ||
		    selector.kind == SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT) {
			status =
				sqlparser_assignment_value_node_by_selector(
					handle,
					&selector,
					&node_index,
					NULL, NULL,
					out_error);
		} else {
			status = sqlparser_find_statement_literal_node(
				handle,
				selector.statement_index,
				selector.item_index,
				selector.kind ==
					SQLPARSER_SELECTOR_KIND_WHERE_LITERAL,
				NULL,
				&node_index,
				NULL,
				out_error);
		}
		if (status != SQLPARSER_STATUS_OK) {
			free(rendered);
			return status;
		}
		memset(&value_selector, 0, sizeof(value_selector));
		value_selector.kind = SQLPARSER_SELECTOR_KIND_VALUE;
		value_selector.statement_index = selector.statement_index;
		value_selector.item_index = node_index;
		status = sqlparser_patch_value_source_span(
			handle,
			&value_selector,
			known_node, known_parent,
			patch->literal != NULL && patch->literal->kind == SQLPARSER_LITERAL_KIND_STRING && patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		replacement = rendered;
		replacement_length = strlen(rendered);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   (selector.kind == SQLPARSER_SELECTOR_KIND_ASSIGNMENT ||
		    selector.kind ==
			    SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT) &&
		   patch->sql != NULL) {
		sqlparser_selector_t value_selector;

		status = sqlparser_assignment_value_node_by_selector(
			handle,
			&selector,
			&node_index,
			NULL, NULL,
			out_error);
		if (status == SQLPARSER_STATUS_UNSUPPORTED) {
			sqlparser_error_clear(out_error);
			return SQLPARSER_STATUS_OK;
		}
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		memset(&value_selector, 0, sizeof(value_selector));
		value_selector.kind = SQLPARSER_SELECTOR_KIND_VALUE;
		value_selector.statement_index = selector.statement_index;
		value_selector.item_index = node_index;
		status = sqlparser_patch_value_source_span(
			handle,
			&value_selector,
			NULL, NULL,
			0,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		if (!sqlparser_patch_unsigned_integer_sql(rendered) &&
		    !sqlparser_patch_bind_sql(handle, rendered)) {
			span_supported = 0;
		}
		replacement = rendered;
		replacement_length = strlen(rendered);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_VALUE) {
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status = sqlparser_patch_value_source_span(
			handle,
			&selector,
			NULL, NULL,
			0,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		if (!sqlparser_patch_unsigned_integer_sql(rendered) &&
		    !sqlparser_patch_bind_sql(handle, rendered)) {
			span_supported = 0;
		}
		replacement = rendered;
		replacement_length = strlen(rendered);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL) {
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
        if (certified_insert_source) {
            source_result = sqlparser_patch_certified_insert_cell_span(
                handle, edits, known_node, &source_start, &source_end);
        }
        if (!certified_insert_source || (certified_insert_source == 2 && source_result == 0)) {
		source_result = sqlparser_view_insert_cell_source_span(
			handle,
			edits,
			source_cache,
			0,
			selector.statement_index,
			selector.row_index,
			selector.column_index,
			&source_start,
			&source_end,
			out_error);
        }
		if (source_result < 0) {
			free(rendered);
			return out_error != NULL ? out_error->code :
				SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		span_supported = source_result > 0;
		if (span_supported && in_out_preserves_ordinals != NULL && *in_out_preserves_ordinals == 2 &&
		    handle->sql[source_start] != '\'') {
			/* Preserve native metadata behavior for prefixed/alternative string spellings. */
			span_supported = 0;
		}
		replacement = rendered;
		replacement_length = strlen(rendered);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   (selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK ||
		    selector.kind ==
			    SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK_COLUMN) &&
		   sqlparser_dialect_is_sqlserver_compatible(handle->dialect) &&
		   patch->sql != NULL) {
		status = sqlparser_patch_sqlserver_result_sink_source_span(
			handle,
			&selector,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		replacement = patch->sql;
		replacement_length = strlen(patch->sql);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_TARGET &&
		   (sqlparser_dialect_is_sqlserver_compatible(handle->dialect) ||
		    sqlparser_dialect_is_oracle_compatible(handle->dialect) ||
		    handle->dialect == SQLPARSER_DIALECT_DAMENG)) {
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status = sqlparser_patch_dml_result_target_span(
			handle,
			&selector,
			selector.column_index,
			&target_count,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		replacement = rendered;
		replacement_length = strlen(rendered);
	} else if (patch->op == SQLPARSER_PATCH_REPLACE &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_SELECT_TARGET) {
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status = sqlparser_patch_select_target_span(
			handle,
			&selector,
			selector.column_index,
			NULL,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		replacement = rendered;
		replacement_length = strlen(rendered);
	} else if (patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_TARGETS &&
		   sqlparser_dialect_is_sqlserver_compatible(handle->dialect)) {
		sqlparser_dialect_dml_result_channel_t channel;

		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (!sqlparser_dialect_dml_result_channel_at(
			    handle,
			    selector.statement_index,
			    selector.item_index,
			    selector.row_index,
			    &channel) ||
		    (channel.kind != SQLPARSER_GRAPH_DML_RESULT_CLIENT &&
		     channel.kind != SQLPARSER_GRAPH_DML_RESULT_SINK) ||
		    channel.target_count == 0U) {
			free(rendered);
			return SQLPARSER_STATUS_OK;
		}
		target_count = channel.target_count;
		target_index = patch->index < target_count ?
			patch->index : target_count;
		status = sqlparser_patch_dml_result_target_span(
			handle,
			&selector,
			target_index < target_count ?
				target_index : target_count - 1U,
			&target_count,
			&source_start,
			&source_end,
			&span_supported,
			out_error);
		insertion_length = strlen(rendered);
		if (status == SQLPARSER_STATUS_OK && span_supported) {
			if (insertion_length > SIZE_MAX - 3U) {
				free(rendered);
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_RESOURCE_LIMIT,
					"patch SQL is too large");
				return SQLPARSER_STATUS_RESOURCE_LIMIT;
			}
			insertion = (char *)malloc(insertion_length + 3U);
			if (insertion == NULL) {
				free(rendered);
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_NO_MEMORY,
					"out of memory");
				return SQLPARSER_STATUS_NO_MEMORY;
			}
			if (target_index < target_count) {
				memcpy(insertion, rendered, insertion_length);
				memcpy(insertion + insertion_length, ", ", 3U);
				source_end = source_start;
			} else {
				memcpy(insertion, ", ", 2U);
				memcpy(
					insertion + 2U,
					rendered,
					insertion_length + 1U);
				source_start = source_end;
			}
		}
		free(rendered);
		rendered = NULL;
		replacement = insertion;
		replacement_length = insertion != NULL ? insertion_length + 2U : 0U;
	} else if (patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
		   selector.kind == SQLPARSER_SELECTOR_KIND_SELECT_TARGETS) {
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->sql,
			&rendered,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		stmt = NULL;
		status = sqlparser_get_select_stmt_by_target_list_index(
			handle,
			selector.statement_index,
			selector.item_index,
			&stmt,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			free(rendered);
			return status;
		}
		if (stmt->n_target_list == 0U) {
			free(rendered);
			return SQLPARSER_STATUS_OK;
		}
		target_index = patch->index < stmt->n_target_list ?
			patch->index : stmt->n_target_list;
		if (target_index < stmt->n_target_list) {
			size_t leading_space;
			size_t trailing_space;

			status = sqlparser_patch_select_target_span(
				handle,
				&selector,
				target_index,
				NULL,
				&source_start,
				&source_end,
				&span_supported,
				out_error);
			if (status == SQLPARSER_STATUS_OK && !span_supported) {
				status =
					sqlparser_patch_select_target_insert_source_offset(
						handle,
						selector.statement_index,
						stmt,
						target_index,
						&source_start,
						&span_supported,
						out_error);
				source_end = source_start;
			}
			insertion_length = strlen(rendered);
			if (status == SQLPARSER_STATUS_OK && span_supported) {
				sqlparser_patch_insert_target_spacing(
					handle,
					stmt,
					target_index,
					source_start,
					&leading_space,
					&trailing_space);
				if (insertion_length >
				    SIZE_MAX - 2U - leading_space -
					    trailing_space) {
					free(rendered);
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_RESOURCE_LIMIT,
						"patch SQL is too large");
					return SQLPARSER_STATUS_RESOURCE_LIMIT;
				}
				source_end = source_start;
				insertion = (char *)malloc(
					insertion_length + 2U + leading_space +
					trailing_space);
				if (insertion == NULL) {
					free(rendered);
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_NO_MEMORY,
						"out of memory");
					return SQLPARSER_STATUS_NO_MEMORY;
				}
				if (leading_space != 0U) {
					insertion[0] = ' ';
				}
				memcpy(
					insertion + leading_space,
					rendered,
					insertion_length);
				insertion[leading_space + insertion_length] = ',';
				if (trailing_space != 0U) {
					insertion[
						leading_space + insertion_length + 1U] =
						' ';
				}
				insertion[
					leading_space + insertion_length + 1U +
					trailing_space] = '\0';
			}
		} else {
			status = sqlparser_patch_select_target_span(
				handle,
				&selector,
				stmt->n_target_list - 1U,
				NULL,
				&source_start,
				&source_end,
				&span_supported,
				out_error);
			if (status == SQLPARSER_STATUS_OK && !span_supported) {
				status =
					sqlparser_patch_select_target_insert_source_offset(
						handle,
						selector.statement_index,
						stmt,
						stmt->n_target_list,
						&source_end,
						&span_supported,
						out_error);
			}
			insertion_length = strlen(rendered);
			if (status == SQLPARSER_STATUS_OK && span_supported) {
				if (insertion_length > SIZE_MAX - 3U) {
					free(rendered);
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_RESOURCE_LIMIT,
						"patch SQL is too large");
					return SQLPARSER_STATUS_RESOURCE_LIMIT;
				}
				source_start = source_end;
				insertion = (char *)malloc(insertion_length + 3U);
				if (insertion == NULL) {
					free(rendered);
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_NO_MEMORY,
						"out of memory");
					return SQLPARSER_STATUS_NO_MEMORY;
				}
				memcpy(insertion, ", ", 2U);
				memcpy(
					insertion + 2U,
					rendered,
					insertion_length + 1U);
			}
		}
		free(rendered);
		rendered = NULL;
		replacement = insertion;
		replacement_length =
			insertion != NULL ? strlen(insertion) : 0U;
	} else if ((patch->op == SQLPARSER_PATCH_REPLACE_ASSIGNMENT ||
		    patch->op == SQLPARSER_PATCH_INSERT_ASSIGNMENT) &&
		   ((selector.kind == SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
		     (sqlparser_dialect_is_mysql_compatible(handle->dialect) ||
		      sqlparser_dialect_is_oracle_or_dameng_compatible(
			      handle->dialect) ||
		      sqlparser_dialect_is_sqlserver_compatible(
			      handle->dialect))) ||
		    (selector.kind ==
			     SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT &&
		     (sqlparser_dialect_is_oracle_or_dameng_compatible(
			      handle->dialect) ||
		      sqlparser_dialect_is_sqlserver_compatible(
			      handle->dialect) ||
		      handle->dialect == SQLPARSER_DIALECT_POSTGRESQL ||
		      handle->dialect ==
			      SQLPARSER_DIALECT_VASTBASE_POSTGRESQL ||
		      handle->dialect ==
			      SQLPARSER_DIALECT_KINGBASE_POSTGRESQL))) &&
		   ((patch->sql != NULL && patch->sql[0] != '\0') ||
		    (patch->op == SQLPARSER_PATCH_INSERT_ASSIGNMENT &&
		     patch->source_selector != NULL &&
		     patch->source_selector[0] != '\0' &&
		     patch->name != NULL && patch->name[0] != '\0'))) {
		const char *assignment_sql;

		assignment_sql = patch->sql;
		if (patch->op == SQLPARSER_PATCH_INSERT_ASSIGNMENT &&
		    patch->source_selector != NULL) {
			status = sqlparser_patch_render_cloned_assignment_sql(
				handle,
				patch,
				&rendered,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			assignment_sql = rendered;
		}
		status = sqlparser_patch_assignment_source_span(
			handle,
			&selector,
			&source_start,
			&source_end,
			NULL,
			&span_supported,
			out_error);
		if (status == SQLPARSER_STATUS_OK && span_supported &&
		    patch->op == SQLPARSER_PATCH_INSERT_ASSIGNMENT) {
			replacement_length = strlen(assignment_sql);
			if (replacement_length > SIZE_MAX - 3U) {
				free(rendered);
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_RESOURCE_LIMIT,
					"patch SQL is too large");
				return SQLPARSER_STATUS_RESOURCE_LIMIT;
			}
			insertion = (char *)malloc(replacement_length + 3U);
			if (insertion == NULL) {
				free(rendered);
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_NO_MEMORY,
					"out of memory");
				return SQLPARSER_STATUS_NO_MEMORY;
			}
			memcpy(insertion, assignment_sql, replacement_length);
			memcpy(insertion + replacement_length, ", ", 3U);
			source_end = source_start;
			replacement = insertion;
			replacement_length += 2U;
		} else {
			replacement = assignment_sql;
			replacement_length = strlen(assignment_sql);
		}
	} else {
		return SQLPARSER_STATUS_OK;
	}
	if (status != SQLPARSER_STATUS_OK || !span_supported ||
	    replacement == NULL) {
		free(rendered);
		free(insertion);
		return status;
	}
	if (!sqlparser_patch_control_surface_span_is_local(
		    handle,
		    selector.statement_index,
		    source_start,
		    source_end)) {
		free(rendered);
		free(insertion);
		return SQLPARSER_STATUS_OK;
	}
	if (rendered != NULL && replacement == rendered) {
		status = sqlparser_patch_inherit_string_prefix(
			handle, patch, source_start, source_end, &rendered, &replacement_length, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			free(rendered);
			free(insertion);
			return status;
		}
		replacement = rendered;
	}
	if (in_out_sql_length != NULL) {
		status = sqlparser_patch_validate_expression_sql(
			handle, selector.statement_index, replacement, patch->literal, selector.kind,
			raw_plain_verified, in_out_preserves_ordinals, out_error);
		if (status == SQLPARSER_STATUS_RESOURCE_LIMIT && *in_out_preserves_ordinals == 2) {
			sqlparser_error_clear(out_error);
			free(rendered);
			free(insertion);
			return SQLPARSER_STATUS_OK;
		}
		if (status != SQLPARSER_STATUS_OK && status != SQLPARSER_STATUS_NO_MEMORY &&
		    status != SQLPARSER_STATUS_RESOURCE_LIMIT && selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL &&
		    sqlparser_dialect_state_has_multi_insert(handle->dialect, handle->dialect_state)) {
			/* Let the existing statement path decide fragments that do not stand alone. */
			sqlparser_error_clear(out_error);
			free(rendered);
			free(insertion);
			return SQLPARSER_STATUS_OK;
		}
		if (status == SQLPARSER_STATUS_OK) {
			status = sqlparser_patch_batch_surface_edit(handle, edits, source_start, source_end,
				replacement, replacement_length,
				selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL && replacement == rendered ? &rendered : NULL,
				in_out_sql_length, *in_out_preserves_ordinals == 2, out_supported, out_error);
		}
	} else {
		status = sqlparser_surface_source_edits_insert(
			edits, source_start, source_end, replacement, replacement_length, out_supported, out_error);
	}
	if (status == SQLPARSER_STATUS_OK && *out_supported &&
	    selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL && patch->op == SQLPARSER_PATCH_REPLACE) {
		if (oracle_readonly_batch != NULL) {
			sqlparser_oracle_readonly_batch_note(oracle_readonly_batch, selector.statement_index,
				selector.row_index, selector.column_index, source_start, source_end);
		} else {
			sqlparser_oracle_note_multi_insert_edit(handle, selector.statement_index,
				selector.row_index, selector.column_index, source_start, source_end);
		}
	}
	free(rendered);
	free(insertion);
	return status;
}

/* Preserve all existing call sites, including the unchanged wire-batch include.
 * Only the new whole-list Oracle entry provides an independent pending sink. */
static sqlparser_status_t sqlparser_patch_plan_surface_edit(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *parsed_selector,
	sqlparser_surface_source_edits_t *edits,
	sqlparser_view_expression_source_cache_t *source_cache,
	sqlparser_patch_sqlserver_surface_cache_t *sqlserver_surface_cache,
	PgQuery__Node *known_node,
	ProtobufCMessage *known_parent,
	size_t *in_out_sql_length,
	int raw_plain_verified,
	int certified_insert_source,
	const sqlparser_wire_scalar_insert_t *certified_wire_string_target,
	const sqlparser_wire_scalar_batch_t *certified_wire_batch_target,
	int *in_out_preserves_ordinals,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	return sqlparser_patch_plan_surface_edit_with_oracle_batch(handle, patch,
		parsed_selector, edits, source_cache, sqlserver_surface_cache, known_node,
		known_parent, in_out_sql_length, raw_plain_verified, certified_insert_source,
		certified_wire_string_target, certified_wire_batch_target, NULL,
		in_out_preserves_ordinals, out_supported, out_error);
}

static sqlparser_status_t sqlparser_patch_parse_insert_cell_fragment(
	sqlparser_handle_t *handle,
	size_t statement_index,
	const char *sql_text,
	const char *field_name,
	int retain_metadata,
	PgQuery__Node **out_node,
	void **out_dialect_state,
	sqlparser_error_t *out_error)
{
	sqlparser_generated_source_t source;
	sqlparser_identifier_origin_map_t *origins;
	char *parser_sql;
	void *dialect_state;
	sqlparser_status_t status;

	if (handle == NULL || sql_text == NULL || sql_text[0] == '\0' ||
	    field_name == NULL || out_node == NULL || out_dialect_state == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"insert cell fragment arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_node = NULL;
	*out_dialect_state = NULL;
	origins = NULL;
	parser_sql = NULL;
	dialect_state = NULL;
	status = (retain_metadata ?
		sqlparser_preprocess_handle_sql_fragment_for_mutation :
		sqlparser_preprocess_handle_sql_fragment_with_origins)(
		handle,
		statement_index,
		sql_text,
		field_name,
		&parser_sql,
		&dialect_state,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	memset(&source, 0, sizeof(source));
	source.public_sql = sql_text;
	source.origins = origins;
	source.dialect = handle->dialect;
	source.spelling_handle = retain_metadata ? handle : NULL;
	source.candidate_dialect_state = dialect_state;
	source.statement_index = statement_index;
	status = sqlparser_parse_insert_cell_node_sql(
		parser_sql,
		&source,
		out_node,
		out_error);
	sqlparser_identifier_origin_map_destroy(origins);
	free(parser_sql);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_handle_discard_dialect_state(handle, dialect_state);
		return status;
	}
	*out_dialect_state = dialect_state;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_replace_merge_insert_column(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const char *sql_text,
	sqlparser_error_t *out_error)
{
	PgQuery__MergeWhenClause *clause;
	PgQuery__Node *column_node;
	PgQuery__Node *old_node;
	sqlparser_patch_identifier_path_t path;
	sqlparser_status_t status;

	if (sql_text == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT column replacement requires sql");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	clause = NULL;
	status = sqlparser_patch_merge_insert_clause(
		handle,
		selector,
		NULL,
		&clause,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (clause->target_list == NULL ||
	    selector->column_index >= clause->n_target_list) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT column index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_identifier_path(
		handle,
		selector->statement_index,
		sql_text,
		1U,
		"MERGE INSERT column SQL",
		&path,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	column_node = sqlparser_patch_new_insert_column_node(
		path.parts[0],
		path.location,
		out_error);
	sqlparser_patch_identifier_path_clear(handle, &path);
	if (column_node == NULL) {
		return out_error != NULL ?
			out_error->code : SQLPARSER_STATUS_NO_MEMORY;
	}
	old_node = clause->target_list[selector->column_index];
	clause->target_list[selector->column_index] = column_node;
	sqlparser_free_proto_node(old_node);
	return sqlparser_handle_commit_ast(handle, out_error);
}

static sqlparser_status_t sqlparser_patch_replace_merge_insert_cell(
	sqlparser_handle_t *handle,
	const sqlparser_selector_t *selector,
	const char *sql_text,
	sqlparser_error_t *out_error)
{
	PgQuery__MergeWhenClause *clause;
	PgQuery__Node *old_node;
	PgQuery__Node *replacement;
	void *dialect_state;
	sqlparser_status_t status;

	clause = NULL;
	status = sqlparser_patch_merge_insert_clause(
		handle,
		selector,
		NULL,
		&clause,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (clause->values == NULL ||
	    selector->column_index >= clause->n_values) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT cell index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	replacement = NULL;
	dialect_state = NULL;
	status = sqlparser_patch_parse_insert_cell_fragment(
		handle,
		selector->statement_index,
		sql_text,
		"MERGE INSERT cell SQL",
		1,
		&replacement,
		&dialect_state,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	old_node = clause->values[selector->column_index];
	clause->values[selector->column_index] = replacement;
	sqlparser_free_proto_node(old_node);
	return sqlparser_handle_commit_ast_with_dialect_state(
		handle,
		dialect_state,
		out_error);
}

static sqlparser_status_t sqlparser_patch_replace(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *parsed_selector,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	sqlparser_status_t status;

	if (patch == NULL || patch->selector == NULL || parsed_selector == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "replace patch requires selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	selector = *parsed_selector;
	if (patch->literal != NULL && patch->literal->kind == SQLPARSER_LITERAL_KIND_STRING &&
	    patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO) {
		sqlparser_patch_t rendered_patch = *patch;
		char *sql = NULL;
		status = sqlparser_patch_render_structured_sql(handle, patch, patch->sql, &sql, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		rendered_patch.literal = NULL;
		rendered_patch.sql = sql;
		status = sqlparser_patch_replace(handle, &rendered_patch, parsed_selector, out_error);
		free(sql);
		return status;
	}

	switch (selector.kind) {
		case SQLPARSER_SELECTOR_KIND_RELATION:
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "relation replacement bypassed its atomic patch path");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		case SQLPARSER_SELECTOR_KIND_NAME:
		{
			sqlparser_patch_identifier_path_t path;
			const char *spelling;
			size_t spelling_length;

			if (patch->sql == NULL) {
				if (patch->default_sql == NULL ||
				    patch->name != NULL ||
				    patch->source_selector != NULL ||
				    patch->literal != NULL || patch->bind != NULL) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_INVALID_ARGUMENT,
						"name replacement requires sql or a semantic name value");
					return SQLPARSER_STATUS_INVALID_ARGUMENT;
				}
				return sqlparser_statement_set_name_spelling(
					handle,
					selector.statement_index,
					selector.item_index,
					patch->default_sql,
					NULL,
					out_error);
			}
			if (patch->default_sql != NULL || patch->name != NULL ||
			    patch->source_selector != NULL || patch->literal != NULL ||
			    patch->bind != NULL) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"name replacement SQL cannot be combined with another value source");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			status = sqlparser_patch_parse_identifier_path(
				handle,
				selector.statement_index,
				patch->sql,
				1U,
				"name replacement SQL",
				&path,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			spelling = NULL;
			spelling_length = 0U;
			if (!sqlparser_handle_identifier_spelling(
				    handle,
				    path.location,
				    0U,
				    &spelling,
				    &spelling_length) ||
			    spelling_length == 0U) {
				sqlparser_patch_identifier_path_clear(
					handle,
					&path);
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INTERNAL_ERROR,
					"name replacement spelling is missing");
				return SQLPARSER_STATUS_INTERNAL_ERROR;
			}
			status = sqlparser_statement_set_name_spelling(
				handle,
				selector.statement_index,
				selector.item_index,
				path.parts[0],
				spelling,
				out_error);
			sqlparser_patch_identifier_path_clear(
				handle,
				&path);
			return status;
		}
		case SQLPARSER_SELECTOR_KIND_VALUE:
		{
			char *value_sql;

			value_sql = NULL;
			status = sqlparser_patch_render_structured_sql(handle, patch, patch->sql, &value_sql, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			status = sqlparser_patch_set_value_sql(
				handle,
				&selector,
				value_sql,
				patch->literal,
				0,
				out_error);
			free(value_sql);
			return status;
		}
		case SQLPARSER_SELECTOR_KIND_ASSIGNMENT:
		case SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT:
			if (patch->literal != NULL) {
				if (patch->sql != NULL || patch->default_sql != NULL ||
				    patch->source_selector != NULL || patch->bind != NULL) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_INVALID_ARGUMENT,
						"assignment literal replacement cannot combine literal with another value source");
					return SQLPARSER_STATUS_INVALID_ARGUMENT;
				}
				return sqlparser_assignment_set_literal_by_selector(
					handle,
					&selector,
					patch->literal,
					out_error);
			}
			if (patch->sql == NULL) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "assignment replacement requires sql");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_assignment_set_sql_by_selector(handle, &selector, patch->sql, out_error);
		case SQLPARSER_SELECTOR_KIND_INSERT_CELL:
		{
			char *cell_sql;
			unsigned int active;

			if (patch->literal != NULL &&
			    !sqlparser_dialect_state_has_multi_insert(
				    handle->dialect,
				    handle->dialect_state)) {
				sqlparser_literal_view_t current_literal;

				if (patch->sql != NULL || patch->default_sql != NULL ||
				    patch->source_selector != NULL || patch->bind != NULL) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_INVALID_ARGUMENT,
						"insert cell literal replacement cannot combine another value source");
					return SQLPARSER_STATUS_INVALID_ARGUMENT;
				}
				memset(
					&current_literal,
					0,
					sizeof(current_literal));
				status = sqlparser_insert_cell_literal(
					handle,
					selector.statement_index,
					selector.row_index,
					selector.column_index,
					&current_literal,
					out_error);
				if (status == SQLPARSER_STATUS_OK) {
					return sqlparser_insert_set_cell_literal_in_place(
						handle,
						selector.statement_index,
						selector.row_index,
						selector.column_index,
						patch->literal,
						out_error);
				}
				if (status != SQLPARSER_STATUS_UNSUPPORTED) {
					return status;
				}
				sqlparser_error_clear(out_error);
			}
			cell_sql = NULL;
			status = sqlparser_patch_render_structured_sql(handle, patch, patch->sql, &cell_sql, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			active = handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_ACTIVE;
			if (active && sqlparser_dialect_state_has_multi_insert(handle->dialect, handle->dialect_state) &&
			    (patch->sql != NULL || (patch->literal != NULL && patch->literal->kind == SQLPARSER_LITERAL_KIND_FLOAT))) {
				int standalone = 1;
				status = sqlparser_patch_validate_expression_sql(handle, selector.statement_index,
					cell_sql, patch->literal, selector.kind, 0, &standalone, out_error);
				if (status == SQLPARSER_STATUS_NO_MEMORY || status == SQLPARSER_STATUS_RESOURCE_LIMIT) {
					free(cell_sql);
					return status;
				}
				if (status != SQLPARSER_STATUS_OK || !standalone) {
					/* Preserve the existing whole-statement path for non-expression fragments. */
					handle->patch_batch_flags &= ~SQLPARSER_PATCH_BATCH_ACTIVE;
					sqlparser_error_clear(out_error);
				}
			}
			status = sqlparser_insert_set_cell_sql_in_place(
				handle,
				selector.statement_index,
				selector.row_index,
				selector.column_index,
				cell_sql,
				out_error);
			handle->patch_batch_flags |= active;
			free(cell_sql);
			return status;
		}
		case SQLPARSER_SELECTOR_KIND_MERGE_INSERT_COLUMN:
			return sqlparser_patch_replace_merge_insert_column(
				handle,
				&selector,
				patch->sql,
				out_error);
		case SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL:
		{
			char *cell_sql;

			cell_sql = NULL;
			status = sqlparser_patch_render_structured_sql(
				handle,
				patch,
				patch->sql,
				&cell_sql,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			status = sqlparser_patch_replace_merge_insert_cell(
				handle,
				&selector,
				cell_sql,
				out_error);
			free(cell_sql);
			return status;
		}
		case SQLPARSER_SELECTOR_KIND_SELECT_TARGETS:
		case SQLPARSER_SELECTOR_KIND_SELECT_TARGET:
		case SQLPARSER_SELECTOR_KIND_DML_RESULT_TARGET:
		{
			char *target_sql;

			target_sql = NULL;
			status = sqlparser_patch_render_structured_sql(handle, patch, patch->sql, &target_sql, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			if (selector.kind == SQLPARSER_SELECTOR_KIND_SELECT_TARGETS) {
				status = sqlparser_select_set_targets_sql_in_place(
					handle,
					selector.statement_index,
					selector.item_index,
					target_sql,
					out_error);
			} else if (selector.kind == SQLPARSER_SELECTOR_KIND_SELECT_TARGET) {
				status = sqlparser_select_set_target_sql_in_place(
					handle,
					selector.statement_index,
					selector.item_index,
					selector.column_index,
					target_sql,
					out_error);
			} else {
				status = sqlparser_dml_result_set_target_sql(handle, &selector, target_sql, out_error);
			}
			free(target_sql);
			return status;
		}
		case SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK:
			if (patch->sql == NULL) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "DML result sink replacement requires sql");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_dml_result_set_sink_sql(handle, &selector, patch->sql, out_error);
		case SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK_COLUMN:
			if (patch->sql == NULL) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "DML result sink column replacement requires sql");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_dml_result_set_sink_column_sql(handle, &selector, patch->sql, out_error);
		case SQLPARSER_SELECTOR_KIND_MERGE_BRANCH_CONDITION:
		case SQLPARSER_SELECTOR_KIND_MERGE_DELETE_CONDITION:
			if (patch->sql == NULL) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"MERGE condition replacement requires sql");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_merge_condition_set_sql(
				handle,
				&selector,
				patch->sql,
				out_error);
		case SQLPARSER_SELECTOR_KIND_WHERE:
			if (patch->sql == NULL) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "where replacement requires sql");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_statement_set_where_sql_in_place(
				handle,
				selector.statement_index,
				selector.item_index,
				patch->sql,
				out_error);
		case SQLPARSER_SELECTOR_KIND_CLAUSE:
			if (patch->sql == NULL) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "clause replacement requires sql");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_statement_set_clause_sql_in_place(
				handle,
				selector.statement_index,
				selector.item_index,
				patch->sql,
				out_error);
		case SQLPARSER_SELECTOR_KIND_LITERAL:
		case SQLPARSER_SELECTOR_KIND_WHERE_LITERAL:
			if (patch->literal != NULL) {
				if (patch->sql != NULL || patch->default_sql != NULL ||
				    patch->source_selector != NULL || patch->bind != NULL) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_INVALID_ARGUMENT,
						"literal replacement cannot combine literal with another value source");
					return SQLPARSER_STATUS_INVALID_ARGUMENT;
				}
				return sqlparser_statement_set_literal_in_place(
					handle,
					selector.statement_index,
					selector.item_index,
					selector.kind ==
						SQLPARSER_SELECTOR_KIND_WHERE_LITERAL,
					patch->literal,
					out_error);
			}
			if (patch->sql == NULL) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "literal replacement requires sql");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_patch_set_legacy_literal_sql(
				handle,
				&selector,
				patch->sql,
				out_error);
		default:
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "selector kind cannot be replaced");
			return SQLPARSER_STATUS_UNSUPPORTED;
	}
}

static sqlparser_status_t sqlparser_patch_append_condition(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	sqlparser_bool_operator_t bool_operator;
	sqlparser_status_t status;

	if (patch == NULL || patch->selector == NULL || patch->sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "append_condition requires selector and sql");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (selector.kind != SQLPARSER_SELECTOR_KIND_WHERE && selector.kind != SQLPARSER_SELECTOR_KIND_CLAUSE) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "append_condition selector must be where or clause");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	bool_operator = patch->bool_operator != 0 ?
		patch->bool_operator :
		SQLPARSER_BOOL_OPERATOR_AND;
	if (selector.kind == SQLPARSER_SELECTOR_KIND_CLAUSE) {
		return sqlparser_statement_append_clause_condition_in_place(
			handle,
			selector.statement_index,
			selector.item_index,
			bool_operator,
			patch->sql,
			out_error);
	}
	return sqlparser_statement_append_where_sql_in_place(
		handle,
		selector.statement_index,
		selector.item_index,
		bool_operator,
		patch->sql,
		out_error);
}

static sqlparser_status_t sqlparser_patch_insert_assignment(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	sqlparser_error_t *out_error)
{
	sqlparser_patch_assignment_target_t target;
	sqlparser_selector_t selector;
	sqlparser_selector_t source_selector;
	sqlparser_status_t status;

	if (patch == NULL || patch->selector == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"insert_assignment requires selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (selector.kind != SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
	    selector.kind != SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "insert_assignment selector must be assignment");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (patch->source_selector != NULL) {
		if (patch->source_selector[0] == '\0' || patch->name == NULL ||
		    patch->name[0] == '\0' || patch->sql != NULL ||
		    patch->default_sql != NULL || patch->literal != NULL ||
		    patch->bind != NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"cloned assignment requires only name and source_selector");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		memset(&source_selector, 0, sizeof(source_selector));
		status = sqlparser_patch_parse_selector(
			patch->source_selector,
			&source_selector,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (source_selector.kind != SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
		    source_selector.kind !=
			    SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"source_selector must be an assignment selector");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		memset(&target, 0, sizeof(target));
		status = sqlparser_patch_parse_assignment_target(
			handle,
			selector.statement_index,
			patch->name,
			&target,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status =
			sqlparser_assignment_insert_from_assignment_value_by_selector(
				handle,
				&selector,
				&target.view,
				target.node->res_target->val->column_ref->location,
				&source_selector,
				out_error);
		sqlparser_patch_assignment_target_clear(
			handle,
			&target,
			status != SQLPARSER_STATUS_OK);
		return status;
	}
	if (patch->sql == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"insert_assignment requires sql or source_selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	return sqlparser_assignment_insert_sql_by_selector(handle, &selector, patch->sql, out_error);
}

static sqlparser_status_t sqlparser_patch_delete_assignment(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	sqlparser_status_t status;

	if (patch == NULL || patch->selector == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_assignment requires selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (selector.kind != SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
	    selector.kind != SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_assignment selector must be assignment");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	return sqlparser_assignment_delete_by_selector(handle, &selector, out_error);
}

static sqlparser_status_t sqlparser_patch_replace_assignment(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	sqlparser_status_t status;

	if (patch == NULL || patch->selector == NULL || patch->sql == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "replace_assignment requires selector and sql");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (selector.kind != SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
	    selector.kind != SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "replace_assignment selector must be assignment");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}

	return sqlparser_assignment_set_full_sql_by_selector(handle, &selector, patch->sql, out_error);
}

static PgQuery__Node *sqlparser_patch_new_insert_column_node(
	const char *name,
	int32_t location,
	sqlparser_error_t *out_error)
{
	PgQuery__Node *node;
	PgQuery__ResTarget *target;

	if (name == NULL || name[0] == '\0') {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "column name must not be NULL or empty");
		return NULL;
	}
	node = (PgQuery__Node *)calloc(1U, sizeof(*node));
	target = (PgQuery__ResTarget *)calloc(1U, sizeof(*target));
	if (node == NULL || target == NULL) {
		free(node);
		free(target);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return NULL;
	}
	pg_query__node__init(node);
	pg_query__res_target__init(target);
	node->node_case = PG_QUERY__NODE__NODE_RES_TARGET;
	node->res_target = target;
	target->name = sqlparser_strdup(name);
	if (target->name == NULL) {
		sqlparser_free_proto_node(node);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
		return NULL;
	}
	sqlparser_mark_proto_generated((ProtobufCMessage *)node);
	target->location = location;
	return node;
}

static PgQuery__Node **sqlparser_patch_alloc_node_array(size_t count, sqlparser_error_t *out_error)
{
	PgQuery__Node **items;

	if (count == 0U) {
		return NULL;
	}
	if (count > SIZE_MAX / sizeof(*items)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "node array is too large");
		return NULL;
	}
	items = (PgQuery__Node **)calloc(count, sizeof(*items));
	if (items == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
	}
	return items;
}

static void sqlparser_patch_copy_with_insert(
	PgQuery__Node **dest,
	PgQuery__Node **source,
	size_t count,
	size_t index,
	PgQuery__Node *node)
{
	if (index > count) {
		index = count;
	}
	if (index > 0U && source != NULL) {
		memcpy(dest, source, index * sizeof(*dest));
	}
	dest[index] = node;
	if (index < count && source != NULL) {
		memcpy(dest + index + 1U, source + index, (count - index) * sizeof(*dest));
	}
}

/* These lists own their nodes. Compaction cannot fail and leaves the AST
 * destructible after a later, terminal patch error. Retain the pointer-array
 * capacity until the next replacement or destruction rather than staging a
 * second array for deletion. */
static void sqlparser_patch_delete_node_at(
	PgQuery__Node ***items,
	size_t *count,
	size_t index)
{
	PgQuery__Node *removed_node;

	removed_node = (*items)[index];
	if (index + 1U < *count) {
		memmove(*items + index, *items + index + 1U,
			(*count - index - 1U) * sizeof(**items));
	}
	(*count)--;
	if (*count == 0U) {
		free(*items);
		*items = NULL;
	} else {
		(*items)[*count] = NULL;
	}
	sqlparser_free_proto_node(removed_node);
}

static sqlparser_status_t sqlparser_patch_insert_merge_insert(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	sqlparser_error_t *out_error)
{
	PgQuery__MergeWhenClause *clause;
	PgQuery__Node *column_node;
	PgQuery__Node *value_node;
	PgQuery__Node **next_targets;
	PgQuery__Node **next_values;
	sqlparser_patch_identifier_path_t column_path;
	char *value_sql;
	void *dialect_state;
	size_t target_count;
	size_t value_count;
	sqlparser_status_t status;
	int insert_target;
	int insert_value;

	insert_target = 0;
	insert_value = 0;
	status = sqlparser_patch_merge_insert_payload(
		patch,
		&insert_target,
		&insert_value,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	clause = NULL;
	status = sqlparser_patch_merge_insert_clause(
		handle,
		selector,
		NULL,
		&clause,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	target_count = clause->n_target_list;
	value_count = clause->n_values;
	if (value_count == 0U) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"MERGE INSERT insertion requires a VALUES list");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	if ((target_count > 0U && clause->target_list == NULL) ||
	    clause->values == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INTERNAL_ERROR,
			"MERGE INSERT column or value list is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}
	if ((insert_target && patch->index > target_count) ||
	    (insert_value && patch->index > value_count)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT insertion index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if ((insert_target && target_count == SIZE_MAX) ||
	    (insert_value && value_count == SIZE_MAX)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_RESOURCE_LIMIT,
			"MERGE INSERT column or value count is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	column_node = NULL;
	if (insert_target) {
		status = sqlparser_patch_parse_identifier_path(
			handle,
			selector->statement_index,
			patch->name,
			1U,
			"MERGE INSERT column name",
			&column_path,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		column_node = sqlparser_patch_new_insert_column_node(
			column_path.parts[0],
			column_path.location,
			out_error);
		sqlparser_patch_identifier_path_clear(handle, &column_path);
		if (column_node == NULL) {
			return out_error != NULL ?
				out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
	}
	value_sql = NULL;
	value_node = NULL;
	dialect_state = NULL;
	if (insert_value) {
		status = sqlparser_patch_render_structured_sql(
			handle,
			patch,
			patch->default_sql,
			&value_sql,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_free_proto_node(column_node);
			return status;
		}
		status = sqlparser_patch_parse_insert_cell_fragment(
			handle,
			selector->statement_index,
			value_sql,
			"MERGE INSERT value SQL",
			1,
			&value_node,
			&dialect_state,
			out_error);
		free(value_sql);
		if (status != SQLPARSER_STATUS_OK) {
			sqlparser_free_proto_node(column_node);
			return status;
		}
	}
	next_targets = NULL;
	if (insert_target) {
		next_targets = sqlparser_patch_alloc_node_array(
			target_count + 1U,
			out_error);
		if (next_targets == NULL) {
			sqlparser_free_proto_node(value_node);
			sqlparser_free_proto_node(column_node);
			sqlparser_handle_discard_dialect_state(
				handle, dialect_state);
			return out_error != NULL ?
				out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
	}
	next_values = NULL;
	if (insert_value) {
		next_values = sqlparser_patch_alloc_node_array(
			value_count + 1U,
			out_error);
		if (next_values == NULL) {
			free(next_targets);
			sqlparser_free_proto_node(value_node);
			sqlparser_free_proto_node(column_node);
			sqlparser_handle_discard_dialect_state(
				handle, dialect_state);
			return out_error != NULL ?
				out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
	}
	if (insert_target) {
		sqlparser_patch_copy_with_insert(
			next_targets,
			clause->target_list,
			target_count,
			patch->index,
			column_node);
		free(clause->target_list);
		clause->target_list = next_targets;
		clause->n_target_list = target_count + 1U;
	}
	if (insert_value) {
		sqlparser_patch_copy_with_insert(
			next_values,
			clause->values,
			value_count,
			patch->index,
			value_node);
		free(clause->values);
		clause->values = next_values;
		clause->n_values = value_count + 1U;
	}
	return sqlparser_handle_commit_ast_with_dialect_state(
		handle,
		dialect_state,
		out_error);
}

static sqlparser_status_t sqlparser_patch_delete_merge_insert_pair(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	sqlparser_error_t *out_error)
{
	PgQuery__MergeWhenClause *clause;
	size_t count;
	sqlparser_status_t status;

	clause = NULL;
	status = sqlparser_patch_merge_insert_clause(
		handle,
		selector,
		NULL,
		&clause,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	count = clause->n_target_list;
	if (count == 0U || clause->target_list == NULL ||
	    clause->n_values != count || clause->values == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"MERGE INSERT pair deletion requires matching explicit column and value lists");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	if (patch->index >= count) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"MERGE INSERT pair deletion index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (count <= 1U) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"cannot delete the last MERGE INSERT column and value");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	sqlparser_patch_delete_node_at(
		&clause->target_list, &clause->n_target_list, patch->index);
	sqlparser_patch_delete_node_at(
		&clause->values, &clause->n_values, patch->index);
	return sqlparser_handle_commit_ast(handle, out_error);
}

static sqlparser_status_t sqlparser_patch_insert_column(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	sqlparser_graph_insert_mode_t insert_mode;
	sqlparser_insert_source_kind_t insert_source;
	PgQuery__InsertStmt *stmt;
	PgQuery__SelectStmt *values_stmt;
	PgQuery__Node *column_node;
	PgQuery__Node *default_node;
	PgQuery__Node **next_cols;
	PgQuery__Node **source_nodes;
	PgQuery__Node **clone_nodes;
	PgQuery__List source_list;
	PgQuery__List clone_list;
	sqlparser_status_t status;
	char *parser_default_sql;
	char *rendered_default_sql;
	sqlparser_generated_source_t source;
	sqlparser_identifier_origin_map_t *origins;
	void *dialect_state;
	size_t row_index;
	size_t insert_index;
	size_t row_count;
	int name_only_values;

	if (patch == NULL || patch->selector == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "insert_column requires selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_SELECT_TARGETS) {
		char *target_sql;

		target_sql = NULL;
		status = sqlparser_patch_render_structured_sql(handle, patch, patch->sql, &target_sql, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status = sqlparser_select_insert_target_sql_in_place(
			handle,
			selector.statement_index,
			selector.item_index,
			patch->index,
			target_sql,
			out_error);
		free(target_sql);
		return status;
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_TARGETS) {
		char *target_sql;

		if (patch->name != NULL || patch->default_sql != NULL) {
			if (patch->name == NULL || patch->name[0] == '\0' ||
			    patch->default_sql == NULL || patch->default_sql[0] == '\0' ||
			    patch->sql != NULL || patch->source_selector != NULL ||
			    patch->literal != NULL || patch->bind != NULL) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"paired DML result insertion requires one target SQL and one receiver SQL");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			return sqlparser_dml_result_insert_target_receiver_sql(
				handle,
				&selector,
				patch->index,
				patch->default_sql,
				patch->name,
				out_error);
		}
		target_sql = NULL;
		status = sqlparser_patch_render_structured_sql(handle, patch, patch->sql, &target_sql, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status = sqlparser_dml_result_insert_target_sql(
			handle, &selector, patch->index, target_sql, out_error);
		free(target_sql);
		return status;
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK_COLUMNS) {
		if (patch->name == NULL || patch->name[0] == '\0') {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "DML result sink column insertion requires name");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		return sqlparser_dml_result_insert_sink_column_sql(
			handle, &selector, patch->index, patch->name, out_error);
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS) {
		char *branch_cell_sql;
		sqlparser_patch_identifier_path_t column_path;
		int name_only_branch;

		if (!sqlparser_dialect_state_has_multi_insert(
			    handle->dialect,
			    handle->dialect_state)) {
			return sqlparser_patch_insert_merge_insert(
				handle,
				patch,
				&selector,
				out_error);
		}
		if (selector.row_index != 0U) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"multi-insert branch selector must not include a DML index");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}

		if (patch->name == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "insert branch column requires name");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		status = sqlparser_patch_parse_identifier_path(
			handle,
			selector.statement_index,
			patch->name,
			1U,
			"insert branch column name",
			&column_path,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		sqlparser_patch_identifier_path_clear(handle, &column_path);
		branch_cell_sql = NULL;
		name_only_branch =
			sqlparser_patch_is_name_only_insert_column(patch);
		if (!name_only_branch) {
			status = sqlparser_patch_render_structured_sql(
				handle,
				patch,
				patch->default_sql,
				&branch_cell_sql,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
		}
		status = sqlparser_dialect_multi_insert_insert_column_sql(
			handle,
			selector.statement_index,
			selector.item_index,
			patch->index,
			patch->name,
			branch_cell_sql,
			out_error);
		free(branch_cell_sql);
		return status;
	}
	if (selector.kind != SQLPARSER_SELECTOR_KIND_INSERT_COLUMNS) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "insert_column selector is not a column list");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (patch->name == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "insert_column requires name");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	{
		sqlparser_patch_identifier_path_t column_path;

		status = sqlparser_patch_parse_identifier_path(
			handle,
			selector.statement_index,
			patch->name,
			1U,
			"insert column name",
			&column_path,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		column_node = sqlparser_patch_new_insert_column_node(
			column_path.parts[0],
			column_path.location,
			out_error);
		sqlparser_patch_identifier_path_clear(handle, &column_path);
		if (column_node == NULL) {
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
	}
	status = sqlparser_get_insert_stmt(handle, selector.statement_index, &stmt, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_free_proto_node(column_node);
		return status;
	}
	insert_source = sqlparser_insert_source_from_stmt(stmt);
	name_only_values = 0;
	if (sqlparser_patch_is_name_only_insert_column(patch)) {
		if (insert_source == SQLPARSER_INSERT_SOURCE_VALUES) {
			insert_mode = SQLPARSER_GRAPH_INSERT_MODE_VALUES;
			if (handle->dialect_ops != NULL &&
			    handle->dialect_ops->insert_mode != NULL) {
				insert_mode = handle->dialect_ops->insert_mode(
					handle->dialect_state,
					selector.statement_index,
					insert_mode);
			}
			if (stmt->relation != NULL &&
			    insert_mode == SQLPARSER_GRAPH_INSERT_MODE_VALUES &&
			    !sqlparser_dialect_state_has_multi_insert(
				    handle->dialect, handle->dialect_state)) {
				name_only_values = 1;
			}
		}
		if ((insert_source == SQLPARSER_INSERT_SOURCE_VALUES &&
		     !name_only_values) ||
		    (insert_source != SQLPARSER_INSERT_SOURCE_VALUES &&
		     insert_source != SQLPARSER_INSERT_SOURCE_QUERY)) {
			sqlparser_free_proto_node(column_node);
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_UNSUPPORTED,
				"name-only insert_column is unsupported for this INSERT form");
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
	}

	default_node = NULL;
	next_cols = NULL;
	source_nodes = NULL;
	clone_nodes = NULL;
	parser_default_sql = NULL;
	rendered_default_sql = NULL;
	origins = NULL;
	dialect_state = NULL;
	insert_index = patch->index > stmt->n_cols ? stmt->n_cols : patch->index;
	if (stmt->n_cols == SIZE_MAX) {
		sqlparser_free_proto_node(column_node);
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "insert column count is too large");
		return SQLPARSER_STATUS_RESOURCE_LIMIT;
	}
	if (name_only_values) {
		next_cols = sqlparser_patch_alloc_node_array(
			stmt->n_cols + 1U, out_error);
		if (next_cols == NULL) {
			sqlparser_free_proto_node(column_node);
			return out_error != NULL ?
				out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		sqlparser_patch_copy_with_insert(
			next_cols,
			stmt->cols,
			stmt->n_cols,
			insert_index,
			column_node);
		free(stmt->cols);
		stmt->cols = next_cols;
		stmt->n_cols++;
		return sqlparser_handle_commit_ast(handle, out_error);
	}
	if (insert_source == SQLPARSER_INSERT_SOURCE_QUERY) {
		next_cols = sqlparser_patch_alloc_node_array(stmt->n_cols + 1U, out_error);
		if (next_cols == NULL) {
			sqlparser_free_proto_node(column_node);
			return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
		}
		sqlparser_patch_copy_with_insert(next_cols, stmt->cols, stmt->n_cols, insert_index, column_node);
		free(stmt->cols);
		stmt->cols = next_cols;
		stmt->n_cols++;
		column_node = NULL;
		next_cols = NULL;
		return sqlparser_handle_commit_ast(handle, out_error);
	}
	status = sqlparser_get_insert_values_stmt(handle, selector.statement_index, &stmt, &values_stmt, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_free_proto_node(column_node);
		return status;
	}
	row_count = values_stmt->n_values_lists;
	status = sqlparser_patch_render_structured_sql(handle, patch, patch->default_sql, &rendered_default_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_free_proto_node(column_node);
		return status;
	}
	status = sqlparser_preprocess_handle_sql_fragment_for_mutation(
		handle,
		selector.statement_index,
		rendered_default_sql,
		"insert column default SQL",
		&parser_default_sql,
		&dialect_state,
		&origins,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		free(rendered_default_sql);
		sqlparser_free_proto_node(column_node);
		return status;
	}
	memset(&source, 0, sizeof(source));
	source.public_sql = rendered_default_sql;
	source.origins = origins;
	source.dialect = handle->dialect;
	source.spelling_handle = handle;
	source.candidate_dialect_state = dialect_state;
	source.statement_index = selector.statement_index;
	status = sqlparser_parse_insert_cell_node_sql(
		parser_default_sql,
		&source,
		&default_node,
		out_error);
	sqlparser_identifier_origin_map_destroy(origins);
	free(rendered_default_sql);
	rendered_default_sql = NULL;
	free(parser_default_sql);
	parser_default_sql = NULL;
	if (status != SQLPARSER_STATUS_OK) {
		sqlparser_free_proto_node(column_node);
		sqlparser_handle_discard_dialect_state(handle, dialect_state);
		return status;
	}
	next_cols = sqlparser_patch_alloc_node_array(stmt->n_cols + 1U, out_error);
	if (next_cols == NULL) {
		sqlparser_free_proto_node(column_node);
		sqlparser_free_proto_node(default_node);
		sqlparser_handle_discard_dialect_state(handle, dialect_state);
		return out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
	}
	sqlparser_patch_copy_with_insert(next_cols, stmt->cols, stmt->n_cols, insert_index, column_node);

	/* Nonempty public patches are destructive: attach each fully owned row
	 * immediately instead of keeping every old and replacement array live.
	 * On failure the caller destroys the handle; local cleanup owns only
	 * default_node and the metadata traversal arrays. */
	free(stmt->cols);
	stmt->cols = next_cols;
	stmt->n_cols++;
	next_cols = NULL;
	column_node = NULL;
	for (row_index = 0U; row_index < row_count; row_index++) {
		PgQuery__List *row_list;
		PgQuery__Node *cell_node;
		PgQuery__Node **next_items;
		size_t cell_index;

		if (values_stmt->values_lists[row_index] == NULL ||
		    values_stmt->values_lists[row_index]->node_case != PG_QUERY__NODE__NODE_LIST ||
		    values_stmt->values_lists[row_index]->list == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "insert row node is invalid");
			status = SQLPARSER_STATUS_INTERNAL_ERROR;
			goto insert_column_failed;
		}
		row_list = values_stmt->values_lists[row_index]->list;
		cell_index = patch->index > row_list->n_items ? row_list->n_items : patch->index;
		if (row_list->n_items == SIZE_MAX) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "insert row cell count is too large");
			status = SQLPARSER_STATUS_RESOURCE_LIMIT;
			goto insert_column_failed;
		}
		cell_node = NULL;
		status = sqlparser_clone_proto_node(default_node, &cell_node, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			goto insert_column_failed;
		}
		if (row_list->n_items + 1U > SIZE_MAX / sizeof(*next_items)) {
			sqlparser_free_proto_node(cell_node);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "node array is too large");
			status = SQLPARSER_STATUS_RESOURCE_LIMIT;
			goto insert_column_failed;
		}
		/* Only the pointer array moves; node addresses and dialect owners
		 * stay fixed. A failed realloc leaves the old row intact, and after
		 * success installing the independently owned cell cannot fail. */
		next_items = (PgQuery__Node **)realloc(
			row_list->items, (row_list->n_items + 1U) * sizeof(*next_items));
		if (next_items == NULL) {
			sqlparser_free_proto_node(cell_node);
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
			status = SQLPARSER_STATUS_NO_MEMORY;
			goto insert_column_failed;
		}
		row_list->items = next_items;
		if (cell_index < row_list->n_items) {
			memmove(next_items + cell_index + 1U, next_items + cell_index,
				(row_list->n_items - cell_index) * sizeof(*next_items));
		}
		next_items[cell_index] = cell_node;
		row_list->n_items++;
	}

	if (row_count > 0U &&
	    handle->dialect_ops != NULL &&
	    handle->dialect_ops->clone_ast_state != NULL) {
		source_nodes = sqlparser_patch_alloc_node_array(row_count, out_error);
		clone_nodes = sqlparser_patch_alloc_node_array(row_count, out_error);
		if (source_nodes == NULL || clone_nodes == NULL) {
			status = out_error != NULL ? out_error->code : SQLPARSER_STATUS_NO_MEMORY;
			goto insert_column_failed;
		}
		/* Keep one metadata traversal: dialect callbacks sort owner tables,
		 * so cloning metadata separately for every row can become quadratic. */
		for (row_index = 0U; row_index < row_count; row_index++) {
			PgQuery__List *row_list;
			size_t cell_index;

			row_list = values_stmt->values_lists[row_index]->list;
			cell_index = patch->index < row_list->n_items ?
				patch->index : row_list->n_items - 1U;
			source_nodes[row_index] = default_node;
			clone_nodes[row_index] = row_list->items[cell_index];
		}
		pg_query__list__init(&source_list);
		source_list.n_items = row_count;
		source_list.items = source_nodes;
		pg_query__list__init(&clone_list);
		clone_list.n_items = row_count;
		clone_list.items = clone_nodes;
		status = handle->dialect_ops->clone_ast_state(
			dialect_state,
			selector.statement_index,
			(ProtobufCMessage *)&source_list,
			(ProtobufCMessage *)&clone_list,
			out_error);
		free(source_nodes);
		free(clone_nodes);
		source_nodes = NULL;
		clone_nodes = NULL;
		if (status != SQLPARSER_STATUS_OK) {
			goto insert_column_failed;
		}
	}

	sqlparser_free_proto_node(default_node);
	return sqlparser_handle_commit_ast_with_dialect_state(
		handle, dialect_state, out_error);

insert_column_failed:
	free(source_nodes);
	free(clone_nodes);
	sqlparser_free_proto_node(default_node);
	sqlparser_handle_discard_dialect_state(handle, dialect_state);
	return status;
}

static sqlparser_status_t sqlparser_patch_delete_column(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	PgQuery__InsertStmt *stmt;
	PgQuery__SelectStmt *values_stmt;
	sqlparser_status_t status;
	size_t row_index;
	size_t row_count;

	if (patch == NULL || patch->selector == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_column requires selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_SELECT_TARGETS) {
		return sqlparser_select_delete_target_in_place(
			handle,
			selector.statement_index,
			selector.item_index,
			patch->index,
			out_error);
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_TARGETS) {
		return sqlparser_dml_result_delete_target(
			handle, &selector, patch->index, out_error);
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_DML_RESULT_SINK_COLUMNS) {
		return sqlparser_dml_result_delete_sink_column(
			handle, &selector, patch->index, out_error);
	}
	if (selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS &&
	    !sqlparser_dialect_state_has_multi_insert(
		    handle->dialect,
		    handle->dialect_state)) {
		return sqlparser_patch_delete_merge_insert_pair(
			handle,
			patch,
			&selector,
			out_error);
	}
	if (selector.kind != SQLPARSER_SELECTOR_KIND_INSERT_COLUMNS) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_column selector is not a column list");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_get_insert_stmt(handle, selector.statement_index, &stmt, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (sqlparser_insert_source_from_stmt(stmt) == SQLPARSER_INSERT_SOURCE_QUERY) {
		if (stmt->n_cols == 0U || patch->index >= stmt->n_cols) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_column index is out of range");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		sqlparser_patch_delete_node_at(&stmt->cols, &stmt->n_cols, patch->index);
		return sqlparser_handle_commit_ast(handle, out_error);
	}
	status = sqlparser_get_insert_values_stmt(handle, selector.statement_index, &stmt, &values_stmt, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	row_count = values_stmt->n_values_lists;
	if (stmt->n_cols > 0U) {
		if (patch->index >= stmt->n_cols) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_column index is out of range");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
	}
	for (row_index = 0U; row_index < row_count; row_index++) {
		PgQuery__List *row_list;

		if (values_stmt->values_lists[row_index] == NULL ||
		    values_stmt->values_lists[row_index]->node_case != PG_QUERY__NODE__NODE_LIST ||
		    values_stmt->values_lists[row_index]->list == NULL) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INTERNAL_ERROR, "insert row node is invalid");
			return SQLPARSER_STATUS_INTERNAL_ERROR;
		}
		row_list = values_stmt->values_lists[row_index]->list;
		if (patch->index >= row_list->n_items) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_column index is out of range");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		if (row_list->n_items <= 1U) {
			sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "cannot delete the last insert cell");
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
		sqlparser_patch_delete_node_at(&row_list->items, &row_list->n_items, patch->index);
	}
	if (stmt->n_cols > 0U) {
		sqlparser_patch_delete_node_at(&stmt->cols, &stmt->n_cols, patch->index);
	}
	return sqlparser_handle_commit_ast(handle, out_error);
}

static sqlparser_status_t sqlparser_patch_delete_row(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	sqlparser_error_t *out_error)
{
	sqlparser_selector_t selector;
	PgQuery__InsertStmt *stmt;
	PgQuery__SelectStmt *values_stmt;
	sqlparser_status_t status;
	size_t row_count;

	if (patch == NULL || patch->selector == NULL) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_row requires selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (selector.kind != SQLPARSER_SELECTOR_KIND_INSERT_ROW) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_row selector must be insert_row");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_get_insert_values_stmt(handle, selector.statement_index, &stmt, &values_stmt, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	(void)stmt;
	row_count = values_stmt->n_values_lists;
	if (selector.row_index >= row_count) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT, "delete_row index is out of range");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (row_count <= 1U) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "cannot delete the last insert row");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	sqlparser_patch_delete_node_at(
		&values_stmt->values_lists, &values_stmt->n_values_lists,
		selector.row_index);
	return sqlparser_handle_commit_ast(handle, out_error);
}

static sqlparser_status_t sqlparser_patch_validate_expression_sql(
	sqlparser_handle_t *handle,
	size_t statement_index,
	const char *sql_text,
	const sqlparser_literal_value_t *literal,
	sqlparser_selector_kind_t selector_kind,
	int raw_plain_verified,
	int *in_out_preserves_ordinals,
	sqlparser_error_t *out_error)
{
	PgQuery__Node *node;
	void *dialect_state;
	sqlparser_status_t status;
	int canonical_literal;

	node = NULL;
	dialect_state = NULL;
	/* Typed strings already quote both delimiters and MySQL backslashes; only the node kind is used here. */
	if (literal != NULL && literal->kind == SQLPARSER_LITERAL_KIND_STRING) {
		status = sqlparser_validate_handle_sql_input(handle, sql_text, "expression patch SQL", out_error);
		if (status == SQLPARSER_STATUS_OK && in_out_preserves_ordinals != NULL &&
		    selector_kind == SQLPARSER_SELECTOR_KIND_EXPRESSION)
			*in_out_preserves_ordinals = 0;
		return status;
	}
	if (literal == NULL && handle->dialect_ops != NULL &&
	    handle->dialect_ops->plain_ascii_string_fragments &&
	    selector_kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL &&
	    in_out_preserves_ordinals != NULL &&
	    (*in_out_preserves_ordinals == 2 ||
	     (*in_out_preserves_ordinals == 1 &&
	      ((handle->dialect == SQLPARSER_DIALECT_ORACLE &&
	        handle->dialect_ops == sqlparser_dialect_oracle_ops()) ||
	       (handle->dialect == SQLPARSER_DIALECT_KINGBASE_ORACLE &&
	        handle->dialect_ops == sqlparser_dialect_kingbase_oracle_ops()) ||
	       (handle->dialect == SQLPARSER_DIALECT_VASTBASE_ORACLE &&
	        handle->dialect_ops == sqlparser_dialect_vastbase_oracle_ops())))) &&
	    (raw_plain_verified || sqlparser_patch_plain_ascii_string_sql(sql_text))) {
		/* The recognizer proves STRING AConst classification and unchanged
		 * selector ordinals; retain the identical per-fragment limit check.
		 * Registered Oracle multi-insert planners use incoming 1, not 2.
		 * Their portable parse produces one STRING AConst, no dialect state,
		 * and leaves that incoming 1 untouched. Do not promote the planner's
		 * proof, admit incoming 0, or trust a copied/mismatched owner here. */
		return sqlparser_validate_handle_sql_input(
			handle, sql_text, "expression patch SQL", out_error);
	}
	canonical_literal = (literal != NULL && literal->kind != SQLPARSER_LITERAL_KIND_FLOAT) ||
		sqlparser_patch_portable_literal_sql(handle, sql_text);
	if (canonical_literal) {
		status = sqlparser_validate_handle_sql_input(handle, sql_text, "expression patch SQL", out_error);
		if (status == SQLPARSER_STATUS_OK)
			status = sqlparser_parse_insert_cell_node_sql(sql_text, NULL, &node, out_error);
	} else {
		status = sqlparser_patch_parse_insert_cell_fragment(handle, statement_index, sql_text,
			"expression patch SQL", 0, &node, &dialect_state, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	if (in_out_preserves_ordinals != NULL && *in_out_preserves_ordinals) {
		PgQuery__Node **nodes = &node;
		PgQuery__Node *value = sqlparser_unwrap_grouping_node(node);
		PgQuery__Node *nullif_arguments[2];
		size_t count = 1U, index;

		if (selector_kind == SQLPARSER_SELECTOR_KIND_EXPRESSION) {
			int function = sqlparser_graph_expression_function_info(value, NULL, &nodes, &count);
			if (function == 0) {
				*in_out_preserves_ordinals = 0;
				count = 0U;
			} else if (function == 2) {
				nullif_arguments[0] = value->a_expr->lexpr;
				nullif_arguments[1] = value->a_expr->rexpr;
				nodes = nullif_arguments;
				count = 2U;
			}
		}
		for (index = 0U; index < count; index++) {
			value = nodes != NULL ? sqlparser_unwrap_grouping_node(nodes[index]) : NULL;
			/* Pseudo columns can introduce opaque expressions and shift later selectors. */
			if (value == NULL || (value->node_case != PG_QUERY__NODE__NODE_A_CONST &&
			    value->node_case != PG_QUERY__NODE__NODE_PARAM_REF)) {
				*in_out_preserves_ordinals = 0;
				break;
			}
		}
		/* A parsed wrapper must not hide a fragment escaping its expression boundary. */
		if (*in_out_preserves_ordinals && !canonical_literal) {
			size_t depth = 0U;
			for (index = 0U; sql_text[index] != '\0';) {
				size_t skipped;
				if (sql_text[index] == ';' || (sql_text[index] == '@' && sql_text[index + 1U] == '@') ||
				    (sql_text[index] == '/' && sql_text[index + 1U] == '*' &&
				    (sql_text[index + 2U] == '+' || sql_text[index + 2U] == '!' ||
				     ((sql_text[index + 2U] == 'M' || sql_text[index + 2U] == 'm') && sql_text[index + 3U] == '!')))) {
					*in_out_preserves_ordinals = 0;
					break;
				}
				skipped = sqlparser_public_skip_quoted_or_comment(handle->dialect, sql_text, index);
				if (skipped != index) { index = skipped; continue; }
				if (sql_text[index] == '(') depth++;
				else if (sql_text[index] == ')') {
					if (depth == 0U) { *in_out_preserves_ordinals = 0; break; }
					depth--;
				}
				index++;
			}
			if (depth != 0U) *in_out_preserves_ordinals = 0;
		}
	}
	sqlparser_free_proto_node(node);
	sqlparser_handle_discard_dialect_state(handle, dialect_state);
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_plan_expression_surface_edit(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	sqlparser_surface_source_edits_t *edits,
	size_t *in_out_sql_length,
	int *in_out_preserves_ordinals,
	int *out_supported,
	sqlparser_error_t *out_error)
{
	sqlparser_graph_expression_kind_t expression_kind;
	sqlparser_patch_expression_args_surface_t arguments;
	char *insertion;
	char *rendered;
	const char *effective_sql;
	const char *replacement;
	size_t argument_count;
	size_t close;
	size_t open;
	size_t source_end;
	size_t source_start;
	size_t replacement_length;
	sqlparser_status_t status;
	int scan_status;

	if (handle == NULL || patch == NULL || selector == NULL ||
	    edits == NULL || in_out_sql_length == NULL || out_supported == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"expression surface edit arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION &&
	    selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARG &&
	    selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARGS) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"expression patch requires an expression selector");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_supported = 0;
	memset(&arguments, 0, sizeof(arguments));
	insertion = NULL;
	rendered = NULL;
	replacement = NULL;
	source_start = 0U;
	source_end = 0U;
	status = SQLPARSER_STATUS_OK;
	if (patch->name != NULL || patch->default_sql != NULL ||
	    patch->bool_operator != 0) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"expression patch contains an unsupported payload");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	status = sqlparser_query_graph_expression_source_span(
		handle,
		selector->statement_index,
		selector->item_index,
		&expression_kind,
		&source_start,
		&source_end,
		&open,
		&close,
		&argument_count,
		out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	effective_sql = sqlparser_effective_sql(handle);
	if (effective_sql == NULL ||
	    (effective_sql != handle->sql &&
	     strcmp(effective_sql, handle->sql) != 0) ||
	    source_start >= source_end || source_end > handle->sql_len) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"expression source span is not available");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	if (selector->kind == SQLPARSER_SELECTOR_KIND_EXPRESSION) {
		if (patch->op != SQLPARSER_PATCH_REPLACE) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"expression selector only supports replacement");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
	} else {
		if (expression_kind != SQLPARSER_GRAPH_EXPRESSION_FUNCTION ||
		    open < source_start || open >= close || close >= source_end ||
		    handle->sql[open] != '(' || handle->sql[close] != ')') {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"expression argument selector does not target a function");
			return SQLPARSER_STATUS_INVALID_ARGUMENT;
		}
		scan_status = sqlparser_patch_expression_argument_spans(
			handle,
			open,
			close,
			argument_count,
			&arguments);
		if (scan_status < 0) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_NO_MEMORY,
				"out of memory");
			return SQLPARSER_STATUS_NO_MEMORY;
		}
		if (scan_status == 0) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_UNSUPPORTED,
				"function argument source spans are not available");
			return SQLPARSER_STATUS_UNSUPPORTED;
		}
	}
	if (patch->op == SQLPARSER_PATCH_DELETE_ARGUMENT) {
		if (selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARGS ||
		    patch->sql != NULL || patch->source_selector != NULL ||
		    patch->literal != NULL || patch->bind != NULL) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"delete_argument requires an argument-list selector and no value");
			status = SQLPARSER_STATUS_INVALID_ARGUMENT;
			goto done;
		}
		if (!sqlparser_patch_expression_argument_deletion(
			    &arguments,
			    patch->index,
			    &source_start,
			    &source_end)) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"expression argument index is out of range");
			status = SQLPARSER_STATUS_INVALID_ARGUMENT;
			goto done;
		}
		replacement = "";
	} else {
		if ((patch->op == SQLPARSER_PATCH_INSERT_ARGUMENT &&
		     selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARGS) ||
		    (patch->op == SQLPARSER_PATCH_REPLACE &&
		     selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION &&
		     selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARG)) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"expression patch operation and selector do not match");
			status = SQLPARSER_STATUS_INVALID_ARGUMENT;
			goto done;
		}
		status = sqlparser_patch_render_structured_sql(
			handle, patch, patch->sql, &rendered, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			goto done;
		}
		if (rendered[0] == '\0') {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"expression patch SQL must not be empty");
			status = SQLPARSER_STATUS_INVALID_ARGUMENT;
			goto done;
		}
		status = sqlparser_patch_validate_expression_sql(
			handle,
			selector->statement_index,
			rendered,
			patch->literal,
			selector->kind,
			0,
			in_out_preserves_ordinals,
			out_error);
		if (status != SQLPARSER_STATUS_OK) {
			goto done;
		}
		if (patch->op == SQLPARSER_PATCH_INSERT_ARGUMENT) {
			status = sqlparser_patch_expression_argument_insertion(
				handle,
				&arguments,
				patch->index,
				rendered,
				&source_start,
				&insertion,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				goto done;
			}
			source_end = source_start;
			replacement = insertion;
		} else if (selector->kind ==
			   SQLPARSER_SELECTOR_KIND_EXPRESSION_ARG) {
			if (selector->column_index >= arguments.argument_count) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"expression argument index is out of range");
				status = SQLPARSER_STATUS_INVALID_ARGUMENT;
				goto done;
			}
			source_start = arguments.arguments[
				selector->column_index].value_start;
			source_end = arguments.arguments[
				selector->column_index].value_end;
			replacement = rendered;
		} else {
			replacement = rendered;
		}
	}
	if (!sqlparser_patch_control_surface_span_is_local(
		    handle,
		    selector->statement_index,
		    source_start,
		    source_end)) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_UNSUPPORTED,
			"expression source span crosses a statement boundary");
		status = SQLPARSER_STATUS_UNSUPPORTED;
		goto done;
	}
	replacement_length = replacement != NULL ? strlen(replacement) : 0U;
	if (rendered != NULL && replacement == rendered) {
		status = sqlparser_patch_inherit_string_prefix(
			handle, patch, source_start, source_end, &rendered, &replacement_length, out_error);
		if (status != SQLPARSER_STATUS_OK) goto done;
		replacement = rendered;
	}
	status = sqlparser_patch_batch_surface_edit(handle, edits, source_start, source_end,
		replacement, replacement_length, NULL, in_out_sql_length, 0, out_supported, out_error);

done:
	free(insertion);
	free(rendered);
	sqlparser_patch_expression_args_surface_clear(&arguments);
	return status;
}

/* A materialization barrier may reuse its owned AST when every planned
 * change is one complete, isolated literal token of the same lexer category.
 * This is a transaction proof, not a persistent semantic cache. Deferred and
 * already-applied edits are normalized alike from their validated SQL text. */
typedef struct {
	PgQuery__AConst **slot;
	PgQuery__AConst *replacement;
	int kind;
	int integer;
} sqlparser_patch_literal_rebase_t;

/* Keep non-canonical UTF-8 on the original parser path rather than infer
 * the active database-encoding rules from source bytes alone. */
static int sqlparser_patch_rebase_utf8(const char *text, size_t length)
{
	size_t index = 0U;
	while (index < length) {
		unsigned char first = (unsigned char)text[index++];
		unsigned int count, value, minimum;
		if (first < 0x80U) continue;
		if (first >= 0xc2U && first <= 0xdfU) { count = 1U; value = first & 0x1fU; minimum = 0x80U; }
		else if (first >= 0xe0U && first <= 0xefU) { count = 2U; value = first & 0x0fU; minimum = 0x800U; }
		else if (first >= 0xf0U && first <= 0xf4U) { count = 3U; value = first & 0x07U; minimum = 0x10000U; }
		else return 0;
		if (count > length - index) return 0;
		while (count--) {
			unsigned char byte = (unsigned char)text[index++];
			if ((byte & 0xc0U) != 0x80U) return 0;
			value = (value << 6U) | (byte & 0x3fU);
		}
		if (value < minimum || value > 0x10ffffU || (value >= 0xd800U && value <= 0xdfffU)) return 0;
	}
	return 1;
}

static int sqlparser_patch_rebase_token(const char *text, size_t length,
	int *out_integer)
{
	size_t index;
	unsigned int value = 0U;
	if (length >= 2U && text[0] == '\'') {
		if (!sqlparser_patch_rebase_utf8(text, length)) return 0;
		for (index = 1U; index < length; index++) {
			if (text[index] == '\\' || text[index] == '\0') return 0;
			if (text[index] != '\'') continue;
			if (index == length - 1U) return 1;
			if (text[index + 1U] != '\'') return 0;
			index++;
		}
		return 0;
	}
	if (length == 0U) return 0;
	for (index = 0U; index < length; index++) {
		unsigned int digit = (unsigned char)text[index] - (unsigned int)'0';
		if (digit > 9U || value > ((unsigned int)INT32_MAX - digit) / 10U) return 0;
		value = value * 10U + digit;
	}
	*out_integer = (int)value;
	return 2;
}

typedef struct {
	const sqlparser_surface_source_edits_t *edits;
	sqlparser_patch_literal_rebase_t *targets;
} sqlparser_patch_rebase_owner_context_t;

/* Called by the single coordinate-plan traversal. It records only owner-slot
 * identities; it neither changes the AST nor allocates semantic state. */
static int sqlparser_patch_rebase_owner(PgQuery__AConst **slot,
	int under_type_name, void *opaque)
{
	sqlparser_patch_rebase_owner_context_t *context = opaque;
	const sqlparser_surface_source_edits_t *edits = context->edits;
	sqlparser_patch_literal_rebase_t *targets = context->targets;
	PgQuery__AConst *constant = *slot;
	size_t left = 0U, right = edits->count;
	if (constant->location < 0) return 1;
	while (left < right) {
		size_t middle = left + (right - left) / 2U;
		if (edits->items[middle].source_start < (size_t)constant->location) left = middle + 1U;
		else right = middle;
	}
	if (left == edits->count || edits->items[left].source_start != (size_t)constant->location) return 1;
	/* TypeName descendants participate in grammar-time equality checks that
	 * can discard duplicate syntax (ordered-set aggregate arguments). */
	if (under_type_name || targets[left].slot != NULL || constant->isnull ||
	    (targets[left].kind == 1 ? constant->val_case != PG_QUERY__A__CONST__VAL_SVAL || constant->sval == NULL :
	     constant->val_case != PG_QUERY__A__CONST__VAL_IVAL || constant->ival == NULL)) return 0;
	targets[left].slot = slot;
	return 1;
}

static sqlparser_status_t sqlparser_patch_try_rebase_literals(
	sqlparser_handle_t *handle, const sqlparser_surface_source_edits_t *edits,
	char **owned_sql, int *out_handled, sqlparser_error_t *out_error)
{
	sqlparser_patch_literal_rebase_t *targets = NULL;
	sqlparser_ast_rebase_plan_t plan = {0};
	sqlparser_patch_rebase_owner_context_t owners;
	int planned;
	char *parser_sql = NULL;
	void *state = NULL;
	size_t index, old_cursor = 0U, new_cursor = 0U, new_length;
	sqlparser_status_t status = SQLPARSER_STATUS_OK;
	*out_handled = 0;
	if (handle->dialect != SQLPARSER_DIALECT_POSTGRESQL ||
	    handle->dialect_ops != sqlparser_dialect_postgresql_ops() ||
	    handle->dialect_ops != sqlparser_dialect_get_ops(SQLPARSER_DIALECT_POSTGRESQL) ||
	    handle->representation != SQLPARSER_REPRESENTATION_OWNED_AST ||
	    handle->ast == NULL || handle->control != NULL || handle->identifier_mutation_count != 0U ||
	    handle->sql == NULL || handle->parser_sql == NULL ||
	    handle->sql_len != handle->parser_sql_len ||
	    memcmp(handle->sql, handle->parser_sql, handle->sql_len) != 0 ||
	    edits->count == 0U || edits->count > SIZE_MAX / sizeof(*targets) ||
	    owned_sql == NULL || *owned_sql == NULL) return SQLPARSER_STATUS_OK;
	new_length = strlen(*owned_sql);
	if (!sqlparser_ast_rebase_edits_valid(edits, handle->sql_len, new_length)) return SQLPARSER_STATUS_OK;
	/* Cheap lexical/source proofs precede the one AST walk. Proof misses
	 * neither allocate an owner table nor traverse unrelated descriptors. */
	for (index = 0U; index < edits->count; index++) {
		const sqlparser_surface_source_edit_t *edit = &edits->items[index];
		size_t unchanged = edit->source_start - old_cursor;
		int old_integer, new_integer, kind;
		if (unchanged > new_length - new_cursor ||
		    memcmp(handle->sql + old_cursor, *owned_sql + new_cursor, unchanged) != 0) goto done;
		new_cursor += unchanged;
		if (edit->replacement_length > new_length - new_cursor ||
		    memcmp(edit->replacement, *owned_sql + new_cursor, edit->replacement_length) != 0) goto done;
		new_cursor += edit->replacement_length;
		old_cursor = edit->source_end;
		kind = sqlparser_patch_rebase_token(handle->sql + edit->source_start,
			edit->source_end - edit->source_start, &old_integer);
		if (kind == 0 || kind != sqlparser_patch_rebase_token(edit->replacement,
		    edit->replacement_length, &new_integer)) goto done;
		/* No token prefixes, suffixes, or PostgreSQL newline concatenation. */
		if ((edit->source_start > 0U &&
		     (sqlparser_public_char_is_ident((unsigned char)handle->sql[edit->source_start - 1U]) ||
		      handle->sql[edit->source_start - 1U] == '&' ||
		      (kind == 2 && handle->sql[edit->source_start - 1U] == '.'))) ||
		    (edit->source_end < handle->sql_len &&
		     (sqlparser_public_char_is_ident((unsigned char)handle->sql[edit->source_end]) ||
		      (kind == 2 && handle->sql[edit->source_end] == '.'))) ||
		    (kind == 1 && sqlparser_patch_source_string_is_adjacent(handle, edit->source_end))) goto done;
	}
	if (handle->sql_len - old_cursor != new_length - new_cursor ||
	    memcmp(handle->sql + old_cursor, *owned_sql + new_cursor, new_length - new_cursor) != 0) goto done;
	targets = (sqlparser_patch_literal_rebase_t *)calloc(edits->count, sizeof(*targets));
	if (targets == NULL) goto no_memory;
	for (index = 0U; index < edits->count; index++) {
		const sqlparser_surface_source_edit_t *edit = &edits->items[index];
		targets[index].kind = edit->replacement[0] == '\'' ? 1 : 2;
		if (targets[index].kind == 2)
			(void)sqlparser_patch_rebase_token(edit->replacement, edit->replacement_length, &targets[index].integer);
	}
	owners.edits = edits;
	owners.targets = targets;
	planned = sqlparser_ast_rebase_plan_build(&plan, handle->ast, edits,
		handle->sql_len, new_length, sqlparser_patch_rebase_owner, &owners);
	if (planned < 0) goto no_memory;
	if (!planned) goto done;
	for (index = 0U; index < edits->count; index++) if (targets[index].slot == NULL) goto done;
	status = sqlparser_validate_text_limit(*owned_sql, handle->limits.max_sql_bytes,
		"SQL input", NULL, out_error);
	if (status != SQLPARSER_STATUS_OK) goto done;
	status = handle->dialect_ops->preprocess(*owned_sql, &handle->limits, &parser_sql, &state, out_error);
	if (status != SQLPARSER_STATUS_OK) goto done;
	if (parser_sql == NULL || strcmp(parser_sql, *owned_sql) != 0) goto done;
	for (index = 0U; index < edits->count; index++) {
		const sqlparser_surface_source_edit_t *edit = &edits->items[index];
		PgQuery__AConst *replacement = (PgQuery__AConst *)calloc(1U, sizeof(*replacement));
		if (replacement == NULL) goto no_memory;
		pg_query__a__const__init(replacement);
		targets[index].replacement = replacement;
		if (targets[index].kind == 1) {
			size_t source, dest = 0U;
			replacement->val_case = PG_QUERY__A__CONST__VAL_SVAL;
			replacement->sval = (PgQuery__String *)calloc(1U, sizeof(*replacement->sval));
			if (replacement->sval == NULL) goto no_memory;
			pg_query__string__init(replacement->sval);
			replacement->sval->sval = (char *)malloc(edit->replacement_length - 1U);
			if (replacement->sval->sval == NULL) goto no_memory;
			for (source = 1U; source < edit->replacement_length - 1U; source++) {
				replacement->sval->sval[dest++] = edit->replacement[source];
				if (edit->replacement[source] == '\'') source++;
			}
			replacement->sval->sval[dest] = '\0';
		} else {
			replacement->val_case = PG_QUERY__A__CONST__VAL_IVAL;
			replacement->ival = (PgQuery__Integer *)calloc(1U, sizeof(*replacement->ival));
			if (replacement->ival == NULL) goto no_memory;
			pg_query__integer__init(replacement->ival);
			replacement->ival->ival = targets[index].integer;
		}
	}
	/* All proof, preprocessing and allocations precede mutation. Preprocessing
	 * never touches this AST. Consume stable coordinate slots before freeing
	 * any old AConst; no staged address survives the payload replacement. */
	sqlparser_ast_rebase_plan_apply(&plan);
	sqlparser_ast_rebase_plan_release(&plan);
	for (index = 0U; index < edits->count; index++) {
		PgQuery__AConst *previous = *targets[index].slot;
		targets[index].replacement->location = previous->location;
		*targets[index].slot = targets[index].replacement;
		targets[index].replacement = NULL;
		pg_query__a__const__free_unpacked(previous, NULL);
	}
	status = sqlparser_handle_commit_rebased_source(handle, owned_sql, &parser_sql, &state, out_error);
	if (status == SQLPARSER_STATUS_OK) *out_handled = 1;
	goto done;
no_memory:
	status = SQLPARSER_STATUS_NO_MEMORY;
	sqlparser_error_set_message(out_error, status, "out of memory");
done:
	sqlparser_ast_rebase_plan_release(&plan);
	if (targets != NULL) {
		for (index = 0U; index < edits->count; index++)
			if (targets[index].replacement != NULL) pg_query__a__const__free_unpacked(targets[index].replacement, NULL);
		free(targets);
	}
	if (state != NULL) handle->dialect_ops->destroy_state(state);
	free(parser_sql);
	return status;
}

static sqlparser_status_t sqlparser_patch_materialize_surface_edits(
	sqlparser_handle_t *handle,
	sqlparser_surface_source_edits_t *edits,
	sqlparser_error_t *out_error)
{
	char *patched_sql;
	sqlparser_status_t status;
	int saved_surface_complete;
	int owned_commit;

	if (handle == NULL || edits == NULL || edits->count == 0U ||
	    handle->surface_source_edits.items != NULL ||
	    handle->surface_source_edits.count != 0U ||
	    handle->surface_source_edits.capacity != 0U) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INTERNAL_ERROR,
			"surface edit materialization state is invalid");
		return SQLPARSER_STATUS_INTERNAL_ERROR;
	}

	patched_sql = NULL;
	saved_surface_complete = handle->surface_source_complete;
	handle->surface_source_edits = *edits;
	memset(edits, 0, sizeof(*edits));
	handle->surface_source_complete = 1;
	status = sqlparser_restore_source_envelope(
		handle,
		&patched_sql,
		out_error);
	*edits = handle->surface_source_edits;
	memset(
		&handle->surface_source_edits,
		0,
		sizeof(handle->surface_source_edits));
	handle->surface_source_complete = saved_surface_complete;
	if (status != SQLPARSER_STATUS_OK) {
		free(patched_sql);
		return status;
	}

	/* Keep the original planner, validation and materialization ordering.
	 * Only the final rebuild can be replaced by an owner-certified commit. */
	status = sqlparser_oracle_try_commit_multi_insert_strings(
		handle, edits, &patched_sql, &owned_commit, out_error);
	if (status == SQLPARSER_STATUS_OK && !owned_commit)
		status = sqlparser_patch_try_rebase_literals(handle, edits, &patched_sql, &owned_commit, out_error);
	sqlparser_surface_source_edits_release(edits);
	if (status == SQLPARSER_STATUS_OK && !owned_commit) {
		status = sqlparser_handle_reparse_destructive(handle, &patched_sql, out_error);
	}
	free(patched_sql);
	return status;
}

static sqlparser_status_t sqlparser_patch_materialize_current_sql(
	sqlparser_handle_t *handle,
	sqlparser_surface_source_edits_t *edits,
	int *in_out_surface_complete,
	sqlparser_error_t *out_error)
{
	char *current_sql;
	sqlparser_status_t status;

	if (handle == NULL || edits == NULL ||
	    in_out_surface_complete == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"current SQL materialization arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (edits->count > 0U) {
		status = sqlparser_patch_materialize_surface_edits(
			handle, edits, out_error);
		if (status == SQLPARSER_STATUS_OK) {
			*in_out_surface_complete = 1;
		}
		return status;
	}
	if (*in_out_surface_complete) {
		handle->surface_source_complete = 1;
		return SQLPARSER_STATUS_OK;
	}
	current_sql = NULL;
	status = sqlparser_deparse(handle, &current_sql, out_error);
	if (status != SQLPARSER_STATUS_OK) {
		return status;
	}
	status = sqlparser_handle_reparse_destructive(handle, &current_sql, out_error);
	sqlparser_string_free(current_sql);
	if (status != SQLPARSER_STATUS_OK) return status;
	*in_out_surface_complete = 1;
	return SQLPARSER_STATUS_OK;
}

/* Keep the AST and its owner metadata immutable for a run of string edits. */
static sqlparser_status_t sqlparser_patch_native_string_target(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	int source_verified,
	int *out_supported,
	PgQuery__Node **out_node,
	ProtobufCMessage **out_parent,
	sqlparser_error_t *out_error)
{
	PgQuery__Node *node = NULL;
	sqlparser_status_t status = SQLPARSER_STATUS_OK;

	*out_supported = 0;
	if (patch->op != SQLPARSER_PATCH_REPLACE || patch->bind != NULL ||
	    patch->source_selector != NULL ||
	    (!source_verified && (patch->literal != NULL ? patch->literal->kind != SQLPARSER_LITERAL_KIND_STRING || patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO || patch->sql != NULL :
	     (selector->kind != SQLPARSER_SELECTOR_KIND_SELECT_TARGET &&
	      selector->kind != SQLPARSER_SELECTOR_KIND_INSERT_CELL) || patch->sql == NULL ||
	     patch->sql[0] != '\'' || !sqlparser_patch_portable_literal_sql(handle, patch->sql))))
		return SQLPARSER_STATUS_OK;
	switch (selector->kind) {
		case SQLPARSER_SELECTOR_KIND_INSERT_CELL:
			if (sqlparser_dialect_state_has_multi_insert(handle->dialect, handle->dialect_state))
				return SQLPARSER_STATUS_OK;
			status = sqlparser_get_insert_cell_node(handle, selector->statement_index,
				selector->row_index, selector->column_index, &node, out_error);
			break;
		case SQLPARSER_SELECTOR_KIND_ASSIGNMENT:
		case SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT:
			status = sqlparser_assignment_value_node_by_selector(handle, selector, NULL, &node, out_parent, out_error);
			break;
		case SQLPARSER_SELECTOR_KIND_LITERAL:
		case SQLPARSER_SELECTOR_KIND_WHERE_LITERAL:
			status = sqlparser_find_statement_literal_node(handle, selector->statement_index,
				selector->item_index, selector->kind == SQLPARSER_SELECTOR_KIND_WHERE_LITERAL,
				&node, NULL, out_parent, out_error);
			break;
		case SQLPARSER_SELECTOR_KIND_SELECT_TARGET:
		{
			PgQuery__SelectStmt *stmt = NULL;
			status = sqlparser_get_select_stmt_by_target_list_index(handle,
				selector->statement_index, selector->item_index, &stmt, out_error);
			if (status == SQLPARSER_STATUS_OK && selector->column_index < stmt->n_target_list &&
			    stmt->target_list != NULL && stmt->target_list[selector->column_index] != NULL &&
			    stmt->target_list[selector->column_index]->node_case == PG_QUERY__NODE__NODE_RES_TARGET &&
			    stmt->target_list[selector->column_index]->res_target != NULL)
				node = stmt->target_list[selector->column_index]->res_target->val;
			break;
		}
		case SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL:
		{
			PgQuery__MergeWhenClause *clause = NULL;
			status = sqlparser_patch_merge_insert_clause(handle, selector, NULL, &clause, out_error);
			if (status == SQLPARSER_STATUS_OK && selector->column_index < clause->n_values && clause->values != NULL)
				node = clause->values[selector->column_index];
			break;
		}
		default:
			break;
	}
	if (status == SQLPARSER_STATUS_UNSUPPORTED) {
		sqlparser_error_clear(out_error);
		return SQLPARSER_STATUS_OK;
	}
	node = sqlparser_unwrap_grouping_node(node);
	if (node != NULL && node->node_case == PG_QUERY__NODE__NODE_A_CONST && node->a_const != NULL)
		*out_supported = !node->a_const->isnull && node->a_const->val_case == PG_QUERY__A__CONST__VAL_SVAL;
	if (*out_supported) *out_node = node;
	return status;
}

static sqlparser_status_t sqlparser_patch_can_defer_surface(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	const sqlparser_surface_source_edits_t *edits,
	int pending,
	sqlparser_view_expression_source_cache_t *source_cache,
	int *out_defer,
	PgQuery__Node **out_node,
	ProtobufCMessage **out_parent,
	sqlparser_error_t *out_error)
{
	sqlparser_query_graph_view_t graph;
	sqlparser_graph_expression_t expression;
	sqlparser_graph_expression_argument_t argument;
	sqlparser_graph_expression_kind_t kind;
	size_t argument_index, index, start, end, open, close, count;
	sqlparser_status_t status;

	*out_defer = 0;
	*out_node = NULL;
	*out_parent = NULL;
	if ((handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_ACTIVE) == 0U ||
	    handle->control != NULL || selector == NULL || patch->name != NULL ||
	    patch->default_sql != NULL || patch->bool_operator != 0) {
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_native_string_target(handle, patch, selector, 0, out_defer, out_node, out_parent, out_error);
	if (status != SQLPARSER_STATUS_OK) return status;
	if (*out_defer) {
		*out_defer = 2; /* String-only edits preserve all literal selector ordinals. */
		return SQLPARSER_STATUS_OK;
	}
	if (patch->op == SQLPARSER_PATCH_REPLACE && selector->kind == SQLPARSER_SELECTOR_KIND_ASSIGNMENT) {
		sqlparser_assignment_view_t assignment;
		if (!pending || patch->literal == NULL || patch->source_selector != NULL) return SQLPARSER_STATUS_OK;
		status = sqlparser_selector_update_assignment(handle, selector, &assignment, out_error);
		if (status == SQLPARSER_STATUS_OK) *out_defer = assignment.value_kind == SQLPARSER_VALUE_KIND_LITERAL;
		return status;
	}
	if (patch->op == SQLPARSER_PATCH_REPLACE && selector->kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL) {
		const sqlparser_dialect_multi_insert_t *multi =
			sqlparser_dialect_state_multi_insert(handle->dialect, handle->dialect_state);
		if (patch->sql != NULL && patch->sql[0] == '\0') return SQLPARSER_STATUS_OK;
		if (multi != NULL) {
			const sqlparser_dialect_multi_insert_branch_t *branch;
			const sqlparser_dialect_multi_insert_value_t *legacy;
			if (selector->statement_index != 0U || selector->row_index >= multi->branch_count ||
			    selector->column_index >= multi->branches[selector->row_index].cell_count) return SQLPARSER_STATUS_OK;
			branch = &multi->branches[selector->row_index];
			legacy = sqlparser_oracle_cell_legacy(branch, selector->column_index);
			if (!sqlparser_oracle_cell_has_literal(branch, selector->column_index) &&
			    (legacy == NULL || !legacy->has_bind)) return SQLPARSER_STATUS_OK;
		} else {
			sqlparser_literal_view_t literal;
			if (!pending && patch->source_selector == NULL) return SQLPARSER_STATUS_OK;
			status = sqlparser_insert_cell_literal(handle, selector->statement_index,
				selector->row_index, selector->column_index, &literal, out_error);
			if (status == SQLPARSER_STATUS_UNSUPPORTED) {
				sqlparser_error_clear(out_error);
				return SQLPARSER_STATUS_OK;
			}
			if (status != SQLPARSER_STATUS_OK) return status;
		}
		if (patch->source_selector != NULL) {
			sqlparser_selector_t source;
			int found;
			status = sqlparser_patch_parse_selector(patch->source_selector, &source, out_error);
			if (status != SQLPARSER_STATUS_OK) return status;
			if (source.kind != SQLPARSER_SELECTOR_KIND_INSERT_CELL) return SQLPARSER_STATUS_OK;
			/* Positional binds can be renumbered by earlier edits outside this source span. */
			if (pending) {
				if (multi != NULL) {
					if (source.statement_index != 0U || source.row_index >= multi->branch_count ||
					    source.column_index >= multi->branches[source.row_index].cell_count ||
					    !sqlparser_oracle_cell_has_literal(
						    &multi->branches[source.row_index], source.column_index))
						return SQLPARSER_STATUS_OK;
				} else {
					sqlparser_literal_view_t literal;
					status = sqlparser_insert_cell_literal(handle, source.statement_index,
						source.row_index, source.column_index, &literal, out_error);
					if (status == SQLPARSER_STATUS_UNSUPPORTED) {
						sqlparser_error_clear(out_error);
						return SQLPARSER_STATUS_OK;
					}
					if (status != SQLPARSER_STATUS_OK) return status;
				}
			}
			found = sqlparser_view_insert_cell_source_span(handle, NULL, source_cache, 0,
				source.statement_index, source.row_index, source.column_index, &start, &end, out_error);
			if (found < 0) return out_error != NULL ? out_error->code : SQLPARSER_STATUS_INTERNAL_ERROR;
			if (found == 0) return SQLPARSER_STATUS_OK;
			if (edits->count > 0U && edits->items[edits->count - 1U].source_end >= start) {
				for (index = 0U; index < edits->count && edits->items[index].source_start <= end; index++) {
					if (sqlparser_patch_surface_ranges_overlap(edits->items[index].source_start,
					    edits->items[index].source_end, start, end)) return SQLPARSER_STATUS_OK;
				}
			}
		}
		*out_defer = 1;
		return SQLPARSER_STATUS_OK;
	}
	if (patch->source_selector != NULL ||
	    (selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARG &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARGS)) return SQLPARSER_STATUS_OK;
	status = sqlparser_statement_query_graph(handle, selector->statement_index, &graph, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		status = sqlparser_query_graph_expression_at(&graph, selector->item_index, &expression, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) return status;
	if (expression.kind != SQLPARSER_GRAPH_EXPRESSION_FUNCTION) return SQLPARSER_STATUS_OK;
	status = sqlparser_query_graph_expression_source_span(handle, selector->statement_index,
		selector->item_index, &kind, &start, &end, &open, &close, &count, out_error);
	if (status != SQLPARSER_STATUS_OK) return status;
	/* Changing an argument list or replacing its parent invalidates its old indices. */
	if (edits->count > 0U && edits->items[edits->count - 1U].source_end >= start) {
		for (index = 0U; index < edits->count && edits->items[index].source_start <= end; index++) {
			const sqlparser_surface_source_edit_t *edit = &edits->items[index];
			if (sqlparser_patch_surface_ranges_overlap(edit->source_start, edit->source_end, start, end) &&
			    (selector->kind != SQLPARSER_SELECTOR_KIND_EXPRESSION_ARG ||
			     edit->source_start == edit->source_end || edit->replacement_length == 0U ||
			     (edit->source_start <= start && edit->source_end >= end) ||
			     sqlparser_public_skip_trivia(handle->dialect, edit->replacement, 0U) != 0U ||
			     isspace((unsigned char)edit->replacement[edit->replacement_length - 1U]) ||
			     (edit->replacement_length >= 2U &&
			      memcmp(edit->replacement + edit->replacement_length - 2U, "*/", 2U) == 0)))
				return SQLPARSER_STATUS_OK;
		}
	}
	if (patch->op == SQLPARSER_PATCH_INSERT_ARGUMENT) {
		*out_defer = 1;
		return SQLPARSER_STATUS_OK;
	}
	count = selector->kind == SQLPARSER_SELECTOR_KIND_EXPRESSION ? expression.arguments.count : 1U;
	for (index = 0U; index < count; index++) {
		size_t ordinal = selector->kind == SQLPARSER_SELECTOR_KIND_EXPRESSION ? index :
			patch->op == SQLPARSER_PATCH_DELETE_ARGUMENT ? patch->index : selector->column_index;
		status = sqlparser_query_graph_span_index_at(&graph, expression.arguments, ordinal, &argument_index, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		status = sqlparser_query_graph_expression_argument_at(&graph, argument_index, &argument, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		if (argument.has_nested_expression ||
		    (argument.kind != SQLPARSER_GRAPH_EXPRESSION_ARGUMENT_LITERAL &&
		     argument.kind != SQLPARSER_GRAPH_EXPRESSION_ARGUMENT_BIND &&
		     argument.kind != SQLPARSER_GRAPH_EXPRESSION_ARGUMENT_FIELD))
			return SQLPARSER_STATUS_OK;
	}
	*out_defer = 1;
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_apply_surface_batch(
	sqlparser_handle_t *handle,
	const sqlparser_patch_t *patch,
	const sqlparser_selector_t *selector,
	sqlparser_surface_source_edits_t *edits,
	sqlparser_view_expression_source_cache_t *caches,
	sqlparser_patch_sqlserver_surface_cache_t *sqlserver_surface_cache,
	int *pending, size_t *sql_length, int *surface_complete,
	int *out_applied,
	sqlparser_error_t *out_error)
{
	int expression = patch->op == SQLPARSER_PATCH_INSERT_ARGUMENT || patch->op == SQLPARSER_PATCH_DELETE_ARGUMENT ||
		(selector != NULL && (selector->kind == SQLPARSER_SELECTOR_KIND_EXPRESSION ||
		 selector->kind == SQLPARSER_SELECTOR_KIND_EXPRESSION_ARG || selector->kind == SQLPARSER_SELECTOR_KIND_EXPRESSION_ARGS));
	int defer = 0, supported, preserves, attempt;
	PgQuery__Node *known_node = NULL;
	ProtobufCMessage *known_parent = NULL;
	sqlparser_status_t status;

	*out_applied = 0;
	if (!*pending && !expression && (selector == NULL ||
	    (selector->kind != SQLPARSER_SELECTOR_KIND_INSERT_CELL &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_LITERAL &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_WHERE_LITERAL &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_SELECT_TARGET &&
	     selector->kind != SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL)))
		return SQLPARSER_STATUS_OK;
	if (*pending) {
		/* General expression edits can change the global literal enumeration. */
		if (*pending != 1 || selector == NULL ||
		    (selector->kind != SQLPARSER_SELECTOR_KIND_LITERAL && selector->kind != SQLPARSER_SELECTOR_KIND_WHERE_LITERAL)) {
			status = sqlparser_patch_can_defer_surface(handle, patch, selector, edits, 1, &caches[1], &defer,
				&known_node, &known_parent, out_error);
			if (status != SQLPARSER_STATUS_OK) return status;
		}
		if (!defer || (*pending == 2 && defer != 2)) {
			status = sqlparser_patch_materialize_surface_edits(handle, edits, out_error);
			if (status != SQLPARSER_STATUS_OK) return status;
			*pending = 0;
			*surface_complete = 1;
		}
	}
	if (!*pending) {
		memset(caches, 0, 2U * sizeof(*caches));
		memset(sqlserver_surface_cache, 0, sizeof(*sqlserver_surface_cache));
		if (expression) {
			status = sqlparser_patch_materialize_current_sql(handle, edits, surface_complete, out_error);
			if (status != SQLPARSER_STATUS_OK) return status;
		} else if (!*surface_complete || edits->count != 0U ||
			   (handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY) != 0U) {
			return SQLPARSER_STATUS_OK;
		}
		status = sqlparser_patch_can_defer_surface(handle, patch, selector, edits, 0, &caches[1], &defer,
			&known_node, &known_parent, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		*sql_length = handle->sql_len;
	}
	if (!expression && !defer) return SQLPARSER_STATUS_OK;
	for (attempt = 0; attempt < 2; attempt++) {
		supported = 0;
		preserves = defer;
		if (expression) {
			status = sqlparser_patch_plan_expression_surface_edit(handle, patch, selector, edits,
				sql_length, &preserves, &supported, out_error);
		} else {
			status = sqlparser_patch_plan_surface_edit(handle, patch, selector, edits,
				&caches[0], sqlserver_surface_cache, known_node, known_parent, sql_length, 0, 0, NULL, NULL, &preserves, &supported, out_error);
		}
		if (status != SQLPARSER_STATUS_OK) return status;
		if (supported || !*pending) break;
		status = sqlparser_patch_materialize_surface_edits(handle, edits, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		*pending = 0;
		*surface_complete = 1;
		*sql_length = handle->sql_len;
		memset(caches, 0, 2U * sizeof(*caches));
		memset(sqlserver_surface_cache, 0, sizeof(*sqlserver_surface_cache));
		status = sqlparser_patch_can_defer_surface(handle, patch, selector, edits, 0, &caches[1], &defer,
			&known_node, &known_parent, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		if (!expression && !defer) return SQLPARSER_STATUS_OK;
	}
	if (!supported) {
		if (!expression) return SQLPARSER_STATUS_OK;
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_UNSUPPORTED, "expression source edit is not supported");
		return SQLPARSER_STATUS_UNSUPPORTED;
	}
	*out_applied = 1;
	if (preserves) {
		if (*pending != 1) *pending = preserves;
		return SQLPARSER_STATUS_OK;
	}
	status = sqlparser_patch_materialize_surface_edits(handle, edits, out_error);
	if (status == SQLPARSER_STATUS_OK) {
		*pending = 0;
		*surface_complete = 1;
	}
	return status;
}

static size_t sqlparser_patch_multi_insert_branch_size(
	const sqlparser_handle_t *handle,
	size_t branch_index)
{
	const sqlparser_dialect_multi_insert_t *multi;
	const sqlparser_dialect_multi_insert_branch_t *branch;
	size_t size;
	size_t index;
	size_t length;

	multi = sqlparser_dialect_state_multi_insert(handle->dialect, handle->dialect_state);
	if (multi == NULL || branch_index >= multi->branch_count) {
		return SIZE_MAX;
	}
	branch = &multi->branches[branch_index];
	if (branch->column_count > (SIZE_MAX - 1U) / 2U || branch->cell_count > SIZE_MAX / 2U) {
		return SIZE_MAX;
	}
	/* Only column/value text and its separators change within a deferred run. */
	size = branch->column_count > 0U ? branch->column_count * 2U + 1U : 0U;
	length = branch->cell_count > 0U ? (branch->cell_count - 1U) * 2U : 0U;
	if (length > SIZE_MAX - size) {
		return SIZE_MAX;
	}
	size += length;
	for (index = 0U; index < branch->column_count; index++) {
		length = strlen(branch->columns[index].sql);
		if (length > SIZE_MAX - size) {
			return SIZE_MAX;
		}
		size += length;
	}
	for (index = 0U; index < branch->cell_count; index++) {
		length = strlen(sqlparser_oracle_cell_public_sql(branch, index));
		if (length > SIZE_MAX - size) {
			return SIZE_MAX;
		}
		size += length;
	}
	return size;
}

static sqlparser_status_t sqlparser_apply_patch_in_place(
	sqlparser_handle_t *handle,
	const sqlparser_patch_list_t *patches,
	sqlparser_surface_source_edits_t *surface_edits,
	int *in_out_surface_complete,
	sqlparser_error_t *out_error)
{
	size_t index;
	sqlparser_status_t status;
	int surface_edits_pending;
	sqlparser_patch_sqlserver_surface_cache_t sqlserver_surface_cache = {0};
	size_t surface_sql_length;
	size_t multi_sql_length;
	/* Separate read/write cursors keep repeated source copies from resetting target scans. */
	sqlparser_view_expression_source_cache_t source_caches[2] = {{0}};

	surface_edits_pending = 0;
	surface_sql_length = 0U;
	multi_sql_length = 0U;
	for (index = 0U; index < patches->count; index++) {
		const sqlparser_patch_t *patch;
		const sqlparser_selector_t *planned_selector;
		sqlparser_selector_t replace_selector;
		sqlparser_selector_t surface_selector;
		size_t prior_surface_count;
		int surface_applied;
		int multi_insert;
		int defer_multi_insert;
		unsigned int batch_active;
		size_t multi_branch_index;
		size_t multi_branch_size;
		int structural_insert_surface;
		int surface_supported;

		patch = &patches->items[index];
		planned_selector = NULL;
		surface_applied = 0;
		defer_multi_insert = 0;
		batch_active = handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_ACTIVE;
		multi_insert = sqlparser_dialect_state_has_multi_insert(handle->dialect, handle->dialect_state);
		multi_branch_index = 0U;
		multi_branch_size = 0U;
		if ((handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY) == 0U) {
			multi_sql_length = 0U;
		}
		surface_supported = 0;
		if (patch->op == SQLPARSER_PATCH_REPLACE ||
		    patch->op == SQLPARSER_PATCH_INSERT_ARGUMENT || patch->op == SQLPARSER_PATCH_DELETE_ARGUMENT) {
			status = sqlparser_patch_parse_selector(patch->selector, &replace_selector, out_error);
			if (status != SQLPARSER_STATUS_OK) return status;
			planned_selector = &replace_selector;
		}
		status = sqlparser_patch_apply_surface_batch(handle, patch, planned_selector, surface_edits, source_caches,
			&sqlserver_surface_cache,
			&surface_edits_pending, &surface_sql_length, in_out_surface_complete, &surface_applied, out_error);
		if (status != SQLPARSER_STATUS_OK) return status;
		if (surface_applied) continue;
		if (batch_active && multi_insert) {
			status = sqlparser_patch_parse_selector(patch->selector, &surface_selector, out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			defer_multi_insert =
				(patch->op == SQLPARSER_PATCH_REPLACE &&
				 surface_selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL) ||
				(patch->op == SQLPARSER_PATCH_INSERT_COLUMN &&
				 surface_selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS);
			multi_branch_index = surface_selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL ?
				surface_selector.row_index : surface_selector.item_index;
			/* Cell fragments are validated locally before deferred state updates. */
			defer_multi_insert = defer_multi_insert && patch->default_sql == NULL &&
				(patch->op == SQLPARSER_PATCH_REPLACE ||
				 (patch->sql == NULL && (patch->literal == NULL || patch->literal->kind != SQLPARSER_LITERAL_KIND_FLOAT)));
			if (defer_multi_insert && patch->source_selector != NULL) {
				status = sqlparser_patch_parse_selector(patch->source_selector, &surface_selector, out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				defer_multi_insert = surface_selector.kind == SQLPARSER_SELECTOR_KIND_INSERT_CELL;
			}
			if (!defer_multi_insert &&
			    (handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY) != 0U) {
				status = sqlparser_patch_materialize_current_sql(
					handle, surface_edits, in_out_surface_complete, out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
			}
		}
		if (patch->op == SQLPARSER_PATCH_REPLACE) {
			if (replace_selector.kind ==
				    SQLPARSER_SELECTOR_KIND_INSERT_CELL &&
			    patch->sql != NULL && patch->sql[0] == '\0') {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"insert cell SQL must not be empty");
				return SQLPARSER_STATUS_INVALID_ARGUMENT;
			}
			if (replace_selector.kind ==
			    SQLPARSER_SELECTOR_KIND_RELATION) {
				if (patch->sql == NULL && patch->name != NULL) {
					if (patch->source_selector != NULL ||
					    patch->literal != NULL || patch->bind != NULL ||
					    patch->bool_operator != 0) {
						sqlparser_error_set_message(
							out_error,
							SQLPARSER_STATUS_INVALID_ARGUMENT,
							"semantic relation replacement cannot combine another value source");
						return SQLPARSER_STATUS_INVALID_ARGUMENT;
					}
					sqlparser_surface_source_edits_release(
						surface_edits);
					*in_out_surface_complete = 0;
					handle->surface_source_complete = 0;
					status =
						sqlparser_statement_set_relation_name_in_place(
							handle,
							replace_selector.statement_index,
							replace_selector.item_index,
							patch->default_sql,
							patch->name,
							patch->index,
							out_error);
					if (status != SQLPARSER_STATUS_OK) {
						return status;
					}
					continue;
				}
				if (patch->sql == NULL) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_INVALID_ARGUMENT,
						"relation replacement requires sql or a semantic relation name");
					return SQLPARSER_STATUS_INVALID_ARGUMENT;
				}
				status = sqlparser_patch_set_relation_sql(
					handle,
					&replace_selector,
					patch->sql,
					surface_edits,
					in_out_surface_complete,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				continue;
			}
		}
		if (*in_out_surface_complete &&
		    patch->source_selector != NULL) {
			if (surface_edits->count > 0U) {
				status = sqlparser_patch_materialize_surface_edits(
					handle,
					surface_edits,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
			}
			handle->surface_source_complete = 1;
		}
		if (*in_out_surface_complete) {
			prior_surface_count = surface_edits->count;
			status = sqlparser_patch_plan_surface_edit(
				handle,
				patch,
				planned_selector,
				surface_edits,
				NULL, NULL, NULL, NULL, NULL, 0, 0, NULL, NULL, NULL,
				&surface_supported,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			structural_insert_surface = 0;
			if (!surface_supported && prior_surface_count > 0U) {
				if (planned_selector != NULL) {
					structural_insert_surface =
						planned_selector->kind ==
							SQLPARSER_SELECTOR_KIND_MERGE_INSERT_COLUMN ||
						planned_selector->kind ==
							SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL;
				} else if (
					patch->op == SQLPARSER_PATCH_INSERT_COLUMN ||
					patch->op == SQLPARSER_PATCH_DELETE_COLUMN) {
					status = sqlparser_patch_parse_selector(
						patch->selector,
						&surface_selector,
						out_error);
					if (status != SQLPARSER_STATUS_OK) {
						return status;
					}
					structural_insert_surface =
						(patch->op ==
							 SQLPARSER_PATCH_INSERT_COLUMN &&
						 surface_selector.kind ==
							 SQLPARSER_SELECTOR_KIND_INSERT_COLUMNS) ||
						(surface_selector.kind ==
							SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS &&
						!sqlparser_dialect_state_has_multi_insert(
							handle->dialect,
							handle->dialect_state));
				}
			}
			if (!surface_supported && structural_insert_surface) {
				status = sqlparser_patch_materialize_surface_edits(
					handle,
					surface_edits,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				status = sqlparser_patch_plan_surface_edit(
					handle,
					patch,
					planned_selector,
					surface_edits,
					NULL, NULL, NULL, NULL, NULL, 0, 0, NULL, NULL, NULL,
					&surface_supported,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
			}
			if (!surface_supported) {
				sqlparser_surface_source_edits_release(
					surface_edits);
				*in_out_surface_complete = 0;
				handle->surface_source_complete = 0;
			}
		}
		if (*in_out_surface_complete && surface_supported &&
		    patch->op == SQLPARSER_PATCH_REPLACE &&
		      planned_selector != NULL &&
		      planned_selector->kind ==
			      SQLPARSER_SELECTOR_KIND_INSERT_CELL &&
		      sqlparser_dialect_is_oracle_or_dameng_compatible(handle->dialect) &&
		      sqlparser_dialect_state_has_multi_insert(
			      handle->dialect,
			      handle->dialect_state)) {
			status = sqlparser_patch_materialize_surface_edits(
				handle,
				surface_edits,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			continue;
		}
		if (multi_insert && !defer_multi_insert) {
			handle->patch_batch_flags &= ~SQLPARSER_PATCH_BATCH_ACTIVE;
		}
		if (defer_multi_insert && multi_sql_length > 0U) {
			multi_branch_size = sqlparser_patch_multi_insert_branch_size(handle, multi_branch_index);
		}
		switch (patch->op) {
			case SQLPARSER_PATCH_REPLACE:
				status = sqlparser_patch_replace(
					handle,
					patch,
					&replace_selector,
					out_error);
				break;
			case SQLPARSER_PATCH_INSERT_COLUMN:
				status = sqlparser_patch_insert_column(handle, patch, out_error);
				break;
			case SQLPARSER_PATCH_DELETE_COLUMN:
				status = sqlparser_patch_delete_column(handle, patch, out_error);
				break;
			case SQLPARSER_PATCH_DELETE_ROW:
				status = sqlparser_patch_delete_row(handle, patch, out_error);
				break;
			case SQLPARSER_PATCH_APPEND_CONDITION:
				status = sqlparser_patch_append_condition(handle, patch, out_error);
				break;
			case SQLPARSER_PATCH_INSERT_ASSIGNMENT:
				status = sqlparser_patch_insert_assignment(handle, patch, out_error);
				break;
			case SQLPARSER_PATCH_DELETE_ASSIGNMENT:
				status = sqlparser_patch_delete_assignment(handle, patch, out_error);
				break;
			case SQLPARSER_PATCH_REPLACE_ASSIGNMENT:
				status = sqlparser_patch_replace_assignment(handle, patch, out_error);
				break;
			default:
				status = SQLPARSER_STATUS_UNSUPPORTED;
				sqlparser_error_set_message(out_error, status, "patch operation is not supported");
				break;
		}
		handle->patch_batch_flags |= batch_active;
		if (patch->source_selector != NULL) {
			handle->surface_source_complete = 0;
		}
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (defer_multi_insert &&
		    (handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY) != 0U) {
			if (multi_sql_length == 0U) {
				char *sizing_sql;

				sizing_sql = NULL;
				status = sqlparser_deparse(handle, &sizing_sql, out_error);
				if (status != SQLPARSER_STATUS_OK) {
					return status;
				}
				multi_sql_length = strlen(sizing_sql);
				sqlparser_string_free(sizing_sql);
			} else {
				size_t next_size;

				next_size = sqlparser_patch_multi_insert_branch_size(handle, multi_branch_index);
				if (multi_branch_size > multi_sql_length ||
				    next_size > SIZE_MAX - (multi_sql_length - multi_branch_size)) {
					sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "multi-insert patch SQL is too large");
					return SQLPARSER_STATUS_RESOURCE_LIMIT;
				}
				multi_sql_length = multi_sql_length - multi_branch_size + next_size;
			}
			if (multi_sql_length > handle->limits.max_sql_bytes || multi_sql_length > handle->limits.max_output_bytes) {
				sqlparser_error_set_message(out_error, SQLPARSER_STATUS_RESOURCE_LIMIT, "multi-insert patch SQL exceeds configured byte limit");
				return SQLPARSER_STATUS_RESOURCE_LIMIT;
			}
		}
		if (patch->op == SQLPARSER_PATCH_REPLACE_ASSIGNMENT &&
		    sqlparser_dialect_is_mysql_compatible(handle->dialect)) {
			sqlparser_selector_t assignment_selector;

			status = sqlparser_patch_parse_selector(
				patch->selector,
				&assignment_selector,
				out_error);
			if (status != SQLPARSER_STATUS_OK) {
				return status;
			}
			if (assignment_selector.kind ==
				    SQLPARSER_SELECTOR_KIND_ASSIGNMENT &&
			    sqlparser_mysql_statement_update_join_reversed(
				    handle->dialect_state,
				    assignment_selector.statement_index)) {
				sqlparser_surface_source_edits_release(
					surface_edits);
				*in_out_surface_complete = 0;
			}
		}
	}
	if (surface_edits_pending) {
		status = sqlparser_patch_materialize_surface_edits(handle, surface_edits, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		*in_out_surface_complete = 1;
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_validate_insert_column_shapes(
	sqlparser_handle_t *handle,
	const sqlparser_patch_list_t *patches,
	sqlparser_error_t *out_error)
{
	unsigned char *validated;
	const sqlparser_dialect_multi_insert_t *multi_insert;
	size_t patch_index;
	sqlparser_status_t status;

	validated = NULL;
	multi_insert = NULL;
	status = SQLPARSER_STATUS_OK;
	for (patch_index = 0U; patch_index < patches->count; patch_index++) {
		const sqlparser_patch_t *patch;
		PgQuery__InsertStmt *stmt;
		sqlparser_selector_t selector;
		int name_only;

		patch = &patches->items[patch_index];
		if (patch->op != SQLPARSER_PATCH_INSERT_COLUMN) {
			continue;
		}
		name_only = sqlparser_patch_is_name_only_insert_column(patch);
		status = sqlparser_patch_parse_selector(
			patch->selector, &selector, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			goto done;
		}
		if (selector.kind ==
		    SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS) {
			const sqlparser_dialect_multi_insert_branch_t *branch;
			PgQuery__MergeWhenClause *clause;

			if (!sqlparser_dialect_state_has_multi_insert(
				    handle->dialect,
				    handle->dialect_state)) {
				clause = NULL;
				status = sqlparser_patch_merge_insert_clause(
					handle,
					&selector,
					NULL,
					&clause,
					out_error);
				if (status != SQLPARSER_STATUS_OK) {
					goto done;
				}
				if (clause->n_target_list > 0U &&
				    (clause->target_list == NULL ||
				     clause->n_values != clause->n_target_list ||
				     clause->values == NULL)) {
					sqlparser_error_set_message(
						out_error,
						SQLPARSER_STATUS_INVALID_ARGUMENT,
						"MERGE INSERT column count must match value count");
					status = SQLPARSER_STATUS_INVALID_ARGUMENT;
					goto done;
				}
				continue;
			}
			multi_insert = sqlparser_dialect_state_multi_insert(
				handle->dialect, handle->dialect_state);
			if (multi_insert == NULL) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INTERNAL_ERROR,
					"multi-insert branch state is invalid");
				status = SQLPARSER_STATUS_INTERNAL_ERROR;
				goto done;
			}
			if (!name_only) {
				continue;
			}
			if (selector.statement_index != 0U ||
			    selector.row_index != 0U) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"multi-insert branch selector is invalid");
				status = SQLPARSER_STATUS_INVALID_ARGUMENT;
				goto done;
			}
			if (selector.item_index >= multi_insert->branch_count) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"multi-insert branch index is out of range");
				status = SQLPARSER_STATUS_INVALID_ARGUMENT;
				goto done;
			}
			branch = &multi_insert->branches[selector.item_index];
			if (branch->column_count != branch->cell_count) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_INVALID_ARGUMENT,
					"multi-insert branch column count must match cell count");
				status = SQLPARSER_STATUS_INVALID_ARGUMENT;
				goto done;
			}
			continue;
		}
		if (!name_only) {
			continue;
		}
		if (selector.kind != SQLPARSER_SELECTOR_KIND_INSERT_COLUMNS) {
			continue;
		}
		if (selector.statement_index >= handle->statement_count) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"insert column statement index is out of range");
			status = SQLPARSER_STATUS_INVALID_ARGUMENT;
			goto done;
		}
		status = sqlparser_get_insert_stmt(
			handle, selector.statement_index, &stmt, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			goto done;
		}
		if (sqlparser_insert_source_from_stmt(stmt) !=
		    SQLPARSER_INSERT_SOURCE_VALUES) {
			continue;
		}
		if (validated == NULL) {
			validated = (unsigned char *)calloc(
				handle->statement_count, sizeof(*validated));
			if (validated == NULL) {
				sqlparser_error_set_message(
					out_error,
					SQLPARSER_STATUS_NO_MEMORY,
					"out of memory");
				status = SQLPARSER_STATUS_NO_MEMORY;
				goto done;
			}
		}
		if (validated[selector.statement_index]) {
			continue;
		}
		if (!sqlparser_patch_insert_values_shape(stmt)) {
			sqlparser_error_set_message(
				out_error,
				SQLPARSER_STATUS_INVALID_ARGUMENT,
				"insert column count must match every VALUES row");
			status = SQLPARSER_STATUS_INVALID_ARGUMENT;
			goto done;
		}
		validated[selector.statement_index] = 1U;
	}
done:
	free(validated);
	return status;
}

static sqlparser_status_t sqlparser_patch_handle_has_rhs_expressions(
	const sqlparser_handle_t *handle,
	int *out_has_expressions,
	sqlparser_error_t *out_error)
{
	sqlparser_query_graph_view_t graph;
	size_t count;
	size_t statement_index;
	sqlparser_status_t status;

	if (handle == NULL || out_has_expressions == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"expression materialization check arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_has_expressions = 0;
	for (statement_index = 0U;
	     statement_index < handle->statement_count;
	     statement_index++) {
		status = sqlparser_statement_query_graph(
			handle, statement_index, &graph, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		status = sqlparser_query_graph_expression_count(
			&graph, &count, out_error);
		if (status != SQLPARSER_STATUS_OK) {
			return status;
		}
		if (count > 0U) {
			*out_has_expressions = 1;
			break;
		}
	}
	return SQLPARSER_STATUS_OK;
}

static sqlparser_status_t sqlparser_patch_batch_may_introduce_rhs_expression(
	const sqlparser_patch_list_t *patches,
	int *out_may_introduce,
	sqlparser_error_t *out_error)
{
	size_t index;

	if (patches == NULL || out_may_introduce == NULL) {
		sqlparser_error_set_message(
			out_error,
			SQLPARSER_STATUS_INVALID_ARGUMENT,
			"expression patch batch check arguments are invalid");
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	*out_may_introduce = 0;
	for (index = 0U; index < patches->count; index++) {
		const sqlparser_patch_t *patch;
		sqlparser_selector_t selector;
		sqlparser_status_t status;

		patch = &patches->items[index];
		if (patch->op == SQLPARSER_PATCH_APPEND_CONDITION) {
			*out_may_introduce = 1;
			return SQLPARSER_STATUS_OK;
		}
		if (patch->op != SQLPARSER_PATCH_REPLACE) {
			continue;
		}
		status = sqlparser_patch_parse_selector(
			patch->selector, &selector, NULL);
		if (status != SQLPARSER_STATUS_OK) {
			/* Eligibility only: report errors in sequential application order. */
			*out_may_introduce = 1;
			return SQLPARSER_STATUS_OK;
		}
		switch (selector.kind) {
			case SQLPARSER_SELECTOR_KIND_VALUE:
			case SQLPARSER_SELECTOR_KIND_WHERE_LITERAL:
			case SQLPARSER_SELECTOR_KIND_WHERE:
			case SQLPARSER_SELECTOR_KIND_CLAUSE:
				*out_may_introduce = 1;
				return SQLPARSER_STATUS_OK;
			default:
				break;
		}
	}
	return SQLPARSER_STATUS_OK;
}

/* This is a certificate for one very small native grammar, not a replacement
 * SQL parser. Every mismatch silently takes the existing full-reparse path.
 * Matching the entire source is essential: an AConst alone does not reveal
 * parentheses, concatenated tokens, rewritten identifiers or statement tails. */
static int sqlparser_patch_certified_gap(const char *sql, size_t length, size_t *pos)
{
    size_t p = *pos;
    for (;;) {
        while (p < length && (sql[p] == ' ' || sql[p] == '\t' ||
               sql[p] == '\r' || sql[p] == '\n' || sql[p] == '\f' || sql[p] == '\v')) p++;
        if (p + 1U < length && sql[p] == '/' && sql[p + 1U] == '*') {
            p += 2U;
            if (p < length && (sql[p] == '!' || sql[p] == '+')) return 0;
            while (p + 1U < length && !(sql[p] == '*' && sql[p + 1U] == '/')) {
                if ((unsigned char)sql[p] >= 0x7fU ||
                    (sql[p] == '/' && sql[p + 1U] == '*')) return 0;
                p++;
            }
            if (p + 1U >= length) return 0;
            p += 2U;
        } else if (p + 2U < length && sql[p] == '-' && sql[p + 1U] == '-' &&
                   (unsigned char)sql[p + 2U] <= 0x20U) {
            p += 2U;
            while (p < length && sql[p] != '\n' && sql[p] != '\r') {
                if ((unsigned char)sql[p] >= 0x7fU) return 0;
                p++;
            }
        } else break;
    }
    *pos = p;
    return 1;
}

static int sqlparser_patch_certified_identifier_char(unsigned char c, int first)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
        (!first && c >= '0' && c <= '9');
}

static int sqlparser_patch_certified_word(const char *sql, size_t length,
    size_t *pos, const char *word)
{
    size_t p = *pos, i = 0U;
    if (word == NULL || !sqlparser_patch_certified_gap(sql, length, &p) ||
        p == length || !sqlparser_patch_certified_identifier_char((unsigned char)sql[p], 1)) return 0;
    while (p < length && sqlparser_patch_certified_identifier_char((unsigned char)sql[p], 0)) {
        unsigned char c = (unsigned char)sql[p++];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (word[i] == '\0' || c != (unsigned char)word[i++]) return 0;
    }
    if (word[i] != '\0') return 0;
    *pos = p;
    return 1;
}

static int sqlparser_patch_certified_punctuation(const char *sql, size_t length,
    size_t *pos, char punctuation)
{
    if (!sqlparser_patch_certified_gap(sql, length, pos) ||
        *pos == length || sql[*pos] != punctuation) return 0;
    (*pos)++;
    return 1;
}

static int sqlparser_patch_certified_values_defaults(const PgQuery__SelectStmt *s)
{
    /* Native values_clause uses makeNode(SelectStmt): enum zero values are
     * serialized as SETOP_NONE and LIMIT_OPTION_DEFAULT, not protobuf UNDEFINED. */
    return s->n_distinct_clause == 0U && s->distinct_clause == NULL &&
        s->into_clause == NULL && s->n_target_list == 0U && s->target_list == NULL &&
        s->n_from_clause == 0U && s->from_clause == NULL && s->where_clause == NULL &&
        s->start_with_clause == NULL && s->connect_by_clause == NULL &&
        !s->connect_by_no_cycle && !s->connect_by_first &&
        s->n_group_clause == 0U && s->group_clause == NULL && !s->group_distinct &&
        s->having_clause == NULL && s->n_window_clause == 0U && s->window_clause == NULL &&
        s->n_sort_clause == 0U && s->sort_clause == NULL && s->limit_offset == NULL &&
        s->limit_count == NULL && s->limit_option == PG_QUERY__LIMIT_OPTION__LIMIT_OPTION_DEFAULT &&
        s->n_locking_clause == 0U && s->locking_clause == NULL && s->with_clause == NULL &&
        s->op == PG_QUERY__SET_OPERATION__SETOP_NONE && !s->all && s->larg == NULL && s->rarg == NULL &&
        s->limit_clause_style == PG_QUERY__LIMIT_CLAUSE_STYLE__LIMIT_CLAUSE_STYLE_DEFAULT;
}

/* Only source/AST facts are established here. The read-only planner cannot
 * change them, so both success and failure remain valid until it finishes.
 * Keep dynamic dialect/identifier bookkeeping in the final commit check. */
static int sqlparser_patch_certify_insert_source(const sqlparser_handle_t *handle,
    size_t *out_string_count)
{
    const PgQuery__RawStmt *raw;
    const PgQuery__InsertStmt *insert;
    const PgQuery__SelectStmt *values;
    const PgQuery__RangeVar *relation;
    const char *sql = handle->sql;
    size_t length = handle->sql_len, pos = 0U, row, column, strings = 0U;

    *out_string_count = 0U;

    if (!sqlparser_dialect_supports_plain_scalar_insert(handle) ||
        sql == NULL || handle->parser_sql == NULL || length != handle->parser_sql_len ||
        length > INT32_MAX || handle->statement_count != 1U || handle->ast == NULL || handle->ast->n_stmts != 1U ||
        handle->ast->stmts == NULL || (raw = handle->ast->stmts[0]) == NULL ||
        raw->stmt_location != 0 || raw->stmt_len < 0 || raw->stmt == NULL ||
        raw->stmt->node_case != PG_QUERY__NODE__NODE_INSERT_STMT ||
        (insert = raw->stmt->insert_stmt) == NULL ||
        !sqlparser_patch_simple_insert_values_shape(insert) || insert->n_returning_list != 0U ||
        insert->returning_list != NULL || (relation = insert->relation) == NULL ||
        relation->alias != NULL || !relation->inh || relation->relpersistence == NULL ||
        strcmp(relation->relpersistence, "p") != 0 || relation->catalogname == NULL ||
        relation->catalogname[0] != '\0' || relation->schemaname == NULL || relation->schemaname[0] != '\0') return 0;
    if (memcmp(sql, handle->parser_sql, length + 1U) != 0) return 0;
    values = insert->select_stmt->select_stmt;
    if (!sqlparser_patch_certified_values_defaults(values) ||
        !sqlparser_patch_certified_word(sql, length, &pos, "insert") ||
        !sqlparser_patch_certified_word(sql, length, &pos, "into") ||
        !sqlparser_patch_certified_gap(sql, length, &pos) || relation->location != (int32_t)pos ||
        !sqlparser_patch_certified_word(sql, length, &pos, relation->relname) ||
        !sqlparser_patch_certified_punctuation(sql, length, &pos, '(')) return 0;
    for (column = 0U; column < insert->n_cols; column++) {
        const PgQuery__ResTarget *target = insert->cols[column]->res_target;
        if (target->n_indirection != 0U || target->indirection != NULL || target->val != NULL ||
            !sqlparser_patch_certified_gap(sql, length, &pos) || target->location != (int32_t)pos ||
            !sqlparser_patch_certified_word(sql, length, &pos, target->name) ||
            !sqlparser_patch_certified_punctuation(sql, length, &pos, column + 1U == insert->n_cols ? ')' : ',')) return 0;
    }
    if (!sqlparser_patch_certified_word(sql, length, &pos, "values")) return 0;
    for (row = 0U; row < values->n_values_lists; row++) {
        const PgQuery__List *cells = values->values_lists[row]->list;
        if (!sqlparser_patch_certified_punctuation(sql, length, &pos, '(')) return 0;
        for (column = 0U; column < cells->n_items; column++) {
            const PgQuery__Node *node = cells->items[column];
            const PgQuery__AConst *cell;
            if (!sqlparser_patch_certified_gap(sql, length, &pos) || pos >= length ||
                node == NULL || node->node_case != PG_QUERY__NODE__NODE_A_CONST ||
                (cell = node->a_const) == NULL || cell->isnull || cell->location != (int32_t)pos) return 0;
            if (cell->val_case == PG_QUERY__A__CONST__VAL_SVAL) {
                size_t content;
                if (cell->sval == NULL || cell->sval->location != 0 || cell->sval->sval == NULL || sql[pos++] != '\'') return 0;
                content = pos;
                while (pos < length && sql[pos] != '\'') {
                    unsigned char c = (unsigned char)sql[pos++];
                    if (c < 0x20U || c > 0x7eU || c == '\\') return 0;
                }
                if (pos == length || strlen(cell->sval->sval) != pos - content ||
                    memcmp(cell->sval->sval, sql + content, pos - content) != 0) return 0;
                pos++;
                strings++;
            } else if (cell->val_case == PG_QUERY__A__CONST__VAL_IVAL) {
                int64_t value = 0;
                if (cell->ival == NULL || sql[pos] < '0' || sql[pos] > '9') return 0;
                do {
                    value = value * 10 + (sql[pos++] - '0');
                    if (value > INT32_MAX) return 0;
                } while (pos < length && sql[pos] >= '0' && sql[pos] <= '9');
                if (value != cell->ival->ival) return 0;
            } else return 0;
            if (!sqlparser_patch_certified_punctuation(sql, length, &pos, column + 1U == cells->n_items ? ')' : ',')) return 0;
        }
        if (row + 1U < values->n_values_lists &&
            !sqlparser_patch_certified_punctuation(sql, length, &pos, ',')) return 0;
    }
    if (!sqlparser_patch_certified_gap(sql, length, &pos)) return 0;
    if (pos < length && sql[pos] == ';') {
        if (raw->stmt_len != (int32_t)pos) return 0;
        pos++;
        if (!sqlparser_patch_certified_gap(sql, length, &pos)) return 0;
    } else if (raw->stmt_len != 0) return 0;
    if (pos != length) return 0;
    *out_string_count = strings;
    return 1;
}

/* The source certificate and direct span planner prove edit membership without
 * another all-cell walk. Check current bookkeeping and every ordered edit's
 * replacement/arithmetic before the first mutation. Source/AST stay immutable
 * throughout planning, including when a replacement later requires reparse. */
static int sqlparser_patch_certify_insert_edits(const sqlparser_handle_t *handle,
    const sqlparser_surface_source_edits_t *edits, size_t string_count,
    int all_raw_plain, uint32_t raw_length)
{
    size_t index, source_end = 0U;
    int64_t delta = 0;

    if (handle->failed || handle->control != NULL || handle->patch_batch_flags != 0U ||
        handle->surface_source_edits.count != 0U || handle->surface_source_edits.items != NULL ||
        handle->identifier_mutation_count != 0U || handle->identifier_mutations != NULL ||
        handle->identifier_mutation_capacity != 0U || handle->identifier_spelling_count != 0U ||
        handle->identifier_spellings != NULL || handle->identifier_spelling_capacity != 0U ||
        handle->identifier_spelling_status != SQLPARSER_STATUS_OK ||
        edits->count == 0U || edits->items == NULL ||
        !sqlparser_dialect_state_is_plain_insert_strings(handle, string_count)) return 0;
    for (index = 0U; index < edits->count; index++) {
        const sqlparser_surface_source_edit_t *edit = &edits->items[index];
        if (edit->source_start < source_end || edit->source_end <= edit->source_start ||
            edit->source_end > handle->sql_len ||
            (int64_t)edit->source_start + delta < 0 ||
            (int64_t)edit->source_start + delta > INT32_MAX ||
            edit->replacement == NULL || edit->replacement_length < 2U ||
            edit->replacement_length > INT32_MAX ||
            (!all_raw_plain &&
             (!sqlparser_patch_plain_ascii_string_sql(edit->replacement) ||
              strlen(edit->replacement) != edit->replacement_length))) return 0;
        delta += (int64_t)edit->replacement_length -
            (int64_t)(edit->source_end - edit->source_start);
        if ((int64_t)handle->sql_len + delta < 0 ||
            (int64_t)handle->sql_len + delta > INT32_MAX) return 0;
        source_end = edit->source_end;
    }
    /* Ordered nonoverlap and replacement_length >= 2 preserve monotone
     * shifted endpoints, so intervening unedited cells stay nonnegative.
     * The original source length plus each prefix delta bounds them above. */
    return raw_length == 0U ||
        ((int64_t)raw_length + delta > 0 && (int64_t)raw_length + delta <= INT32_MAX);
}

/* Certificate established exact, ordered cells/edits and all arithmetic before
 * entering this non-failing linear update. Retain native String wrappers and
 * their location=0; transfer the allocation base, never an interior pointer. */
static void sqlparser_patch_consume_certified_insert_strings(sqlparser_handle_t *handle,
    sqlparser_surface_source_edits_t *edits)
{
    PgQuery__RawStmt *raw = handle->ast->stmts[0];
    PgQuery__SelectStmt *values = raw->stmt->insert_stmt->select_stmt->select_stmt;
    size_t row, column, edit_index = 0U;
    int64_t delta = 0;
    for (row = 0U; row < values->n_values_lists; row++) {
        PgQuery__List *cells = values->values_lists[row]->list;
        for (column = 0U; column < cells->n_items; column++) {
            PgQuery__AConst *cell = cells->items[column]->a_const;
            size_t old_location = (size_t)cell->location;
            cell->location = (int32_t)((int64_t)old_location + delta);
            if (edit_index < edits->count && edits->items[edit_index].source_start == old_location) {
                sqlparser_surface_source_edit_t *edit = &edits->items[edit_index++];
                size_t content_length = edit->replacement_length - 2U;
                memmove(edit->replacement, edit->replacement + 1U, content_length);
                edit->replacement[content_length] = '\0';
                if (cell->sval->sval != protobuf_c_empty_string) free(cell->sval->sval);
                cell->sval->sval = edit->replacement;
                edit->replacement = NULL;
                delta += (int64_t)edit->replacement_length - (int64_t)(edit->source_end - edit->source_start);
            }
        }
    }
    if (raw->stmt_len > 0) raw->stmt_len = (int32_t)((int64_t)raw->stmt_len + delta);
}

/* Identity-source INSERT trees need no second SQL parse when only ordinary
 * string payloads change. Walk real protobuf children (including mixed and
 * nested expressions), never assume every VALUES cell is an AConst. */
typedef struct {
    const sqlparser_handle_t *handle;
    sqlparser_surface_source_edits_t *edits;
    const int64_t *deltas;
    size_t strings, matched;
    size_t lookup_location, lookup_index;
    int mutate, lookup_valid;
} sqlparser_patch_mixed_strings_t;

static size_t sqlparser_patch_edit_before(const sqlparser_surface_source_edits_t *edits,
    size_t location)
{
    size_t lo = 0U, hi = edits->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2U;
        if (edits->items[mid].source_end <= location) lo = mid + 1U;
        else hi = mid;
    }
    return lo;
}

/* VALUES cells are normally in source order. Advance through ordered edits
 * once, but retain binary lookup for out-of-order nested expression fields. */
static size_t sqlparser_patch_mixed_edit_before(sqlparser_patch_mixed_strings_t *ctx,
    size_t location)
{
    size_t index;
    if (ctx->edits->count == 0U || location < ctx->edits->items[0].source_end) return 0U;
    if (!ctx->lookup_valid || location < ctx->lookup_location) {
        index = sqlparser_patch_edit_before(ctx->edits, location);
    } else {
        index = ctx->lookup_index;
        while (index < ctx->edits->count && ctx->edits->items[index].source_end <= location) index++;
    }
    ctx->lookup_location = location;
    ctx->lookup_index = index;
    ctx->lookup_valid = 1;
    return index;
}

static int sqlparser_patch_mixed_location(int32_t *location,
    sqlparser_patch_mixed_strings_t *ctx)
{
    size_t n;
    if (*location < 0) return 1;
    if ((size_t)*location > ctx->handle->sql_len) return 0;
    if (ctx->edits == NULL) return 1;
    n = sqlparser_patch_mixed_edit_before(ctx, (size_t)*location);
    if (n < ctx->edits->count && (size_t)*location > ctx->edits->items[n].source_start) return 0;
    if (ctx->mutate) *location = (int32_t)((int64_t)*location + ctx->deltas[n]);
    return 1;
}

static int sqlparser_patch_mixed_string_tree(ProtobufCMessage *message,
    sqlparser_patch_mixed_strings_t *ctx, unsigned depth)
{
    const ProtobufCMessageDescriptor *descriptor;
    const ProtobufCFieldDescriptor *fields;
    unsigned count, index;
    uint8_t *base;
    if (message == NULL) return 1;
    if (depth > 256U || (descriptor = message->descriptor) == NULL) return 0;
    /* Parsed scalar VALUES nodes dominate bulk trees. Their generated schemas
     * have exactly these location slots; mixed expressions use the generic walk. */
    if (descriptor == &pg_query__node__descriptor) {
        PgQuery__Node *node = (PgQuery__Node *)message;
        if (node->node_case == PG_QUERY__NODE__NODE_A_CONST)
            return sqlparser_patch_mixed_string_tree((ProtobufCMessage *)node->a_const, ctx, depth + 1U);
        if (node->node_case == PG_QUERY__NODE__NODE_SQLVALUE_FUNCTION)
            return sqlparser_patch_mixed_string_tree((ProtobufCMessage *)node->sqlvalue_function, ctx, depth + 1U);
        if (node->node_case == PG_QUERY__NODE__NODE_LIST)
            return sqlparser_patch_mixed_string_tree((ProtobufCMessage *)node->list, ctx, depth + 1U);
    }
    if (descriptor == &pg_query__sqlvalue_function__descriptor)
        return sqlparser_patch_mixed_location(&((PgQuery__SQLValueFunction *)message)->location, ctx);
    if (descriptor == &pg_query__list__descriptor) {
        PgQuery__List *list = (PgQuery__List *)message;
        size_t n;
        if (list->n_items != 0U && list->items == NULL) return 0;
        for (n = 0U; n < list->n_items; n++)
            if (!sqlparser_patch_mixed_string_tree((ProtobufCMessage *)list->items[n], ctx, depth + 1U)) return 0;
        return 1;
    }
    if (descriptor == &pg_query__a__const__descriptor) {
        PgQuery__AConst *cell = (PgQuery__AConst *)message;
        if (!cell->isnull && cell->val_case == PG_QUERY__A__CONST__VAL_SVAL) {
            size_t n;
            if (cell->sval == NULL || cell->sval->sval == NULL) return 0;
            ctx->strings++;
            if (ctx->edits != NULL && cell->location >= 0 &&
                (n = sqlparser_patch_mixed_edit_before(ctx, (size_t)cell->location)) < ctx->edits->count &&
                ctx->edits->items[n].source_start == (size_t)cell->location) {
                sqlparser_surface_source_edit_t *edit = &ctx->edits->items[n];
                size_t length = strlen(cell->sval->sval);
                if (!ctx->mutate && (edit->source_end - edit->source_start != length + 2U ||
                    ctx->handle->sql[edit->source_start] != '\'' ||
                    ctx->handle->sql[edit->source_end - 1U] != '\'' ||
                    memcmp(ctx->handle->sql + edit->source_start + 1U, cell->sval->sval, length) != 0)) return 0;
                ctx->matched++;
                if (ctx->mutate) {
                    length = edit->replacement_length - 2U;
                    memmove(edit->replacement, edit->replacement + 1U, length);
                    edit->replacement[length] = '\0';
                    if (cell->sval->sval != protobuf_c_empty_string) free(cell->sval->sval);
                    cell->sval->sval = edit->replacement;
                    edit->replacement = NULL;
                }
            }
        }
        if (cell->val_case == PG_QUERY__A__CONST__VAL_SVAL && cell->sval != NULL &&
            !sqlparser_patch_mixed_location(&cell->sval->location, ctx)) return 0;
        return sqlparser_patch_mixed_location(&cell->location, ctx);
    }
    fields = descriptor->fields;
    count = descriptor->n_fields;
    if (descriptor == &pg_query__node__descriptor) {
        fields = protobuf_c_message_descriptor_get_field(descriptor, ((PgQuery__Node *)message)->node_case);
        count = fields != NULL ? 1U : 0U;
    }
    base = (uint8_t *)message;
    for (index = 0U; index < count; index++) {
        const ProtobufCFieldDescriptor *field = &fields[index];
        if ((field->flags & PROTOBUF_C_FIELD_FLAG_ONEOF) != 0U &&
            *(const int *)(base + field->quantifier_offset) != (int)field->id) continue;
        if (field->type == PROTOBUF_C_TYPE_INT32 && field->label != PROTOBUF_C_LABEL_REPEATED &&
            strcmp(field->name, "location") == 0) {
            if (!sqlparser_patch_mixed_location((int32_t *)(base + field->offset), ctx)) return 0;
        } else if (field->type == PROTOBUF_C_TYPE_MESSAGE) {
            if (field->label == PROTOBUF_C_LABEL_REPEATED) {
                size_t n = *(const size_t *)(base + field->quantifier_offset), j;
                ProtobufCMessage **items = *(ProtobufCMessage ***)(base + field->offset);
                if (n != 0U && items == NULL) return 0;
                for (j = 0U; j < n; j++)
                    if (!sqlparser_patch_mixed_string_tree(items[j], ctx, depth + 1U)) return 0;
            } else if (!sqlparser_patch_mixed_string_tree(*(ProtobufCMessage **)(base + field->offset), ctx, depth + 1U)) return 0;
        }
    }
    return 1;
}

static int sqlparser_patch_certify_mixed_insert_source(const sqlparser_handle_t *handle,
    size_t *out_string_count)
{
    PgQuery__RawStmt *raw;
    if (handle->sql == NULL || handle->parser_sql == NULL || handle->sql_len > INT32_MAX ||
        handle->sql_len != handle->parser_sql_len || handle->statement_count != 1U ||
        handle->ast == NULL || handle->ast->n_stmts != 1U || handle->ast->stmts == NULL ||
        (raw = handle->ast->stmts[0]) == NULL || raw->stmt_location != 0 || raw->stmt_len < 0 ||
        raw->stmt == NULL || raw->stmt->node_case != PG_QUERY__NODE__NODE_INSERT_STMT ||
        raw->stmt->insert_stmt == NULL || !sqlparser_patch_simple_insert_values_shape(raw->stmt->insert_stmt) ||
        memcmp(handle->sql, handle->parser_sql, handle->sql_len + 1U) != 0) return 0;
    *out_string_count = 0U;
    return 1;
}

/* Plan string-only INSERT edits against the current AST. Proved literal
 * replacements update owned source and AST directly; other cases retain the
 * destructive reparse fallback after an independently owned SQL exists. */
static sqlparser_status_t sqlparser_patch_try_readonly_insert_strings(
	sqlparser_handle_t *handle,
	const sqlparser_patch_list_t *patches,
	int *out_handled,
	sqlparser_error_t *out_error)
{
	sqlparser_surface_source_edits_t edits = {0};
	sqlparser_view_expression_source_cache_t cache = {0};
	sqlparser_handle_t source_view;
	char *sql = NULL;
	size_t index, sql_length, source_string_count = 0U;
	sqlparser_status_t status = SQLPARSER_STATUS_OK;
	int certified, mixed_certified = 0, source_certified = -1, all_raw_plain = 1;
	int64_t *mixed_deltas = NULL;
	sqlparser_patch_mixed_strings_t mixed_ctx = {0};

	*out_handled = 0;
	if (patches->count < 2U || !sqlparser_dialect_supports_plain_scalar_insert(handle) ||
	    !handle->dialect_ops->plain_scalar_native_validation ||
	    (handle->generation != 0UL && !handle->surface_source_complete) || handle->control != NULL || handle->ast == NULL ||
	    handle->patch_batch_flags != 0U || handle->surface_source_edits.count != 0U ||
	    handle->surface_source_edits.items != NULL) {
		return SQLPARSER_STATUS_OK;
	}
	/* This pass only decides eligibility, never reports an error out of order.
	 * Retain the recognizer's proof only if every input is a plain raw string.
	 * Rendering copies those bytes verbatim and records the owned strlen;
	 * deduplication retains or replaces that allocation and length together. */
	for (index = 0U; index < patches->count; index++) {
		const sqlparser_patch_t *patch = &patches->items[index];
		int raw_plain = 0;
		if (patch->op != SQLPARSER_PATCH_REPLACE || patch->name != NULL ||
		    patch->default_sql != NULL || patch->source_selector != NULL ||
		    patch->bind != NULL || patch->bool_operator != 0 ||
		    (patch->literal != NULL ?
			patch->literal->kind != SQLPARSER_LITERAL_KIND_STRING || patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO || patch->sql != NULL :
			patch->sql == NULL || patch->sql[0] != '\'' ||
			(!(raw_plain = sqlparser_patch_plain_ascii_string_sql(patch->sql)) &&
			 !sqlparser_patch_portable_literal_sql(handle, patch->sql)))) {
			return SQLPARSER_STATUS_OK;
		}
		if (patch->literal != NULL || !raw_plain) all_raw_plain = 0;
	}
	sql_length = handle->sql_len;
	for (index = 0U; index < patches->count; index++) {
		const sqlparser_patch_t *patch = &patches->items[index];
		sqlparser_selector_t selector;
		PgQuery__Node *node = NULL;
		ProtobufCMessage *parent = NULL;
		int supported = 0, preserves = 2;
		if (sqlparser_patch_parse_insert_cell_selector(patch->selector, &selector)) {
			sqlparser_error_clear(out_error);
		} else {
			status = sqlparser_patch_parse_selector(patch->selector, &selector, out_error);
			if (status != SQLPARSER_STATUS_OK) goto done;
			if (selector.kind != SQLPARSER_SELECTOR_KIND_INSERT_CELL) goto done;
		}
		status = sqlparser_patch_native_string_target(
			handle, patch, &selector, 1, &supported, &node, &parent, out_error);
		if (status != SQLPARSER_STATUS_OK || !supported) goto done;
        /* Do not scan the whole source until an INSERT string target actually
         * resolves. This allocation-free eligibility check reports no errors.
         * Its negative result is final too: planning changes neither source
         * nor AST, so a miss must not trigger another full certification. */
        if (source_certified < 0) {
            source_certified = sqlparser_patch_certify_insert_source(handle, &source_string_count);
            /* Preserve the existing broader MySQL AST fallback without
             * extending arbitrary mixed-expression admission to new modes. */
            if (!source_certified && handle->dialect == SQLPARSER_DIALECT_MYSQL)
                mixed_certified = sqlparser_patch_certify_mixed_insert_source(handle, &source_string_count);
        }
		supported = 0;
		status = sqlparser_patch_plan_surface_edit(handle, patch, &selector,
			&edits, &cache, NULL, node, parent, &sql_length, all_raw_plain, source_certified ? 1 : mixed_certified ? 2 : 0, NULL, NULL, &preserves, &supported, out_error);
		if (status != SQLPARSER_STATUS_OK || !supported || preserves != 2) goto done;
	}
	/* Certification is allocation-free and cannot change validation/error order.
	 * Every caller-dependent read has finished; terminal cleanup is now safe. */
    if (mixed_certified) {
        mixed_ctx.handle = handle;
        mixed_ctx.edits = &edits;
        mixed_certified = sqlparser_patch_mixed_string_tree(&handle->ast->base, &mixed_ctx, 0U) &&
            mixed_ctx.matched == edits.count;
        source_string_count = mixed_ctx.strings;
    }
    certified = (source_certified || mixed_certified) && sqlparser_patch_certify_insert_edits(
        handle, &edits, source_string_count, all_raw_plain,
        (uint32_t)handle->ast->stmts[0]->stmt_len);
    if (certified && mixed_certified) {
        mixed_deltas = (int64_t *)malloc((edits.count + 1U) * sizeof(*mixed_deltas));
        if (mixed_deltas == NULL) {
            status = SQLPARSER_STATUS_NO_MEMORY;
            sqlparser_error_set_message(out_error, status, "out of memory");
            goto done;
        }
        mixed_deltas[0] = 0;
        for (index = 0U; index < edits.count; index++)
            mixed_deltas[index + 1U] = mixed_deltas[index] + (int64_t)edits.items[index].replacement_length -
                (int64_t)(edits.items[index].source_end - edits.items[index].source_start);
    }
	if (certified) {
		sqlparser_handle_invalidate_derived(handle);
		sqlparser_identifier_origin_map_destroy(handle->identifier_origins);
		handle->identifier_origins = NULL;
		free(handle->parse_tree.data);
		handle->parse_tree.data = NULL;
		handle->parse_tree.len = 0U;
	}
	/* The surface-complete restore path is read-only; this shallow view never
	 * owns the original's pointers and must never be destroyed as a handle. */
	memset(&source_view, 0, sizeof(source_view));
	source_view.sql = handle->sql;
	source_view.sql_len = handle->sql_len;
	source_view.limits = handle->limits;
	source_view.surface_source_complete = 1;
	source_view.surface_source_edits = edits;
	status = sqlparser_restore_source_envelope(&source_view, &sql, out_error);
	if (status != SQLPARSER_STATUS_OK) goto done;
	if (certified && mixed_certified) {
        mixed_ctx.mutate = 1;
        mixed_ctx.lookup_valid = 0;
        mixed_ctx.deltas = mixed_deltas;
        (void)sqlparser_patch_mixed_string_tree(&handle->ast->base, &mixed_ctx, 0U);
        if (handle->ast->stmts[0]->stmt_len > 0)
            handle->ast->stmts[0]->stmt_len += (int32_t)mixed_deltas[edits.count];
    } else if (certified) sqlparser_patch_consume_certified_insert_strings(handle, &edits);
	/* No planned edit borrows graph/AST storage; it is now safe to release. */
	sqlparser_surface_source_edits_release(&edits);
	status = certified ?
		sqlparser_handle_commit_certified_insert_strings(handle, &sql, out_error) :
		sqlparser_handle_reparse_destructive(handle, &sql, out_error);
	if (status != SQLPARSER_STATUS_OK) goto done;
	*out_handled = 1;
done:
	if (status != SQLPARSER_STATUS_OK) *out_handled = 1;
	sqlparser_surface_source_edits_release(&edits);
	free(sql);
	free(mixed_deltas);
	return status;
}

/* Resolve only the proved native shape. Synthetic wrappers are stack-local
 * adapters for the existing planner, never retained or used as a handle AST. */
static sqlparser_status_t sqlparser_patch_try_wire_insert_strings(
    sqlparser_handle_t *handle, const sqlparser_patch_list_t *patches,
    int *out_handled, sqlparser_error_t *out_error)
{
    const sqlparser_wire_insert_t *insert = sqlparser_query_graph_wire_insert(handle);
    sqlparser_surface_source_edits_t edits = {0};
    sqlparser_view_expression_source_cache_t cache = {0};
    sqlparser_handle_t source_view;
    PgQueryProtobuf packed = {0};
    sqlparser_status_t status = SQLPARSER_STATUS_OK;
    char *sql = NULL;
    size_t index, sql_length;
    int all_raw_plain = 1;
    *out_handled = 0;
    if (insert == NULL || handle->ast != NULL || patches->count < 2U ||
        handle->patch_batch_flags != 0U || handle->control != NULL ||
        handle->surface_source_edits.count != 0U || handle->surface_source_edits.items != NULL)
        return SQLPARSER_STATUS_OK;
    /* Eligibility never emits an error; generic validation retains its order
     * if any caller-dependent form is outside this small batch language. */
    for (index = 0U; index < patches->count; index++) {
        const sqlparser_patch_t *patch = &patches->items[index];
        int raw_plain = 0;
        if (patch->op != SQLPARSER_PATCH_REPLACE || patch->name != NULL ||
            patch->default_sql != NULL || patch->source_selector != NULL ||
            patch->bind != NULL || patch->bool_operator != 0 ||
            (patch->literal != NULL ?
                patch->literal->kind != SQLPARSER_LITERAL_KIND_STRING || patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO || patch->sql != NULL :
                patch->sql == NULL || !(raw_plain = sqlparser_patch_plain_ascii_string_sql(patch->sql))))
            return SQLPARSER_STATUS_OK;
        if (patch->literal != NULL || !raw_plain) all_raw_plain = 0;
    }
    sql_length = handle->sql_len;
    for (index = 0U; index < patches->count; index++) {
        const sqlparser_patch_t *patch = &patches->items[index];
        sqlparser_selector_t selector;
        sqlparser_wire_insert_cell_t cells[2];
        PgQuery__Node node = PG_QUERY__NODE__INIT;
        PgQuery__AConst constant = PG_QUERY__A__CONST__INIT;
        PgQuery__String string = PG_QUERY__STRING__INIT;
        int supported = 0, preserves = 2;
        /* Invalid selectors/bounds go through the original resolver, so this
         * optimization does not manufacture or reorder public diagnostics. */
        if (!sqlparser_patch_parse_insert_cell_selector(patch->selector, &selector) ||
            selector.statement_index != 0U || selector.row_index >= insert->row_count ||
            selector.column_index != 1U) goto done;
        if (!sqlparser_wire_insert_certified_row(insert, selector.row_index, cells)) goto done;
        string.sval = (char *)sqlparser_query_graph_wire_string(handle, selector.row_index);
        if (string.sval == NULL) goto done;
        constant.val_case = PG_QUERY__A__CONST__VAL_SVAL;
        constant.sval = &string;
        constant.location = cells[1].location;
        node.node_case = PG_QUERY__NODE__NODE_A_CONST;
        node.a_const = &constant;
        status = sqlparser_patch_plan_surface_edit(handle, patch, &selector,
            &edits, &cache, NULL, &node, NULL, &sql_length, all_raw_plain, 1, NULL, NULL,
            &preserves, &supported, out_error);
        if (status != SQLPARSER_STATUS_OK || !supported || preserves != 2) goto done;
    }
    if (!sqlparser_patch_certify_insert_edits(handle, &edits, insert->row_count,
            all_raw_plain, insert->raw_length)) goto done;
    memset(&source_view, 0, sizeof(source_view));
    source_view.sql = handle->sql;
    source_view.sql_len = handle->sql_len;
    source_view.limits = handle->limits;
    source_view.surface_source_complete = 1;
    source_view.surface_source_edits = edits;
    status = sqlparser_restore_source_envelope(&source_view, &sql, out_error);
    if (status != SQLPARSER_STATUS_OK) goto done;
    /* The owned edits are unchanged since certify_insert_edits; envelope
     * restoration only read them while producing independently owned SQL. */
    status = sqlparser_wire_insert_pack_proven_edits(insert, &edits, &packed);
    if (status == SQLPARSER_STATUS_UNSUPPORTED) { status = SQLPARSER_STATUS_OK; goto done; }
    if (status != SQLPARSER_STATUS_OK) {
        sqlparser_error_set_message(out_error, status,
            status == SQLPARSER_STATUS_NO_MEMORY ? "out of memory" :
            "failed to repack parse tree protobuf");
        goto done;
    }
    /* All caller reads are complete and both results own their bytes. */
    sqlparser_surface_source_edits_release(&edits);
    status = sqlparser_handle_commit_certified_insert_wire(handle, &sql, &packed, out_error);
    if (status == SQLPARSER_STATUS_OK) *out_handled = 1;
done:
    if (status != SQLPARSER_STATUS_OK) *out_handled = 1;
    sqlparser_surface_source_edits_release(&edits);
    free(sql);
    free(packed.data);
    return status;
}

static sqlparser_status_t sqlparser_patch_try_wire_scalar_insert_strings(
    sqlparser_handle_t *handle, const sqlparser_patch_list_t *patches,
    int *out_handled, sqlparser_error_t *out_error)
{
    const sqlparser_wire_scalar_insert_t *insert = sqlparser_query_graph_wire_scalar_insert(handle);
    sqlparser_surface_source_edits_t edits = {0};
    sqlparser_view_expression_source_cache_t cache = {0};
    sqlparser_handle_t source_view;
    PgQueryProtobuf packed = {0};
    sqlparser_status_t status = SQLPARSER_STATUS_OK;
    char *sql = NULL;
    size_t index, sql_length;
    int all_raw_plain = 1;
    *out_handled = 0;
    if (insert == NULL || handle->ast != NULL || patches->count < 2U ||
        insert->sql != handle->sql || insert->sql_length != handle->sql_len ||
        insert->wire != handle->parse_tree.data || insert->wire_length != handle->parse_tree.len ||
        !sqlparser_dialect_state_is_plain_insert_strings(handle, insert->string_count) ||
        handle->patch_batch_flags != 0U || handle->control != NULL ||
        handle->surface_source_edits.count != 0U || handle->surface_source_edits.items != NULL)
        return SQLPARSER_STATUS_OK;
    /* Eligibility never emits an error; generic validation retains its order
     * if any caller-dependent form is outside this small batch language. */
    for (index = 0U; index < patches->count; index++) {
        const sqlparser_patch_t *patch = &patches->items[index];
        int raw_plain = 0;
        if (patch->op != SQLPARSER_PATCH_REPLACE || patch->name != NULL ||
            patch->default_sql != NULL || patch->source_selector != NULL ||
            patch->bind != NULL || patch->bool_operator != 0 ||
            (patch->literal != NULL ?
                patch->literal->kind != SQLPARSER_LITERAL_KIND_STRING || patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO || patch->sql != NULL :
                patch->sql == NULL || !(raw_plain = sqlparser_patch_plain_ascii_string_sql(patch->sql))))
            return SQLPARSER_STATUS_OK;
        if (patch->literal != NULL || !raw_plain) all_raw_plain = 0;
    }
    sql_length = handle->sql_len;
    for (index = 0U; index < patches->count; index++) {
        const sqlparser_patch_t *patch = &patches->items[index];
        sqlparser_selector_t selector;
        sqlparser_wire_scalar_cell_t cell;
        PgQuery__Node node = PG_QUERY__NODE__INIT;
        PgQuery__AConst constant = PG_QUERY__A__CONST__INIT;
        PgQuery__String string = PG_QUERY__STRING__INIT;
        int supported = 0, preserves = 2;
        const char *target_string;
        /* Invalid selectors/bounds go through the original resolver, so this
         * optimization does not manufacture or reorder public diagnostics. */
        if (!sqlparser_patch_parse_insert_cell_selector(patch->selector, &selector) ||
            selector.statement_index != 0U || selector.row_index >= insert->row_count ||
            selector.column_index >= insert->column_count) goto done;
        if (!sqlparser_query_graph_native_scalar_string_target(handle, insert,
                selector.row_index, selector.column_index, &cell.location, &target_string)) {
            if (!sqlparser_wire_scalar_insert_certified_cell(insert, selector.row_index, selector.column_index, &cell) ||
                cell.kind != SQLPARSER_WIRE_SCALAR_STRING) goto done;
            target_string = sqlparser_query_graph_wire_scalar_string(handle, selector.row_index, selector.column_index);
            if (target_string == NULL) goto done;
        }
        string.sval = (char *)target_string;
        constant.val_case = PG_QUERY__A__CONST__VAL_SVAL;
        constant.sval = &string;
        constant.location = cell.location;
        node.node_case = PG_QUERY__NODE__NODE_A_CONST;
        node.a_const = &constant;
        status = sqlparser_patch_plan_surface_edit(handle, patch, &selector,
            &edits, &cache, NULL, &node, NULL, &sql_length, all_raw_plain, 1, insert, NULL,
            &preserves, &supported, out_error);
        if (status != SQLPARSER_STATUS_OK || !supported || preserves != 2) goto done;
    }
    if (!sqlparser_patch_certify_insert_edits(handle, &edits, insert->string_count,
            all_raw_plain, insert->raw_length)) goto done;
    memset(&source_view, 0, sizeof(source_view));
    source_view.sql = handle->sql;
    source_view.sql_len = handle->sql_len;
    source_view.limits = handle->limits;
    source_view.surface_source_complete = 1;
    source_view.surface_source_edits = edits;
    status = sqlparser_restore_source_envelope(&source_view, &sql, out_error);
    if (status != SQLPARSER_STATUS_OK) goto done;
    /* The owned edits are unchanged since certify_insert_edits; envelope
     * restoration only read them while producing independently owned SQL. */
    if (insert->compact != NULL) {
        status = sqlparser_handle_commit_compact_insert(handle, &sql, &edits, out_error);
        if (status == SQLPARSER_STATUS_UNSUPPORTED) { status = SQLPARSER_STATUS_OK; goto done; }
        if (status == SQLPARSER_STATUS_OK) *out_handled = 1;
        goto done;
    }
    status = sqlparser_wire_scalar_insert_pack_proven_edits(insert, &edits, &packed);
    if (status == SQLPARSER_STATUS_UNSUPPORTED) { status = SQLPARSER_STATUS_OK; goto done; }
    if (status != SQLPARSER_STATUS_OK) {
        sqlparser_error_set_message(out_error, status,
            status == SQLPARSER_STATUS_NO_MEMORY ? "out of memory" :
            "failed to repack parse tree protobuf");
        goto done;
    }
    /* All caller reads are complete and both results own their bytes. */
    sqlparser_surface_source_edits_release(&edits);
    status = sqlparser_handle_commit_certified_insert_wire(handle, &sql, &packed, out_error);
    if (status == SQLPARSER_STATUS_OK) *out_handled = 1;
done:
    if (status != SQLPARSER_STATUS_OK) *out_handled = 1;
    sqlparser_surface_source_edits_release(&edits);
    free(sql);
    free(packed.data);
    return status;
}

#include "sqlparser_patch_wire_batch.inc"

/* Patch data may borrow strings from a graph or another handle view. Copy
 * payloads before the first mutation, without cloning any SQL/AST/graph state.
 * The read-only string planner already owns all its edit payloads and bypasses
 * this general-path snapshot. */
typedef struct {
	sqlparser_literal_value_t literal;
	sqlparser_bind_value_t bind;
} sqlparser_patch_input_t;

_Static_assert(
	sizeof(sqlparser_patch_input_t) % _Alignof(sqlparser_patch_t) == 0U,
	"patch snapshot payload array must align the following patch array");

static size_t sqlparser_patch_input_strings(const sqlparser_patch_t *patch,
	const char **strings)
{
	size_t n = 0U;
	strings[n++] = patch->selector;
	strings[n++] = patch->name;
	strings[n++] = patch->sql;
	strings[n++] = patch->default_sql;
	strings[n++] = patch->source_selector;
	strings[n++] = patch->literal != NULL && patch->literal->kind == SQLPARSER_LITERAL_KIND_STRING ?
		patch->literal->string_value : NULL;
	strings[n++] = patch->literal != NULL && patch->literal->kind == SQLPARSER_LITERAL_KIND_FLOAT ?
		patch->literal->float_value : NULL;
	/* Positional keys are read too (for example $7 or :7). Unknown kinds
	 * leave unused key storage untouched until normal argument validation. */
	strings[n++] = patch->bind != NULL &&
		(patch->bind->kind == SQLPARSER_BIND_KIND_NAMED ||
		 patch->bind->kind == SQLPARSER_BIND_KIND_POSITIONAL) ? patch->bind->key : NULL;
	return n;
}

static sqlparser_status_t sqlparser_patch_snapshot_inputs(
	const sqlparser_handle_t *handle, const sqlparser_patch_list_t *patches, sqlparser_patch_list_t *copy,
	void **out_storage, int *out_explicit_types, sqlparser_error_t *out_error)
{
	size_t total, i, j, n, len;
	sqlparser_patch_input_t *inputs;
	sqlparser_patch_t *items;
	char *cursor;
	const char *strings[8];
	const char *copied[8];

	*out_storage = NULL;
	*out_explicit_types = 0;
	if (patches->count > SIZE_MAX / (sizeof(*inputs) + sizeof(*items))) goto no_memory;
	total = patches->count * (sizeof(*inputs) + sizeof(*items));
	for (i = 0U; i < patches->count; i++) {
		n = sqlparser_patch_input_strings(&patches->items[i], strings);
		if (patches->items[i].literal != NULL && patches->items[i].literal->kind == SQLPARSER_LITERAL_KIND_STRING &&
		    patches->items[i].literal->string_type != SQLPARSER_STRING_TYPE_AUTO) {
			sqlparser_status_t status = sqlparser_validate_handle_sql_input(
				handle, patches->items[i].literal->string_value, "literal content", out_error);
			if (status != SQLPARSER_STATUS_OK) return status;
			*out_explicit_types = 1;
		}
		for (j = 0U; j < n; j++) {
			if (strings[j] == NULL) continue;
			len = strlen(strings[j]) + 1U;
			if (len > SIZE_MAX - total) goto no_memory;
			total += len;
		}
	}
	inputs = (sqlparser_patch_input_t *)malloc(total);
	if (inputs == NULL) goto no_memory;
	items = (sqlparser_patch_t *)(inputs + patches->count);
	cursor = (char *)(items + patches->count);
	for (i = 0U; i < patches->count; i++) {
		const sqlparser_patch_t *source = &patches->items[i];
		items[i] = *source;
		n = sqlparser_patch_input_strings(source, strings);
		for (j = 0U; j < n; j++) {
			copied[j] = NULL;
			if (strings[j] == NULL) continue;
			len = strlen(strings[j]) + 1U;
			memcpy(cursor, strings[j], len);
			copied[j] = cursor;
			cursor += len;
		}
		items[i].selector = copied[0]; items[i].name = copied[1];
		items[i].sql = copied[2]; items[i].default_sql = copied[3];
		items[i].source_selector = copied[4];
		if (source->literal != NULL) {
			inputs[i].literal = *source->literal;
			if (source->literal->kind == SQLPARSER_LITERAL_KIND_STRING) inputs[i].literal.string_value = copied[5];
			if (source->literal->kind == SQLPARSER_LITERAL_KIND_FLOAT) inputs[i].literal.float_value = copied[6];
			items[i].literal = &inputs[i].literal;
		}
		if (source->bind != NULL) {
			inputs[i].bind = *source->bind;
			if (source->bind->kind == SQLPARSER_BIND_KIND_NAMED ||
			    source->bind->kind == SQLPARSER_BIND_KIND_POSITIONAL) inputs[i].bind.key = copied[7];
			items[i].bind = &inputs[i].bind;
		}
	}
	copy->items = items; copy->count = patches->count;
	*out_storage = inputs;
	return SQLPARSER_STATUS_OK;
no_memory:
	sqlparser_error_set_message(out_error, SQLPARSER_STATUS_NO_MEMORY, "out of memory");
	return SQLPARSER_STATUS_NO_MEMORY;
}

typedef enum {
	SQLPARSER_ORACLE_BATCH_MISS = 0,
	SQLPARSER_ORACLE_BATCH_ERROR,
	SQLPARSER_ORACLE_BATCH_COMMITTED
} sqlparser_oracle_batch_outcome_t;

static sqlparser_status_t sqlparser_patch_try_readonly_oracle_strings(
	sqlparser_handle_t *handle,
	const sqlparser_patch_list_t *patches,
	sqlparser_oracle_batch_outcome_t *outcome,
	sqlparser_error_t *out_error)
{
	sqlparser_oracle_readonly_batch_t batch = {0};
	sqlparser_surface_source_edits_t edits = {0};
	sqlparser_view_expression_source_cache_t cache = {0};
	sqlparser_handle_t source_view;
	sqlparser_status_t status = SQLPARSER_STATUS_OK;
	char *sql = NULL;
	size_t index, sql_length;
	unsigned long original_generation = handle->generation;
	int handled = 0;

	*outcome = SQLPARSER_ORACLE_BATCH_MISS;
	if (!sqlparser_oracle_readonly_batch_begin(handle, &batch)) return SQLPARSER_STATUS_OK;
	/* Whole-list eligibility is silent and allocation-free. Any unsupported
	 * selector/payload/target returns to the unchanged sequential error path. */
	for (index = 0U; index < patches->count; index++) {
		const sqlparser_patch_t *patch = &patches->items[index];
		sqlparser_selector_t selector;
		if (patch->op != SQLPARSER_PATCH_REPLACE || patch->name != NULL ||
		    patch->default_sql != NULL || patch->source_selector != NULL ||
		    patch->bind != NULL || patch->bool_operator != 0 ||
		    (patch->literal != NULL ?
			patch->literal->kind != SQLPARSER_LITERAL_KIND_STRING || patch->literal->string_type != SQLPARSER_STRING_TYPE_AUTO ||
			patch->literal->string_value == NULL || patch->sql != NULL :
			patch->sql == NULL || !sqlparser_patch_plain_ascii_string_sql(patch->sql)) ||
		    !sqlparser_patch_parse_insert_cell_selector(patch->selector, &selector) ||
		    !sqlparser_oracle_readonly_batch_target(&batch, selector.statement_index,
			selector.row_index, selector.column_index)) goto done;
	}
	sql_length = handle->sql_len;
	for (index = 0U; index < patches->count; index++) {
		const sqlparser_patch_t *patch = &patches->items[index];
		sqlparser_selector_t selector;
		int supported = 0, preserves = 1;
		if (!sqlparser_patch_parse_insert_cell_selector(patch->selector, &selector)) goto done;
		status = sqlparser_patch_plan_surface_edit_with_oracle_batch(handle, patch,
			&selector, &edits, &cache, NULL, NULL, NULL, &sql_length,
			patch->literal == NULL, 0, NULL, NULL, &batch,
			&preserves, &supported, out_error);
		if (status != SQLPARSER_STATUS_OK || !supported || preserves != 1) goto done;
	}
	memset(&source_view, 0, sizeof(source_view));
	source_view.sql = handle->sql;
	source_view.sql_len = handle->sql_len;
	source_view.limits = handle->limits;
	source_view.surface_source_complete = 1;
	source_view.surface_source_edits = edits;
	status = sqlparser_restore_source_envelope(&source_view, &sql, out_error);
	if (status != SQLPARSER_STATUS_OK) goto done;
	/* Every caller/graph-borrowed input has now been read. Edits and the full
	 * restored SQL own their bytes before the pending-ID transaction begins. */
	status = sqlparser_oracle_readonly_batch_commit(handle, &batch, &edits,
		&sql, &handled, out_error);
	if (status != SQLPARSER_STATUS_OK || !handled) goto done;
	/* The original commit already invalidated derived views and advanced one
	 * generation. Keep the apply boundary's AST/binder cleanup without a second
	 * increment or promotion of the discarded initial-span/header proofs. */
	handle->generation = original_generation + 1UL;
	sqlparser_handle_discard_ast_adapter(handle);
	sqlparser_oracle_multi_insert_certify_source(handle);
	*outcome = SQLPARSER_ORACLE_BATCH_COMMITTED;
done:
	sqlparser_surface_source_edits_release(&edits);
	sqlparser_oracle_readonly_batch_release(&batch);
	free(sql);
	if (status != SQLPARSER_STATUS_OK) *outcome = SQLPARSER_ORACLE_BATCH_ERROR;
	else sqlparser_error_clear(out_error);
	return status;
}

sqlparser_status_t sqlparser_apply_patch(
	sqlparser_handle_t *handle,
	const sqlparser_patch_list_t *patches,
	sqlparser_error_t *out_error)
{
	sqlparser_surface_source_edits_t surface_edits = {0};
	sqlparser_status_t status;
	unsigned long original_generation;
	int batch_may_introduce_rhs_expression;
	int has_rhs_expressions;
	int surface_complete;
	int readonly_handled;
	int had_control;
	int oracle_source_current;
	sqlparser_oracle_batch_outcome_t oracle_batch_outcome;
	sqlparser_patch_list_t input_copy;
	void *input_storage = NULL;
	int explicit_types = 0;

	sqlparser_error_clear(out_error);
	if (handle == NULL || handle->failed || patches == NULL ||
	    (patches->count > 0U && patches->items == NULL)) {
		sqlparser_error_set_message(out_error, SQLPARSER_STATUS_INVALID_ARGUMENT,
			"handle and patches must be valid; destroy a failed handle");
		sqlparser_handle_mark_failed(handle);
		return SQLPARSER_STATUS_INVALID_ARGUMENT;
	}
	if (patches->count == 0U) return SQLPARSER_STATUS_OK;
	original_generation = handle->generation;
	status = sqlparser_patch_try_wire_insert_strings(handle, patches, &readonly_handled, out_error);
	if (status != SQLPARSER_STATUS_OK) goto failed;
	if (readonly_handled) return SQLPARSER_STATUS_OK;
	status = sqlparser_patch_try_wire_scalar_insert_strings(handle, patches, &readonly_handled, out_error);
	if (status != SQLPARSER_STATUS_OK) goto failed;
	if (readonly_handled) return SQLPARSER_STATUS_OK;
	status = sqlparser_patch_try_wire_scalar_batch_strings(handle, patches, &readonly_handled, out_error);
	if (status != SQLPARSER_STATUS_OK) goto failed;
	if (readonly_handled) return SQLPARSER_STATUS_OK;
	status = sqlparser_patch_try_readonly_oracle_strings(handle, patches, &oracle_batch_outcome, out_error);
	if (status != SQLPARSER_STATUS_OK) goto failed;
	if (oracle_batch_outcome == SQLPARSER_ORACLE_BATCH_COMMITTED) return SQLPARSER_STATUS_OK;
	/* The old graph path already owned a generic AST. On a wire-batch miss,
	 * restore that state once before its unchanged read-only/generic planner.
	 * Keep graph-owned strings alive until input snapshots/planning finish. */
	if ((sqlparser_query_graph_wire_insert(handle) != NULL ||
	     sqlparser_query_graph_wire_scalar_insert(handle) != NULL ||
	     sqlparser_query_graph_wire_scalar_batch(handle) != NULL) && handle->ast == NULL) {
		status = sqlparser_handle_ensure_ast(handle, out_error);
		if (status != SQLPARSER_STATUS_OK) goto failed;
	}
	status = sqlparser_patch_try_readonly_insert_strings(
		handle, patches, &readonly_handled, out_error);
	if (status != SQLPARSER_STATUS_OK) goto failed;
	if (readonly_handled) return SQLPARSER_STATUS_OK;
	status = sqlparser_patch_snapshot_inputs(handle, patches, &input_copy, &input_storage, &explicit_types, out_error);
	if (status != SQLPARSER_STATUS_OK) goto failed;
	patches = &input_copy;
    status = sqlparser_handle_promote_compact(handle, out_error);
    if (status != SQLPARSER_STATUS_OK) goto failed;
	had_control = handle->control != NULL;
	has_rhs_expressions = 0;
	batch_may_introduce_rhs_expression = 0;
	if (!had_control) {
		status = sqlparser_patch_batch_may_introduce_rhs_expression(patches,
			&batch_may_introduce_rhs_expression, out_error);
		if (status != SQLPARSER_STATUS_OK) goto failed;
		if (!batch_may_introduce_rhs_expression) {
			status = sqlparser_patch_handle_has_rhs_expressions(handle,
				&has_rhs_expressions, out_error);
			if (status != SQLPARSER_STATUS_OK) goto failed;
		}
	}

	surface_complete = handle->generation == 0UL || handle->surface_source_complete;
	if (surface_complete) {
		surface_edits = handle->surface_source_edits;
		memset(&handle->surface_source_edits, 0, sizeof(handle->surface_source_edits));
	} else {
		sqlparser_surface_source_edits_release(&handle->surface_source_edits);
	}
	handle->surface_source_complete = 0;
	/* Single-item batches also use in-place dialect operations. */
	handle->patch_batch_flags = SQLPARSER_PATCH_BATCH_ACTIVE | SQLPARSER_PATCH_BATCH_IN_PLACE;
	status = sqlparser_apply_patch_in_place(handle, patches, &surface_edits,
		&surface_complete, out_error);
	if (status == SQLPARSER_STATUS_OK) status = sqlparser_handle_flush_ast(handle, out_error);
	handle->patch_batch_flags &= ~SQLPARSER_PATCH_BATCH_ACTIVE;
	if (status != SQLPARSER_STATUS_OK) goto failed;
	status = sqlparser_patch_validate_insert_column_shapes(handle, patches, out_error);
	if (status == SQLPARSER_STATUS_OK && (explicit_types ||
	    (handle->patch_batch_flags & SQLPARSER_PATCH_BATCH_MULTI_INSERT_DIRTY) != 0U)) {
		status = sqlparser_patch_materialize_current_sql(handle, &surface_edits,
			&surface_complete, out_error);
	}
	if (status != SQLPARSER_STATUS_OK) goto failed;
	if (!had_control && handle->generation != original_generation &&
	    (surface_edits.count > 0U || !surface_complete)) {
		if (batch_may_introduce_rhs_expression || has_rhs_expressions) {
			status = sqlparser_patch_materialize_current_sql(handle, &surface_edits,
				&surface_complete, out_error);
			if (status != SQLPARSER_STATUS_OK) goto failed;
		}
	}
	if (surface_complete) {
		handle->surface_source_edits = surface_edits;
		memset(&surface_edits, 0, sizeof(surface_edits));
		handle->surface_source_complete = 1;
	} else {
		sqlparser_surface_source_edits_release(&surface_edits);
	}
	free(input_storage);
	handle->patch_batch_flags &= ~SQLPARSER_PATCH_BATCH_IN_PLACE;
	/* Every nonempty batch invalidates borrowed views, including no-op edits. */
	oracle_source_current = sqlparser_oracle_multi_insert_source_is_current(handle);
	handle->generation = original_generation + 1UL;
	sqlparser_handle_invalidate_derived(handle);
	sqlparser_handle_discard_ast_adapter(handle);
	if (oracle_source_current) sqlparser_oracle_multi_insert_certify_source(handle);
	sqlparser_error_clear(out_error);
	return SQLPARSER_STATUS_OK;
failed:
	free(input_storage);
	sqlparser_surface_source_edits_release(&surface_edits);
	sqlparser_handle_mark_failed(handle);
	return status;
}
