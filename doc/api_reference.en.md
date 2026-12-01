# API Reference

This document describes the public C API types, lifecycle rules, structured
read APIs, and rewrite APIs exposed by `sqlparser`.

Recompile callers against the 2.17.10 public header and zero-initialize literal
input structures. A handle cannot be reused
after patch/deparse failure, unlike the rollback behavior in 2.16.x.
See the [Release notes](../RELEASE_NOTES.en.md).

## Overview

`sqlparser` is centered around `sqlparser_handle_t`. The standard flow is:

1. Parse SQL with `sqlparser_parse()` or `sqlparser_parse_with_options()`.
2. Read structure through statement APIs, selector APIs, or the `query_graph`
   APIs.
3. Rewrite the AST through selectors, fine-grained rewrite functions, or
   `sqlparser_apply_patch()`.
4. Generate SQL with `sqlparser_deparse()`.
5. Release the handle with `sqlparser_handle_destroy()`.

View JSON is the on-demand JSON serialization of `query_graph`. It is intended
for regression tests, integration checks, and language-neutral inspection.
Production code should prefer the C query graph structs and does not need to
generate JSON before rewriting SQL.

## Header and Linking

Public header:

```c
#include "sqlparser/sqlparser.h"
```

Public libraries:

- `lib/libsqlparser.a`
- `lib/libsqlparser.so`

## Quick Example

```c
#include <stdio.h>
#include "sqlparser/sqlparser.h"

int main(void)
{
    const char *sql = "UPDATE public.users SET name = 'bob' WHERE id = 1";
    sqlparser_handle_t *handle = NULL;
    sqlparser_error_t err;
    sqlparser_literal_value_t value = {0};
    char *out_sql = NULL;

    if (sqlparser_parse(sql, &handle, &err) != SQLPARSER_STATUS_OK) {
        printf("parse failed: %s\n", err.message);
        return 1;
    }

    value.kind = SQLPARSER_LITERAL_KIND_STRING;
    value.string_value = "carol";
    value.float_value = NULL;
    value.integer_value = 0;
    value.boolean_value = 0;

    if (sqlparser_update_set_assignment_literal(handle, 0, 0, &value, &err)
        != SQLPARSER_STATUS_OK) {
        printf("rewrite failed: %s\n", err.message);
        sqlparser_handle_destroy(handle);
        return 1;
    }

    if (sqlparser_deparse(handle, &out_sql, &err) != SQLPARSER_STATUS_OK) {
        printf("deparse failed: %s\n", err.message);
        sqlparser_handle_destroy(handle);
        return 1;
    }

    printf("%s\n", out_sql);

    sqlparser_string_free(out_sql);
    sqlparser_handle_destroy(handle);
    return 0;
}
```

## Status Codes and Error Object

Most APIs return `sqlparser_status_t`.

| Status Code | Meaning |
| --- | --- |
| `SQLPARSER_STATUS_OK` | Success |
| `SQLPARSER_STATUS_INVALID_ARGUMENT` | Invalid argument |
| `SQLPARSER_STATUS_NO_MEMORY` | Memory allocation failure |
| `SQLPARSER_STATUS_PARSE_ERROR` | SQL parse failure |
| `SQLPARSER_STATUS_INTERNAL_ERROR` | Internal processing failure |
| `SQLPARSER_STATUS_UNSUPPORTED` | The requested operation is unsupported for the current statement shape |
| `SQLPARSER_STATUS_RESOURCE_LIMIT` | Input, output, or statement count exceeds configured limits |

`sqlparser_error_t` fields:

| Field | Meaning |
| --- | --- |
| `code` | status code |
| `cursor` | character offset |
| `line` | line number |
| `column` | column number |
| `message` | error message |

## Core Types

### Handle

`sqlparser_handle_t` represents a long-lived parsed object. It stores the
original SQL, the current syntax tree, dialect state, and lazily derived caches.

### Common Enums

| Enum Type | Meaning |
| --- | --- |
| `sqlparser_statement_kind_t` | statement kind |
| `sqlparser_insert_source_kind_t` | `INSERT` source kind |
| `sqlparser_value_kind_t` | value kind used by fine-grained value APIs |
| `sqlparser_bind_kind_t` | prepared-statement placeholder kind |
| `sqlparser_graph_field_match_kind_t` | query graph field-match kind for condition values |
| `sqlparser_graph_operator_kind_t` | structured operator classification for query graph values |
| `sqlparser_graph_like_escape_kind_t` | escape shape for explicit `LIKE ... ESCAPE ...` in query graph |
| `sqlparser_graph_predicate_kind_t` | query graph predicate node kind |
| `sqlparser_graph_predicate_bool_t` | query graph boolean predicate operator |
| `sqlparser_graph_session_action_t` | session-state action kind |
| `sqlparser_graph_session_scope_t` | session-state scope |
| `sqlparser_graph_session_target_kind_t` | session-state target kind |
| `sqlparser_graph_session_value_kind_t` | session-state value kind |
| `sqlparser_control_node_kind_t` | control-flow node kind |
| `sqlparser_control_item_kind_t` | control-flow item reference kind |
| `sqlparser_graph_dml_result_kind_t` | DML result-channel kind |
| `sqlparser_graph_dml_reference_kind_t` | DML result-field source kind |
| `sqlparser_literal_kind_t` | literal kind |
| `sqlparser_selector_kind_t` | selector kind |
| `sqlparser_clause_kind_t` | clause kind used by query graph and clause patches |
| `sqlparser_dialect_t` | SQL dialect |

`sqlparser_identifier_path_view_t` passes an identifier path into structured
rewrite APIs.

| Field | Meaning |
| --- | --- |
| `parts` | identifier parts owned by the caller and read only during the call |
| `part_count` | number of identifier parts; must be greater than `0` |

`part_count = 1` means a single column name, such as `phone_backup`;
`part_count = 2` means a qualified column name, such as `u.phone`; longer paths
are deparsed according to the current handle dialect. Each part must be
non-empty, and callers do not pass quote characters.

`sqlparser_bind_kind_t`:

| Enum | Value | Meaning |
| --- | --- | --- |
| `SQLPARSER_BIND_KIND_NONE` | `0` | no bind |
| `SQLPARSER_BIND_KIND_POSITIONAL` | `1` | positional bind, such as `?`, `:1`, or `$1` |
| `SQLPARSER_BIND_KIND_NAMED` | `2` | named bind, such as `:name` or `@name` |

Existing query graph bind-field rules:

- `bind_key` is interpreted by `bind_kind`; named binds use the name,
  anonymous `?` uses the global sequence string, and explicitly numbered binds
  keep the number written in SQL.
- `bind_position` is the one-based bind occurrence across the handle's current
  public SQL; it does not restart per statement.
- `bind_sql` preserves the complete placeholder text in the current public SQL.

`sqlparser_graph_value_kind_t`:

| Enum | Value | Meaning |
| --- | --- | --- |
| `SQLPARSER_GRAPH_VALUE_LITERAL` | `1` | literal value |
| `SQLPARSER_GRAPH_VALUE_BIND` | `2` | prepared-statement placeholder |
| `SQLPARSER_GRAPH_VALUE_DEFAULT` | `3` | `DEFAULT` |
| `SQLPARSER_GRAPH_VALUE_EXPRESSION` | `4` | function, operator, `CASE`, or other expression |
| `SQLPARSER_GRAPH_VALUE_FIELD` | `5` | right-hand field reference visible in SQL, such as a field-to-field predicate, DML assignment RHS, or source-query output field |

`sqlparser_graph_like_escape_kind_t`:

| Enum | Value | Meaning |
| --- | --- | --- |
| `SQLPARSER_GRAPH_LIKE_ESCAPE_NONE` | `0` | no explicit `ESCAPE` clause |
| `SQLPARSER_GRAPH_LIKE_ESCAPE_LITERAL` | `1` | `ESCAPE` is a literal |
| `SQLPARSER_GRAPH_LIKE_ESCAPE_BIND` | `2` | `ESCAPE` is a prepared-statement placeholder |
| `SQLPARSER_GRAPH_LIKE_ESCAPE_EXPRESSION` | `3` | `ESCAPE` is a function, operator, or other expression |

`sqlparser_graph_field_match_kind_t`:

| Enum | Value | Meaning |
| --- | --- | --- |
| `SQLPARSER_GRAPH_FIELD_MATCH_UNKNOWN` | `0` | no field association or no stable classification |
| `SQLPARSER_GRAPH_FIELD_MATCH_DIRECT_FIELD` | `1` | the predicate left side is a direct field, such as `secret = ?` |
| `SQLPARSER_GRAPH_FIELD_MATCH_EXPRESSION_FIELD` | `2` | the field is inside a function, cast, expression, or `CASE`, such as `UPPER(secret) = ?` |

`sqlparser_graph_operator_kind_t`:

| Enum | Value | Meaning |
| --- | --- | --- |
| `SQLPARSER_GRAPH_OPERATOR_UNKNOWN` | `0` | unclassified or not a pattern-match operator |
| `SQLPARSER_GRAPH_OPERATOR_LIKE` | `1` | `LIKE` |
| `SQLPARSER_GRAPH_OPERATOR_NOT_LIKE` | `2` | `NOT LIKE` |
| `SQLPARSER_GRAPH_OPERATOR_ILIKE` | `3` | `ILIKE` |
| `SQLPARSER_GRAPH_OPERATOR_NOT_ILIKE` | `4` | `NOT ILIKE` |

`sqlparser_graph_predicate_kind_t`:

| Enum | Value | Meaning |
| --- | --- | --- |
| `SQLPARSER_GRAPH_PREDICATE_UNKNOWN` | `0` | unclassified predicate |
| `SQLPARSER_GRAPH_PREDICATE_COMPARISON` | `1` | field-to-value or field-to-field comparison |
| `SQLPARSER_GRAPH_PREDICATE_BOOL` | `2` | `AND`, `OR`, or `NOT` boolean predicate |
| `SQLPARSER_GRAPH_PREDICATE_EXISTS` | `3` | `EXISTS` predicate |
| `SQLPARSER_GRAPH_PREDICATE_EXPRESSION` | `4` | expression predicate that cannot be safely split into field and value sides |

`sqlparser_graph_predicate_bool_t`:

| Enum | Value | Meaning |
| --- | --- | --- |
| `SQLPARSER_GRAPH_PREDICATE_BOOL_NONE` | `0` | non-boolean predicate |
| `SQLPARSER_GRAPH_PREDICATE_BOOL_AND` | `1` | `AND` |
| `SQLPARSER_GRAPH_PREDICATE_BOOL_OR` | `2` | `OR` |
| `SQLPARSER_GRAPH_PREDICATE_BOOL_NOT` | `3` | `NOT` |

`sqlparser_clause_kind_t`:

| Enum | JSON Name | Meaning |
| --- | --- | --- |
| `SQLPARSER_CLAUSE_KIND_SELECT_LIST` | `select_list` | SELECT output list |
| `SQLPARSER_CLAUSE_KIND_WHERE` | `where` | WHERE condition |
| `SQLPARSER_CLAUSE_KIND_ORDER_BY` | `order_by` | ORDER BY list |
| `SQLPARSER_CLAUSE_KIND_SET_LIST` | `set_list` | UPDATE SET list |
| `SQLPARSER_CLAUSE_KIND_ON` | `on` | JOIN or MERGE ON condition |
| `SQLPARSER_CLAUSE_KIND_GROUP_BY` | `group_by` | GROUP BY list |
| `SQLPARSER_CLAUSE_KIND_HAVING` | `having` | HAVING condition |
| `SQLPARSER_CLAUSE_KIND_DML_RESULT` | `dml_result` | DML result target list |
| `SQLPARSER_CLAUSE_KIND_CONDITION` | `condition` | control-flow condition expression |
| `SQLPARSER_CLAUSE_KIND_WINDOW_PARTITION` | `window_partition` | PARTITION BY list in a named window definition |
| `SQLPARSER_CLAUSE_KIND_START_WITH` | `start_with` | hierarchical-query start condition |
| `SQLPARSER_CLAUSE_KIND_CONNECT_BY` | `connect_by` | hierarchical-query recursive condition |

The hierarchical-query values append to the existing numbering:
`SQLPARSER_CLAUSE_KIND_START_WITH = 11` and
`SQLPARSER_CLAUSE_KIND_CONNECT_BY = 12`.

`sqlparser_graph_dml_result_kind_t`:

| Enum | Meaning |
| --- | --- |
| `SQLPARSER_GRAPH_DML_RESULT_CLIENT` | result channel returned to the client |
| `SQLPARSER_GRAPH_DML_RESULT_SINK` | result channel received by a sink relation or host bind |

`sqlparser_graph_dml_reference_kind_t`:

| Enum | Meaning |
| --- | --- |
| `SQLPARSER_GRAPH_DML_REFERENCE_TARGET_BEFORE` | target-row field before modification, such as SQL Server `DELETED.id` |
| `SQLPARSER_GRAPH_DML_REFERENCE_TARGET_AFTER` | target-row field after modification, such as SQL Server `INSERTED.id` |
| `SQLPARSER_GRAPH_DML_REFERENCE_SOURCE` | field from a DML source relation |

## Resource Limits and Parse Options

The default `sqlparser_limits_t` values are: 4 MB SQL input, 4 MB generated
output, and 64 statements per parse call.

| Field | Meaning |
| --- | --- |
| `struct_size` | structure size filled by `sqlparser_limits_default()` |
| `max_sql_bytes` | maximum bytes for SQL input and expression fragments |
| `max_output_bytes` | maximum bytes for generated SQL or JSON output |
| `max_statement_count` | maximum number of statements accepted by one parse |

`sqlparser_parse_options_t`:

| Field | Meaning |
| --- | --- |
| `struct_size` | structure size filled by `sqlparser_parse_options_default()` |
| `dialect` | SQL dialect; defaults to `SQLPARSER_DIALECT_POSTGRESQL` |
| `limits` | resource limits |
| `flags` | reserved; keep as `0` |

Defined dialects:

| Dialect | Meaning |
| --- | --- |
| `SQLPARSER_DIALECT_POSTGRESQL` | default dialect |
| `SQLPARSER_DIALECT_MYSQL` | MySQL dialect conversion layer |
| `SQLPARSER_DIALECT_ORACLE` | Oracle dialect conversion layer |
| `SQLPARSER_DIALECT_SQLSERVER` | SQL Server dialect conversion layer |
| `SQLPARSER_DIALECT_DAMENG` | Dameng dialect conversion layer |
| `SQLPARSER_DIALECT_VASTBASE_ORACLE` | Vastbase Oracle compatibility mode |
| `SQLPARSER_DIALECT_VASTBASE_MYSQL` | Vastbase MySQL compatibility mode |
| `SQLPARSER_DIALECT_VASTBASE_POSTGRESQL` | Vastbase PostgreSQL compatibility mode |
| `SQLPARSER_DIALECT_VASTBASE_SQLSERVER` | Vastbase SQL Server compatibility mode |
| `SQLPARSER_DIALECT_KINGBASE_ORACLE` | KingbaseES Oracle compatibility mode |
| `SQLPARSER_DIALECT_KINGBASE_MYSQL` | KingbaseES MySQL compatibility mode |
| `SQLPARSER_DIALECT_KINGBASE_POSTGRESQL` | KingbaseES PostgreSQL compatibility mode |
| `SQLPARSER_DIALECT_KINGBASE_SQLSERVER` | KingbaseES SQL Server compatibility mode |

## Lifecycle and Thread Model

- Handles returned by `sqlparser_parse()` are released by
  `sqlparser_handle_destroy()`.
- Strings returned by `sqlparser_deparse()`, `sqlparser_export_view_json()`,
  and rendering APIs are released by `sqlparser_string_free()`.
- Strings inside C view structs are borrowed from the handle and must not be
  freed by the caller.
- Parse creates one public handle; repeat successful apply/deparse rounds on
  that same handle. Successful deparse does not consume it. Caller-owned input
  SQL is never modified, and each successful deparse returns an independently
  allocated string that remains valid until `sqlparser_string_free()`.
- A failed `sqlparser_apply_patch()` or `sqlparser_deparse()` on a valid handle
  releases partial/internal state and marks the handle failed. There is no
  rollback. Only `sqlparser_handle_destroy()` is permitted afterward; call it
  exactly once. Do not read, patch, or deparse the failed handle.
- Every nonempty apply invalidates previous borrowed pointers, selector read
  results, bind occurrence views, and query graph views, including identical-value
  replacements and modify-then-undo batches. Only a successful empty patch list
  preserves them. Reacquire views after a successful nonempty apply; never
  dereference an old borrowed pointer. A failed deparse also invalidates views.
- A single handle does not support concurrent read/write access and is not
  guaranteed to be safe for concurrent read-only access. Use one owning thread
  per handle.

## Version and Name Helpers

| Function | Summary |
| --- | --- |
| `sqlparser_version_string()` | returns the library version string |
| `sqlparser_libpg_query_tag()` | returns the pinned `libpg_query` tag |
| `sqlparser_statement_kind_name()` | returns the statement-kind name |
| `sqlparser_insert_source_kind_name()` | returns the `INSERT` source-kind name |
| `sqlparser_value_kind_name()` | returns the value-kind name |
| `sqlparser_bind_kind_name()` | returns the bind-kind name |
| `sqlparser_literal_kind_name()` | returns the literal-kind name |
| `sqlparser_selector_kind_name()` | returns the selector-kind name |
| `sqlparser_clause_kind_name()` | returns the clause-kind name |
| `sqlparser_graph_block_kind_name()` | returns the query graph block-kind name |
| `sqlparser_graph_ddl_relation_role_name()` | returns the DDL relation-role name; this function is a public export |
| `sqlparser_graph_relation_kind_name()` | returns the query graph relation-kind name |
| `sqlparser_graph_target_kind_name()` | returns the query graph target-kind name |
| `sqlparser_graph_value_kind_name()` | returns the query graph value-kind name |
| `sqlparser_graph_expression_kind_name()` | returns the predicate-RHS expression-kind name |
| `sqlparser_graph_expression_argument_kind_name()` | returns the function-argument kind name |
| `sqlparser_graph_field_match_kind_name()` | returns the query graph field-match kind name |
| `sqlparser_graph_operator_kind_name()` | returns the query graph operator-kind name |
| `sqlparser_graph_set_kind_name()` | returns the query graph set-kind name |
| `sqlparser_graph_dml_kind_name()` | returns the query graph DML-kind name |
| `sqlparser_graph_predicate_kind_name()` | returns the query graph predicate-kind name |
| `sqlparser_graph_predicate_bool_name()` | returns the query graph boolean-predicate operator name |
| `sqlparser_graph_operator_is_like_pattern()` | checks whether an operator kind is `LIKE`, `NOT LIKE`, `ILIKE`, or `NOT ILIKE` |
| `sqlparser_graph_value_is_like_pattern()` | checks whether a query graph value is a pattern-match pattern value |
| `sqlparser_dialect_name()` | returns the dialect name |
| `sqlparser_bool_operator_name()` | returns the boolean-operator name |

## Parse and Handle Management

| Function | Summary |
| --- | --- |
| `sqlparser_limits_default()` | fills default resource limits |
| `sqlparser_parse_options_default()` | fills default parse options |
| `sqlparser_parse()` | parses SQL with default options |
| `sqlparser_parse_with_limits()` | parses SQL with caller-provided limits |
| `sqlparser_parse_with_options()` | parses SQL with caller-provided dialect and limits |
| `sqlparser_handle_destroy()` | releases a handle |
| `sqlparser_original_sql()` | returns the original input SQL |
| `sqlparser_handle_dialect()` | returns the handle dialect |
| `sqlparser_statement_count()` | returns the number of statements |

## Complete Bind Occurrence Access

`sqlparser_handle_bind_occurrences()` returns a read-only view of every real
placeholder in the current handle. `sqlparser_bind_occurrence_at()` reads one
item by zero-based index. The list follows actual occurrence order in the full
current public SQL, preserves repeated placeholders, and does not restart
`position` for each statement. An initial handle uses the input SQL; after a
successful rewrite, the list is rebuilt from the current SQL corresponding to
`sqlparser_deparse()`.

| Type | Field | Meaning |
| --- | --- | --- |
| `sqlparser_bind_occurrence_view_t` | `handle` | owning handle |
|  | `generation` | handle generation from which the view was built |
|  | `count` | occurrence count; `0` when no placeholder exists |
| `sqlparser_bind_occurrence_t` | `position` | one-based occurrence position across the full SQL |
|  | `kind` | `SQLPARSER_BIND_KIND_NAMED` or `SQLPARSER_BIND_KIND_POSITIONAL` |
|  | `key` | named or numeric key without its prefix; `NULL` for anonymous `?` |
|  | `sql` | complete, untruncated placeholder token in the current public SQL |

| Function | Summary |
| --- | --- |
| `sqlparser_handle_bind_occurrences()` | gets the handle-level occurrence view |
| `sqlparser_bind_occurrence_at()` | reads an occurrence by zero-based index |

Every nonempty apply invalidates the previous view and its item `key` and `sql`
pointers, including identical-value replacements and modify-then-undo batches.
Only a successful empty patch list preserves them. A failed apply/deparse also
invalidates views and marks the handle failed. `key` and `sql` are
borrowed NUL-terminated strings owned by the handle; callers must not free them
or access them after destroying the handle. An empty list is a successful
result with `count = 0`, and every item index is out of range. NULL handle,
view, or output pointers, stale views, and out-of-range indexes return
`SQLPARSER_STATUS_INVALID_ARGUMENT`; a build failure returns its corresponding
status without exposing a partial result.

The list is independent of query graph and covers real placeholders in every
location of successfully parsed SQL, including functions, casts, `CASE`,
operators, pagination, subqueries, DML, `MERGE`, and result channels. Similar
text inside strings, comments, or delimited identifiers is excluded. View JSON
does not contain this complete occurrence list, and its semantic bind subset
cannot be used to reconstruct one.

The public token boundaries for the thirteen dialect entry points are below. These
rules describe this project's parser entry points, not the capabilities of a
compatible database server.

| Dialect Entry | Included Tokens | Main Exclusion Boundaries |
| --- | --- | --- |
| PostgreSQL | `$[1-9][0-9]*` | `?`, `$0`, identifier-adjacent forms, dollar quotes, strings, comments, and delimited identifiers |
| MySQL | `?` in executable code | `$n`, `@` variables, and protected regions; only the body of a whole-statement executable comment expanded by this project is code |
| Oracle | `?`, `:[0-9]+`, `:<name>(.<name>)*` | `:=`, `::`, `$n`, protected regions, and non-bind colon text |
| SQL Server | `?`, `@<name>` | `@@`, protected regions, `OUTPUT INTO` sinks, `EXEC` argument labels, assignment targets, and other non-value roles |
| Dameng | `?`, `:[0-9]+`, `:<name>(.<name>)*` | same as Oracle |
| Vastbase-Oracle | Oracle forms plus positive `$n` | otherwise the same as Oracle; `$n` states only this project's entry-point contract |
| Vastbase-MySQL | same as MySQL | same as MySQL |
| Vastbase-PostgreSQL | same as PostgreSQL | same as PostgreSQL |
| Vastbase-SQLServer | same as SQL Server | same as SQL Server |
| KingbaseES-Oracle | Oracle forms plus positive `$n` | similar text inside dollar quotes, strings, comments, and delimited identifiers is excluded |
| KingbaseES-MySQL | same as MySQL | same as MySQL |
| KingbaseES-PostgreSQL | same as PostgreSQL | same as PostgreSQL |
| KingbaseES-SQLServer | same as SQL Server | same as SQL Server |

Each Oracle- or Dameng-compatible `name` segment is
`[A-Za-z_][A-Za-z0-9_$#]*`. For SQL Server-compatible entries, the first
character after `@` may be a letter, digit, `_`, or `#`; subsequent characters
may be letters, digits, `_`, `$`, `#`, or `@`. Named and numeric keys preserve
the original SQL bytes and case. Equal kind/key pairs express the same
semantic key without merging their occurrences. Each anonymous `?` is also
preserved separately and distinguished by its own `position`.

## Statement-Level Access

| Function | Summary |
| --- | --- |
| `sqlparser_statement_kind()` | returns the logical statement kind |
| `sqlparser_statement_node_name()` | returns the underlying node name |
| `sqlparser_statement_target_relation()` | returns the primary target relation |

MySQL, Vastbase-MySQL, and KingbaseES-MySQL multi-target UPDATE statements have no single primary
target, so `sqlparser_statement_target_relation()` returns
`SQLPARSER_STATUS_UNSUPPORTED`. A Dameng multi-table UPDATE requires every SET
assignment to reference the same table object, and this function returns that
unique target.

Control conditions and branch SQL are addressable statement units. A condition
unit has kind `SQLPARSER_STATEMENT_KIND_CONDITION` and node name
`ConditionExpr`; branch SQL keeps its own statement kind. Existing `stmt[n]...`
selectors can read and rewrite these units.

## Read-Only Control-Flow Traversal

`sqlparser_handle_control_flow()` returns the read-only control topology. An
ordinary SQL handle returns success with an empty view. A control statement is
represented by ordered roots, nodes, branches, and items.

| Function | Summary |
| --- | --- |
| `sqlparser_handle_control_flow()` | gets the control-flow view for a handle |
| `sqlparser_control_span_index_at()` | reads the Nth index from a control span |
| `sqlparser_control_node_at()` | reads a control node |
| `sqlparser_control_branch_at()` | reads a conditional or unconditional branch |
| `sqlparser_control_item_at()` | reads a statement or nested-node reference |

| Struct | Meaning |
| --- | --- |
| `sqlparser_control_flow_view_t` | root span, node/branch/item counts, and generation |
| `sqlparser_control_node_t` | node kind and ordered branch span; the current node kind is `SQLPARSER_CONTROL_NODE_IF` |
| `sqlparser_control_branch_t` | optional condition-statement index and ordered item span |
| `sqlparser_control_item_t` | `SQLPARSER_CONTROL_ITEM_STATEMENT` or `SQLPARSER_CONTROL_ITEM_NODE` reference |

The roots, `node.branches`, and `branch.items` fields are index-pool spans. Read
them through `sqlparser_control_span_index_at()` rather than treating `offset`
as an object index. The view borrows handle-owned memory and becomes stale on
every nonempty apply, including an identical-value replacement, or on failed
deparse. A successful empty patch list preserves it.

```c
sqlparser_control_flow_view_t flow;
sqlparser_control_item_t root;
size_t root_item_index;

sqlparser_handle_control_flow(handle, &flow, &err);
sqlparser_control_span_index_at(
    &flow, flow.roots, 0, &root_item_index, &err);
sqlparser_control_item_at(&flow, root_item_index, &root, &err);
```

## Generic Reads and Fine-Grained Rewrites

### Relation

| Function | Summary |
| --- | --- |
| `sqlparser_statement_relation_count()` | returns the number of relations |
| `sqlparser_statement_relation()` | reads one relation |
| `sqlparser_statement_set_relation_name()` | rewrites the schema or table name of one relation |

For a relation without an explicit alias, a name rewrite also updates qualified column references, qualified stars, and qualified assignment targets that scope resolution binds uniquely to that relation. Explicit aliases, same-scope ambiguity, inner-scope shadowing, and SQL Server pseudo-relations such as `INSERTED` and `DELETED` remain unchanged. Existing qualifier depth may contract with a shorter relation path but does not expand when the new path is longer. A relation-selector replace follows the same rules.

### Name

| Function | Summary |
| --- | --- |
| `sqlparser_statement_name_count()` | returns the number of name atoms |
| `sqlparser_statement_name()` | reads one name atom |
| `sqlparser_statement_names()` | reads name atoms in the same order in one call |
| `sqlparser_statement_set_name()` | rewrites one name atom |

`sqlparser_statement_names()` writes borrowed views into a caller-owned array.
`out_count` is required. A zero capacity queries the total without an array;
an insufficient positive capacity returns `SQLPARSER_STATUS_RESOURCE_LIMIT`,
writes the valid prefix and reports the full required count. The handle remains
usable. View strings must not be freed and become invalid after mutation or
handle destruction, as with the scalar name reader.

For an unquoted identifier derived from an input identifier token, the AST
name value retains the token text and case, so `abc` and `DDD` remain `abc`
and `DDD`. For a quoted identifier, `value` retains the decoded name text and
case without double-quote, backtick, or bracket delimiters. Delimiter and
escape-byte preservation is guaranteed only for generation-`0` deparse. The
name API exposes identifier atoms explicitly supported for reading and
rewriting; other AST string fields,
including keywords, operators, structural control values, literals, and
payloads, are not exposed as names.

`sqlparser_name_view_t.quoted_identifier` reports the delimiter on a particular name occurrence. Both `CLOSE "MiX"` and `CLOSE MiX` return `value = "MiX"`, with flags 1 and 0 respectively. Scalar, bulk, and selector readers agree; an explicit name patch reports the replacement spelling. Located double-quoted, backtick-quoted and bracketed names are recognized. Names without a located source token, such as an implicit index method, are not marked. The name view has grown since 2.17.9; function signatures are unchanged, and callers must recompile.

### Literal

| Function | Summary |
| --- | --- |
| `sqlparser_statement_literal_count()` | returns the number of literals |
| `sqlparser_statement_literal()` | reads one literal |
| `sqlparser_statement_set_literal()` | rewrites one literal |

`sqlparser_literal_view_t.quoted_identifier` is `1` when a string literal came from a quoted-identifier token, such as the schema value in `ALTER SESSION SET CURRENT_SCHEMA="AppMixed"`. Ordinary string literals and unquoted identifiers report `0`.

`sqlparser_literal_view_t.string_type` and `sqlparser_literal_value_t.string_type` are `uint8_t` fields used only for string literals. Reads return a concrete form. On input, `SQLPARSER_STRING_TYPE_AUTO` (`0`) retains existing rules, `PLAIN` explicitly emits an ordinary string, and other `SQLPARSER_STRING_TYPE_*` macros select their corresponding forms. Unsupported dialect combinations return an error. The existing View JSON format is unchanged; type information is available through the C readers.

Combine a charset's `*_TEXT` macro with `SQLPARSER_STRING_TYPE_CHARSET_HEX()`, `CHARSET_HEX_0X()`, `CHARSET_BIT()`, or `CHARSET_BIT_0B()`, for example `SQLPARSER_STRING_TYPE_CHARSET_HEX(SQLPARSER_STRING_TYPE_UTF8MB4_TEXT)`. Types do not record prefix casing, Q delimiters, or dollar tags.

`string_value` remains textual content with only necessary SQL escaping, not charset conversion or binary encoding/decoding. Hexadecimal content `4142` with `HEX` emits `X'4142'`; bit content `0101` with `BIT` emits `B'0101'`. Initialize input structures with `sqlparser_literal_value_t value = {0};`, then set `kind`, content, and the optional type.

### INSERT

| Function | Summary |
| --- | --- |
| `sqlparser_insert_source_kind()` | returns the `INSERT` source kind |
| `sqlparser_insert_column_count()` | returns the target-column count |
| `sqlparser_insert_column_name()` | reads one target column |
| `sqlparser_insert_row_count()` | returns the number of `VALUES` rows |
| `sqlparser_insert_cell_literal()` | reads one cell literal |
| `sqlparser_insert_set_cell_literal()` | rewrites one cell literal |
| `sqlparser_insert_cell_sql()` | reads one cell right-hand SQL |
| `sqlparser_insert_set_cell_sql()` | rewrites one cell right-hand SQL |

### SELECT Target Lists

| Function | Summary |
| --- | --- |
| `sqlparser_select_target_list_count()` | returns the number of SELECT target lists in a statement |
| `sqlparser_select_target_count()` | returns the number of targets in one target list |
| `sqlparser_select_target_sql()` | reads one output target as SQL |
| `sqlparser_select_set_target_sql()` | replaces one output position with complete target SQL; the previous target alias is not inherited; a multi-target fragment is spliced at that position |
| `sqlparser_select_set_targets_sql()` | replaces the full SELECT output list |
| `sqlparser_select_insert_target_sql()` | inserts one output target |
| `sqlparser_select_delete_target()` | deletes one output target |

`target_list_index` distinguishes multiple `SelectStmt` nodes in one statement,
such as subqueries, CTEs, or set-operation branches.

### UPDATE and WHERE

| Function | Summary |
| --- | --- |
| `sqlparser_update_assignment_count()` | returns the number of `SET` assignments |
| `sqlparser_update_assignment()` | reads one assignment |
| `sqlparser_update_set_assignment_literal()` | rewrites an assignment right-hand literal or bind to a literal |
| `sqlparser_update_assignment_sql()` | reads an assignment right-hand SQL |
| `sqlparser_update_set_assignment_sql()` | rewrites an assignment right-hand SQL |
| `sqlparser_update_insert_assignment_sql()` | inserts a full `SET` assignment |
| `sqlparser_update_delete_assignment()` | deletes one `SET` assignment |
| `sqlparser_update_set_assignment_full_sql()` | replaces a full `SET` assignment |
| `sqlparser_statement_where_literal_count()` | returns the number of WHERE literals |
| `sqlparser_statement_where_literal()` | reads one WHERE literal |
| `sqlparser_statement_where_set_literal()` | rewrites one WHERE literal |
| `sqlparser_statement_where_count()` | returns writable WHERE slot count |
| `sqlparser_statement_where_sql()` | reads one WHERE condition SQL |
| `sqlparser_statement_set_where_sql()` | sets or replaces one WHERE condition SQL |
| `sqlparser_statement_append_where_sql()` | appends one WHERE condition with `AND` or `OR` |

### Generic Clauses

| Function | Summary |
| --- | --- |
| `sqlparser_statement_clause_count()` | returns writable statement-level clause count |
| `sqlparser_statement_clause()` | reads one clause view |
| `sqlparser_statement_clause_sql()` | reads one clause SQL |
| `sqlparser_statement_set_clause_sql()` | sets or replaces one clause SQL |
| `sqlparser_statement_append_clause_condition()` | appends a condition to a `where` clause |
| `sqlparser_clause_sql()` | renders SQL from `sqlparser_clause_view_t` |

Generic clause APIs are for structural rewrites. Field, value, and lineage
attribution is read through `query_graph`.

## Selector APIs

A selector represents a readable or writable target as a stable text path or a
structured selector object.

Common selector forms:

```text
stmt[0].relation[0]
stmt[0].name[3]
stmt[0].value[4]
stmt[0].literal[1]
stmt[0].where_literal[0]
stmt[0].clause[0]
stmt[0].assignment[0]
stmt[0].assignment[1][0]
stmt[0].merge_assignment[1][0]
stmt[0].merge_assignment[2][1][0]
stmt[0].merge_branch_condition[1]
stmt[0].merge_branch_condition[2][1]
stmt[0].merge_delete_condition[1]
stmt[0].merge_delete_condition[2][1]
stmt[0].merge_insert_column[1][2]
stmt[0].merge_insert_column[2][1][2]
stmt[0].merge_insert_cell[1][2]
stmt[0].merge_insert_cell[2][1][2]
stmt[0].insert_cell[1][2]
stmt[0].insert_branch_columns[0]
stmt[0].insert_branch_columns[2][1]
stmt[0].insert_branch_condition[0]
stmt[0].select_targets[0]
stmt[0].select_target[0][1]
stmt[0].dml_result_targets[0][0]
stmt[0].dml_result_target[0][0][1]
stmt[0].dml_result_sink[0][0]
stmt[0].dml_result_sink_columns[0][0]
stmt[0].dml_result_sink_column[0][0][1]
```

`stmt[S].assignment[A]` addresses assignment `A` in a root `UPDATE` or the
conflict-update list of a root `INSERT`, including PostgreSQL
`ON CONFLICT DO UPDATE` and MySQL `ON DUPLICATE KEY UPDATE`. A nested `UPDATE`
uses `stmt[S].assignment[D][A]`, where
`D` is the zero-based DML ordinal within the statement and `A` is the
zero-based assignment ordinal within that list. For a parsed
`SQLPARSER_SELECTOR_KIND_ASSIGNMENT`, the root form has `row_index = 0`; the
nested form stores `D + 1` in `row_index`, and `item_index` stores `A`. The
one-based encoding distinguishes nested DML ordinal zero from the root form.
A matched UPDATE action in the root MERGE uses
`stmt[S].merge_assignment[W][A]`; a nested MERGE uses
`stmt[S].merge_assignment[D][W][A]`. `W` is the absolute zero-based ordinal
across all `WHEN` clauses in the target MERGE, not an ordinal renumbered over
UPDATE actions, and `A` is the
zero-based assignment ordinal within that UPDATE branch. `W` must identify a
`WHEN MATCHED ... THEN UPDATE` clause. The selector kind is
`SQLPARSER_SELECTOR_KIND_MERGE_ASSIGNMENT`. A root MERGE has `row_index = 0`;
for a nested MERGE, `row_index` stores `D`. `item_index` stores `W`, and
`column_index` stores `A`.

A MERGE branch condition uses `stmt[S].merge_branch_condition[W]`; a nested
MERGE uses `stmt[S].merge_branch_condition[D][W]`. Its kind is
`SQLPARSER_SELECTOR_KIND_MERGE_BRANCH_CONDITION`, and `D` and `W` have the
same meanings as in a MERGE assignment selector. An unconditional branch has
no condition selector.

An attached `DELETE WHERE` predicate on an Oracle/Dameng matched UPDATE branch
uses `stmt[S].merge_delete_condition[W]`; a nested MERGE uses
`stmt[S].merge_delete_condition[D][W]`. Its kind is
`SQLPARSER_SELECTOR_KIND_MERGE_DELETE_CONDITION = 25`, with the same `D` and
`W` meanings as a MERGE assignment selector. This selector addresses an
attached delete predicate on the same UPDATE action, not an independent DELETE
branch. PostgreSQL and SQL Server `WHEN MATCHED ... THEN DELETE` actions remain
independent MERGE branches with `merge_action_kind = delete`.

`sqlparser_selector_clause_sql()` returns the predicate expression without
the `DELETE WHERE` keywords. `sqlparser_selector_set_clause_sql()` and
`SQLPARSER_PATCH_REPLACE` likewise accept a predicate expression without a
`WHERE` keyword.

A target column in a MERGE INSERT action uses
`stmt[S].merge_insert_column[W][C]`, and a complete VALUES cell uses
`stmt[S].merge_insert_cell[W][C]`. Their kinds are
`SQLPARSER_SELECTOR_KIND_MERGE_INSERT_COLUMN` and
`SQLPARSER_SELECTOR_KIND_MERGE_INSERT_CELL`, respectively. The nested-MERGE
forms are
`stmt[S].merge_insert_column[D][W][C]` and
`stmt[S].merge_insert_cell[D][W][C]`. An INSERT action with VALUES uses
`SQLPARSER_SELECTOR_KIND_INSERT_BRANCH_COLUMNS` for its target-list selector,
with the text form
`stmt[S].insert_branch_columns[W]`, or
`stmt[S].insert_branch_columns[D][W]` for a nested MERGE. `D` and `W` have the
same meanings as in MERGE assignment selectors, and `C` is the zero-based
column ordinal in the INSERT action. A parsed root-MERGE selector has
`row_index = 0`; for a nested MERGE, `row_index` stores `D`. `item_index`
stores `W`, and `column_index` stores `C` for an individual item. When the
target-column list is omitted, no individual-column selector is exposed, but
an action with VALUES still exposes its cell selectors and target-list
selector. The latter can materialize the target-column list or add a VALUES
cell independently. An `INSERT DEFAULT VALUES` action with an omitted target
list has zero columns and zero rows and exposes none of these selectors; an
explicit-list DEFAULT VALUES action may still expose its existing individual
column and target-list selectors.

`sqlparser_selector_update_assignment()`,
`sqlparser_selector_update_assignment_sql()`, the
`sqlparser_selector_set_update_assignment_*()` and
`sqlparser_selector_insert_update_assignment_*()` families, and
`sqlparser_selector_delete_update_assignment()` accept both `assignment` and
`merge_assignment` selectors.

### Selector Parse and Read

| Function | Summary |
| --- | --- |
| `sqlparser_selector_parse()` | parses text into `sqlparser_selector_t` |
| `sqlparser_selector_format()` | formats `sqlparser_selector_t` as text |
| `sqlparser_selector_relation()` | reads a relation |
| `sqlparser_selector_name()` | reads a name atom |
| `sqlparser_selector_literal()` | reads a literal |
| `sqlparser_selector_where_literal()` | reads a WHERE literal |
| `sqlparser_selector_where_sql()` | reads WHERE condition SQL |
| `sqlparser_selector_clause()` | reads a generic clause view |
| `sqlparser_selector_clause_sql()` | reads generic clause SQL, Oracle/Dameng `INSERT ALL/FIRST` branch-condition SQL, MERGE branch-condition SQL, and MERGE attached-delete predicate SQL |
| `sqlparser_selector_update_assignment()` | reads an assignment |
| `sqlparser_selector_update_assignment_sql()` | reads assignment right-hand SQL |
| `sqlparser_selector_insert_cell_literal()` | reads INSERT cell literal |
| `sqlparser_selector_insert_cell_sql()` | reads INSERT cell right-hand SQL |
| `sqlparser_selector_select_target_sql()` | reads SELECT output target SQL |

### Selector Rewrite

| Function | Summary |
| --- | --- |
| `sqlparser_selector_set_relation_name()` | rewrites a relation name using the generic relation-binding rules |
| `sqlparser_selector_set_name()` | rewrites a name atom |
| `sqlparser_selector_set_literal()` | rewrites a literal |
| `sqlparser_selector_set_where_literal()` | rewrites a WHERE literal |
| `sqlparser_selector_set_where_sql()` | sets or replaces WHERE condition SQL |
| `sqlparser_selector_append_where_sql()` | appends a WHERE condition |
| `sqlparser_selector_set_clause_sql()` | sets or replaces a generic clause, MERGE branch condition, or MERGE attached-delete condition |
| `sqlparser_selector_append_clause_condition()` | appends a condition to a `where` clause |
| `sqlparser_selector_set_update_assignment_literal()` | rewrites assignment right-hand literal or bind to a literal |
| `sqlparser_selector_set_update_assignment_sql()` | rewrites assignment right-hand SQL |
| `sqlparser_selector_insert_update_assignment_sql()` | inserts a full `SET` assignment |
| `sqlparser_selector_insert_update_assignment_from_assignment_value()` | inserts a `SET` assignment from a structured target and a cloned assignment value |
| `sqlparser_selector_delete_update_assignment()` | deletes a `SET` assignment |
| `sqlparser_selector_set_update_assignment_full_sql()` | replaces a full `SET` assignment |
| `sqlparser_selector_set_insert_cell_literal()` | rewrites INSERT cell literal |
| `sqlparser_selector_set_insert_cell_sql()` | rewrites INSERT cell right-hand SQL |
| `sqlparser_selector_set_select_target_sql()` | replaces one SELECT output position with complete target SQL; the previous target alias is not inherited; a multi-target fragment is spliced at that position |
| `sqlparser_selector_set_select_targets_sql()` | rewrites a full SELECT output list |
| `sqlparser_selector_replace_select_target_with_columns()` | replaces one SELECT output target with structured column targets |

### Structured SQL Fragment Rewrite

`sqlparser_apply_patch()` is the recommended mutation gateway. Existing
statement, selector, and structured convenience mutation functions remain
available and retain their public argument validation. After conversion to a
patch, they share the destructive failure lifecycle, handle-generation updates,
and derived-cache invalidation rules. Argument checks performed before that
conversion are not a promise that all convenience-API errors destroy the handle;
callers should still stop and destroy after any mutation error.

Structured rewrite APIs use selectors to locate their targets, render
`sqlparser_identifier_path_view_t` values and other structured inputs for the
handle dialect, then apply them through the same in-place patch path. When an
existing assignment value is reused, its value is copied from the current
sequential state; this does not create a whole-handle rollback copy. Callers
provide identifier parts and source selectors;
they do not build SQL fragments or pass quote characters.

`sqlparser_selector_insert_update_assignment_from_assignment_value()` inserts a
new assignment into a root or nested `UPDATE`, a root `INSERT` conflict-update
list, or a MERGE matched UPDATE action.
It clones the right-hand value of the assignment pointed to by
`source_assignment_selector` and uses `target` as the new assignment left
side. Both the insertion selector and the source selector can use either
`assignment` or `merge_assignment`. Both selectors must address the same
statement; otherwise the function returns `SQLPARSER_STATUS_UNSUPPORTED`:

```c
const char *backup_parts[] = {"phone_backup"};
sqlparser_identifier_path_view_t target;
sqlparser_selector_t insert_selector;
sqlparser_selector_t source_selector;

target.parts = backup_parts;
target.part_count = 1;

sqlparser_selector_parse("stmt[0].assignment[0]", &insert_selector, &err);
sqlparser_selector_parse("stmt[0].assignment[0]", &source_selector, &err);
sqlparser_selector_insert_update_assignment_from_assignment_value(
    handle,
    &insert_selector,
    &target,
    &source_selector,
    &err);
```

`sqlparser_update_set_assignment_literal()` and
`sqlparser_selector_set_update_assignment_literal()` replace only the
assignment right-hand value and keep the target column unchanged. A literal or
bind right-hand value can be replaced with `sqlparser_literal_value_t`;
function calls, operator expressions, field references, `DEFAULT`, and
subqueries return `SQLPARSER_STATUS_UNSUPPORTED`.

`sqlparser_selector_replace_select_target_with_columns()` replaces one SELECT
output target with multiple structured column targets. It is intended for
replacing `*` or `alias.*` with a caller-provided column list:

```c
const char *id_parts[] = {"u", "id"};
const char *name_parts[] = {"u", "name"};
sqlparser_identifier_path_view_t columns[2];
sqlparser_selector_t target_selector;

columns[0].parts = id_parts;
columns[0].part_count = 2;
columns[1].parts = name_parts;
columns[1].part_count = 2;

sqlparser_selector_parse("stmt[0].select_target[0][0]", &target_selector, &err);
sqlparser_selector_replace_select_target_with_columns(
    handle,
    &target_selector,
    columns,
    2,
    &err);
```

The input arrays are borrowed views. The library does not store caller pointers
inside the handle. Mutation failures do not guarantee preservation of the
original state; stop and destroy the handle after an error.

## query_graph C Traversal

`query_graph` provides structured access to query blocks, DDL relations, query
relations, output targets, field references, predicates, DML writes, session
state, and bound values.

### Entry Point

```c
sqlparser_status_t sqlparser_statement_query_graph(
    const sqlparser_handle_t *handle,
    size_t statement_index,
    sqlparser_query_graph_view_t *out_graph,
    sqlparser_error_t *out_error);
```

`sqlparser_query_graph_view_t` contains statement-local counts and root block
information. It does not own memory. Every nonempty apply, failed deparse, or
handle destruction invalidates it; only a successful empty patch list preserves
it across apply. Do not dereference old view pointers after invalidation.

### Read Functions

| Function | Summary |
| --- | --- |
| `sqlparser_query_graph_span_index_at()` | reads the Nth global index from a span |
| `sqlparser_query_graph_block_at()` | reads a graph block |
| `sqlparser_query_graph_relation_at()` | reads a relation |
| `sqlparser_query_graph_target_at()` | reads a SELECT target |
| `sqlparser_query_graph_field_at()` | reads a field occurrence |
| `sqlparser_query_graph_value_at()` | reads a query graph value |
| `sqlparser_query_graph_expression_count()` | reads the predicate-RHS expression count for the statement |
| `sqlparser_query_graph_expression_at()` | reads a predicate-RHS expression |
| `sqlparser_query_graph_expression_argument_count()` | reads the function-argument count for the statement |
| `sqlparser_query_graph_expression_argument_at()` | reads a function argument |
| `sqlparser_query_graph_set_at()` | reads a set-operation node |
| `sqlparser_query_graph_predicate_at()` | reads a WHERE, ON, HAVING, START WITH, or CONNECT BY predicate node |
| `sqlparser_query_graph_predicate_right_expression()` | reads the optional RHS-expression index linked to a predicate |
| `sqlparser_query_graph_session()` | reads the statement session-state action |
| `sqlparser_query_graph_session_item_at()` | reads a session-state target |
| `sqlparser_query_graph_session_value_at()` | reads a session-state value |
| `sqlparser_query_graph_dml()` | reads DML index 0 for the current statement |
| `sqlparser_query_graph_dml_count()` | reads the DML count for the current statement |
| `sqlparser_query_graph_dml_at()` | reads a DML by zero-based index |
| `sqlparser_query_graph_dml_parent()` | reads the parent DML index for a nested DML |
| `sqlparser_query_graph_dml_result_count()` | reads the result-channel count for a DML |
| `sqlparser_query_graph_dml_result_at()` | reads a result channel for a DML |
| `sqlparser_query_graph_dml_reference_at()` | reads a field-source relation from a result channel |
| `sqlparser_query_graph_dml_branch_at()` | reads a DML branch, including an Oracle/Dameng multi-table INSERT branch or a MERGE `WHEN` branch |
| `sqlparser_query_graph_merge_branch_detail()` | reads a MERGE branch action, match kind, and branch-assignment span; returns `SQLPARSER_STATUS_UNSUPPORTED` for a non-MERGE branch |
| `sqlparser_query_graph_dml_column_at()` | reads one INSERT target column |
| `sqlparser_query_graph_dml_cell_at()` | reads one INSERT VALUES cell |
| `sqlparser_query_graph_dml_assignment_at()` | reads one UPDATE/MERGE assignment |

### Main Structs

| Struct | Meaning |
| --- | --- |
| `sqlparser_graph_block_t` | graph block with relation, target, and predicate spans; the public value of `SQLPARSER_GRAPH_BLOCK_DDL` is `7` |
| `sqlparser_graph_relation_t` | DDL target/reference or base, derived, CTE, or dual relation visible in SQL; `ddl_role` identifies a direct DDL relation, while the five quoted-identifier fields report delimiter state for the database, schema, object name, relation alias, and database link |
| `sqlparser_graph_target_t` | query or DML-result output target; `output_quoted_identifier` reports delimiter state for the token represented by `output_name` |
| `sqlparser_graph_field_t` | field-reference occurrence visible in SQL; `quoted_identifier` reports an explicit supported delimiter on the column-name token, while `pseudo` / `prior` report hierarchical occurrence semantics |
| `sqlparser_graph_value_t` | literal, bind, default, expression, or field value in the query graph |
| `sqlparser_graph_expression_t` | WHERE, ON, or HAVING RHS function/opaque expression; a function exposes an ordered argument span plus whole-expression and argument-list selectors |
| `sqlparser_graph_expression_argument_t` | literal, bind, field, or nested-expression function argument with an argument selector |
| `sqlparser_graph_set_t` | `UNION`, `UNION ALL`, `INTERSECT`, or `EXCEPT/MINUS` branches |
| `sqlparser_graph_predicate_t` | comparison, boolean, EXISTS, or expression predicate from WHERE, ON, HAVING, START WITH, or CONNECT BY; `nocycle` marks the CONNECT BY root predicate |
| `sqlparser_graph_session_t` | statement session-state action and item count |
| `sqlparser_graph_session_item_t` | session-state scope, target, and value span |
| `sqlparser_graph_session_value_t` | session-state identifier, keyword, literal, bind, or expression value |
| `sqlparser_graph_dml_t` | INSERT, UPDATE, DELETE, or MERGE write shape |
| `sqlparser_graph_dml_result_t` | DML result channel, output block, optional relation and columns for a relation-backed sink, and a field-reference span |
| `sqlparser_graph_dml_reference_t` | one result-target reference to a target-row or source-relation field |
| `sqlparser_graph_dml_branch_t` | common DML-branch shape with target relation, target columns, rows, branch condition, optional MERGE attached-delete condition, and branch ordinal |
| `sqlparser_graph_dml_column_t` | target column for INSERT or a relation-backed DML result sink; `quoted_identifier` reports delimiter state for the token represented by `column_name` |
| `sqlparser_graph_dml_cell_t` | INSERT VALUES cell; Oracle/Dameng multi-table INSERT cells can link to trailing source-query output through `source_target_index` |
| `sqlparser_graph_dml_assignment_t` | UPDATE/MERGE assignment |

### Attribution Rules

- The public value of `SQLPARSER_GRAPH_BLOCK_DDL` is `7`, and
  `sqlparser_graph_block_kind_name(SQLPARSER_GRAPH_BLOCK_DDL)` returns `ddl`.
  The public values of `sqlparser_graph_ddl_relation_role_t` are
  `SQLPARSER_GRAPH_DDL_RELATION_UNKNOWN = 0`,
  `SQLPARSER_GRAPH_DDL_RELATION_TARGET = 1`, and
  `SQLPARSER_GRAPH_DDL_RELATION_REFERENCE = 2`.
  `sqlparser_graph_ddl_relation_role_name()` returns `unknown`, `target`, and
  `reference`, respectively, and is exported as a public API.
- `sqlparser_graph_relation_t.ddl_role` has C type `unsigned char`. Only a
  relation represented directly by a DDL node in a DDL block uses `TARGET` or
  `REFERENCE`. Ordinary query/DML relations and source-query relations in a
  query-backed DDL use `UNKNOWN`.
- `sqlparser_graph_relation_t.database_quoted_identifier`,
  `schema_quoted_identifier`, `quoted_identifier`, `alias_quoted_identifier`,
  and `link_quoted_identifier` apply only to `database_name`, `schema_name`,
  `object_name`, `alias_name`, and `link_name`, respectively. The first two
  fields and `link_quoted_identifier` have C type `unsigned char`. The existing
  object-name and alias field semantics are unchanged.
- `sqlparser_graph_field_t.quoted_identifier` still applies only to the field
  occurrence's `column_name`, and
  `sqlparser_graph_target_t.output_quoted_identifier` still applies to
  `output_name`. An explicit output alias is authoritative and the target flag
  describes its token. Without an explicit alias, a name inherited from a
  direct field describes that field token. The target flag is `0` in other
  cases.
- `sqlparser_graph_dml_column_t.quoted_identifier` has C type `int` and applies
  only to a target `column_name`. The field is used for target columns in
  regular INSERT, MERGE INSERT branches, Oracle, Dameng, Vastbase-Oracle, and
  KingbaseES-Oracle `INSERT ALL/FIRST` branches, and relation-backed SQL Server `OUTPUT ... INTO`
  sinks.
- Each flag above is `1` only when its exact source token uses `"..."`, MySQL
  backticks, or SQL Server `[...]`; it is `0` otherwise and does not classify
  the delimiter kind. PostgreSQL `U&"..."`, ordinary single-quoted strings,
  and quote styles generated internally by the parser do not set these flags.
- The five relation-component flags cover direct DDL relations, ordinary
  SELECT/INSERT/UPDATE/DELETE and MERGE relations, multi-table INSERT branch
  targets, relation-backed DML result sinks, and remote objects. For Oracle,
  Dameng, Vastbase-Oracle, and KingbaseES-Oracle, an `INSERT ALL ... INTO ...@link` branch target
  relation fully projects `object_name`, `link_name`, and their corresponding
  delimiter flags.
- These scalar fields introduce no independently allocated object that callers
  must release; query graph ownership and lifetime rules are unchanged.
- On x86_64 and AArch64 64-bit layouts, the three segmented relation quote
  flags occupy existing padding in the 2.16.8
  `sqlparser_graph_relation_t`, and `ddl_role` occupies the final padding byte
  left in the 2.16.9 struct. The relation `sizeof` and every old field offset
  remain unchanged. `sqlparser_graph_dml_column_t.quoted_identifier` likewise
  occupies existing tail padding in that struct. This statement does not apply
  to 32-bit layouts and is not a claim of unchanged ABI on every platform.
- `sqlparser_graph_relation_t.link_name` reports the database link for remote
  object references. It is `NULL` when the SQL has no database link.
- `relations[].source_block_index` links a derived table, CTE, or query-backed
  DDL target to its source block.
- A CTE definition is built once. Multiple references share its
  `source_block_index`, and an unreferenced CTE definition remains present in
  the graph.
- When a CTE has an explicit column-name list and its `source_block` itself owns
  directly enumerable targets, names override those targets' `output_name` and
  `output_quoted_identifier` by ordinal. A shorter PostgreSQL list overrides
  only the corresponding prefix, and repeated CTE references share the single
  overlaid source block. DML `source_target` resolution uses the overlaid names.
- SET/recursive CTE branch targets retain their own output names, and stars are
  neither expanded nor assigned guessed ordinals. The overlay adds no selector,
  field, allocation, or ownership rule.
- `targets[].star_relations` reports the relation indexes covered by `*` or
  `alias.*`.
- `targets[].source_block_index` links star or subquery targets to their source
  block.
- `sets[].branch_blocks` reports set-operation branches.
- `predicates[]` represents the predicate tree for `WHERE`, `ON`, `HAVING`,
  `START WITH`, and `CONNECT BY`;
  the `children` span reports child predicates for `AND`, `OR`, and `NOT`.
- For a direct-field `IN (SELECT ...)` predicate, `has_source_block = 1`
  and `source_block_index` identifies the RHS query entry block (`source_block`
  in View JSON). Read its ordered `targets` and reuse their field, value, and
  selector information. `NOT IN` retains a `NOT` parent with the link on its
  `IN` child. Other predicates have `has_source_block = 0`; star expansion and
  per-column row comparisons are not inferred. These fields are returned by
  the existing `sqlparser_query_graph_predicate_at()` function; callers must
  recompile against the updated header.
- Hierarchical queries reuse `fields[]`, `values[]`, and `predicates[]`.
  Occurrences in `START WITH` and `CONNECT BY` use
  `SQLPARSER_CLAUSE_KIND_START_WITH` and `SQLPARSER_CLAUSE_KIND_CONNECT_BY`.
  Condition-related occurrences in one SELECT are built in the semantic order
  `WHERE`, `START WITH`, `CONNECT BY`, `GROUP BY` / `HAVING`, window clauses,
  then `ORDER BY`. Selectors still come from generic AST descriptor traversal;
  callers must treat them as opaque locator paths and must not derive their
  indexes from source clause order.
- In a query block that contains `CONNECT BY`, unquoted `LEVEL`,
  `CONNECT_BY_ISLEAF`, and `CONNECT_BY_ISCYCLE` occurrences set
  `sqlparser_graph_field_t.pseudo = 1` and have no relation. A corresponding
  SELECT pseudo target points back through `field_index`. Delimited `"LEVEL"`
  and blocks without `CONNECT BY` retain ordinary field semantics, and nested
  SELECT blocks do not inherit the outer hierarchy context.
- `PRIOR` transparently marks every field occurrence in its operand through
  `sqlparser_graph_field_t.prior = 1` and is valid only in the current
  `CONNECT BY` condition. A `CONNECT_BY_ROOT` SELECT target remains
  `SQLPARSER_GRAPH_TARGET_EXPRESSION`; its underlying field has one
  `target_path` entry with `kind = "operator"`, `name = "CONNECT_BY_ROOT"`,
  and `arg_index = 0`.
- `CONNECT BY NOCYCLE` sets `sqlparser_graph_predicate_t.nocycle = 1` on the
  CONNECT BY root predicate. This capability adds no hierarchy-specific
  object, selector, patch kind, or public function. Field, value, relation,
  and SELECT-target rewrites continue to use existing selectors and patch
  kinds.
- A `field = literal/bind` predicate is represented by
  `left_field_index + value_index`. A `field = field` predicate is represented
  by `left_field_index + right_field_index`, with a `values[]` entry whose kind
  is `SQLPARSER_GRAPH_VALUE_FIELD` for the right-side source field.
- If a field reference cannot be uniquely attributed from SQL text alone,
  `has_relation` is `0` and `candidate_relations` lists relation candidates in
  the current scope.
- `sqlparser_graph_dml_t.insert_mode` distinguishes `VALUES`, `SELECT`,
  `INSERT ALL`, `INSERT FIRST`, MySQL `INSERT ... SET`, and the MySQL `REPLACE`
  `VALUES`, `SELECT`, and `SET` forms.
- A MySQL, Vastbase-MySQL, or KingbaseES-MySQL multi-target UPDATE sets
  `sqlparser_graph_dml_t.has_target_relation = 0`; each assignment's
  `target_field_index` identifies a target field with its own relation. A
  Dameng multi-table UPDATE always has one write target and sets
  `has_target_relation = 1`.
- `sqlparser_query_graph_dml_count()` and `sqlparser_query_graph_dml_at()`
  traverse every DML node in one statement. `sqlparser_query_graph_dml()` is a
  compatibility shorthand for index 0. Multiple parentless DML nodes can
  coexist; use `sqlparser_query_graph_dml_parent()` to distinguish roots from
  nested nodes.
- `sqlparser_query_graph_dml_parent()` reports nested DML parentage. A DML
  without a parent returns `out_has_parent = 0`.
- `sqlparser_graph_dml_result_t.kind` distinguishes client and sink channels.
  A sink can be received by a relation or a host bind. Only a relation-backed
  sink sets `has_sink_relation = 1` and uses `sink_relation_index` and optional
  `sink_columns` to identify its destination.
- A host-bind sink has no relation association. Its corresponding
  `sqlparser_graph_target_t` sets `has_sink_value = 1`, making
  `sink_value_index` valid for `sqlparser_query_graph_value_at()`. The existing
  `selector` on that `sqlparser_graph_value_t` can be used with
  `SQLPARSER_PATCH_REPLACE`; no new selector kind is introduced.
- Read indexes from `sqlparser_graph_dml_result_t.references` with
  `sqlparser_query_graph_span_index_at()`, then pass each index to
  `sqlparser_query_graph_dml_reference_at()`. Each reference links one result
  target to a `target_before`, `target_after`, or `source` field origin.
- DML result targets use `stmt[S].dml_result_target[D][C][T]`. The target list,
  sink relation, sink-column list, and individual sink columns use
  `dml_result_targets`, `dml_result_sink`, `dml_result_sink_columns`, and
  `dml_result_sink_column`, respectively.
- `sqlparser_graph_dml_t.branches` is used by Oracle/Dameng multi-table INSERT
  and MERGE. Each branch owns its target relation, target columns, rows, branch
  kind, and optional condition selector. The condition selector can be passed
  to `sqlparser_selector_clause_sql()` to read the original predicate SQL. An
  Oracle/Dameng matched UPDATE branch can additionally set
  `has_delete_condition_selector = 1` and expose `delete_condition_selector`
  for an attached `DELETE WHERE` predicate on that same UPDATE action.
- For a successfully parsed MERGE, each `WHEN` clause has one branch whose `ordinal` is the absolute
  zero-based ordinal across all `WHEN` clauses. Read its action, match kind,
  and assignment span with `sqlparser_query_graph_merge_branch_detail()`. An
  INSERT cell uses that absolute `WHEN` ordinal as `row_index` and its
  zero-based VALUES position as `column_ordinal`; when the target column list
  is omitted, `target_columns` can be empty while `rows` is nonempty. An UPDATE
  assignment appears in both the parent DML assignment span and the branch
  detail assignment span, with both spans referencing the same assignment
  index. DELETE and NOTHING actions carry no target columns, rows, or
  assignments.
- For an Oracle/Dameng multi-table INSERT branch cell that directly references an
  output field from the trailing source query, `sqlparser_graph_dml_cell_t.kind`
  is `SQLPARSER_GRAPH_VALUE_FIELD`, and
  `has_source_target/source_target_index` points to the related `targets[]`
  entry.
- If an `UPDATE` or `MERGE` assignment right-hand side is a direct field
  reference, `sqlparser_graph_dml_assignment_t.value_kind` is
  `SQLPARSER_GRAPH_VALUE_FIELD` and `has_source_field/source_field_index`
  points to the source field. If that source field uniquely matches a derived
  source-query output, `has_source_target/source_target_index` is set as well.
- The `rhs_fields`, `rhs_values`, and `rhs_blocks` spans are used only when
  `sqlparser_graph_dml_assignment_t.value_kind` is
  `SQLPARSER_GRAPH_VALUE_EXPRESSION`. `rhs_fields` and `rhs_values` own field
  and value occurrences from the right-hand expression in the current
  assignment block. `rhs_blocks` owns entry blocks for subqueries reachable
  from that expression without crossing another subquery boundary. Read every
  span index with `sqlparser_query_graph_span_index_at()`, then pass it to
  `sqlparser_query_graph_field_at()`, `sqlparser_query_graph_value_at()`, or
  `sqlparser_query_graph_block_at()` as appropriate. Traverse an entry block
  to reach the subquery's internal semantics.
- For `SQLPARSER_GRAPH_VALUE_FIELD`, `SQLPARSER_GRAPH_VALUE_LITERAL`,
  `SQLPARSER_GRAPH_VALUE_BIND`, and `SQLPARSER_GRAPH_VALUE_DEFAULT`, the
  assignment retains its existing payload and all three `rhs_*` spans have a
  `count` of `0`.
- `values[]` contains application-side values associated with fields or SELECT
  targets, together with literal, bind, and default occurrences owned by
  `rhs_values` for a compound DML assignment. A value owned only through
  `rhs_values` need not have an associated field. `LIMIT/OFFSET`, `ROWNUM`, and
  other pagination or pseudo-column binds remain excluded.
- `sqlparser_graph_value_t.field_match_kind` is meaningful only when
  `has_field` is true. It distinguishes direct-field predicates such as
  `secret = ?` from expression-field predicates such as `UPPER(secret) = ?`.
- `sqlparser_graph_value_t.operator_kind` is a structured classification based
  on the normalized operator. Callers can use
  `sqlparser_graph_value_is_like_pattern()` or the enum value to check
  pattern-match semantics without comparing `operator_name` strings.
- If the field side contains multiple attributable fields, each field gets a
  separate `expression_field` value relation.
- For a predicate whose value side is a function, cast, operator, array, row,
  or CASE expression, the related field value uses
  `SQLPARSER_GRAPH_VALUE_EXPRESSION`; inner binds and literals from that
  predicate expression are not exposed as direct values. This restriction does
  not apply to a compound DML assignment right-hand expression, whose inner
  values are owned through `rhs_values`.
- When `LIKE`, `NOT LIKE`, `ILIKE`, or `NOT ILIKE` has an explicit `ESCAPE`,
  the pattern `sqlparser_graph_value_t.like_escape` stores the escape shape.
  Without an explicit `ESCAPE`, the kind is `SQLPARSER_GRAPH_LIKE_ESCAPE_NONE`.
  Deparse output keeps the public SQL form, for example
  `LIKE pattern ESCAPE escape`.

### DDL Relations

- Supported DDL uses `SQLPARSER_GRAPH_BLOCK_DDL = 7`. Its canonical root block
  is block `0`. Direct DDL relations belong to that block, with targets before
  references. Peer targets/references retain source order, but callers must use
  `ddl_role` rather than infer a role from an array position.
- Direct projection dispatches `CreateStmt`, `CreateForeignTableStmt`,
  `AlterTableStmt`, `IndexStmt`, `TruncateStmt`, relation-kind `RenameStmt`,
  and relation-kind `DropStmt`.
  Query-backed projection dispatches `ViewStmt`, `CreateTableAsStmt`, and a
  `SelectStmt` with an `INTO` relation for the specified dialects. Only dialect
  syntax successfully parsed into these nodes enters this contract; it does
  not imply that every dialect accepts every SQL surface listed below.
- `CREATE TABLE` and `CREATE FOREIGN TABLE` mark the created object as
  `TARGET`. Column-level and table-level foreign keys, `LIKE`, and `INHERITS`
  relations are `REFERENCE`.
  `ALTER TABLE` and `ALTER FOREIGN TABLE` mark the altered object as `TARGET`;
  foreign keys and supported `ATTACH PARTITION`/`DETACH PARTITION` objects are
  `REFERENCE`.
- `CREATE INDEX ... ON relation` marks only the relation after `ON` as
  `TARGET`; the index name is not a relation. `TRUNCATE` marks every relation
  as `TARGET`. A relation-kind `RENAME` projects only the old object; the new
  name is not represented as a second relation.
- `DROP TABLE`, `DROP VIEW`, `DROP MATERIALIZED VIEW`, and `DROP FOREIGN TABLE`
  mark every direct object as `TARGET`. The Drop AST uses object-name lists
  rather than writable relation nodes, so these relations have no selector;
  quoted flags are still derived from the exact token for each name segment.
- `CREATE VIEW`, `CREATE TABLE AS`, `CREATE MATERIALIZED VIEW`, and
  `SELECT ... INTO` for PostgreSQL, Vastbase-PostgreSQL, KingbaseES-PostgreSQL,
  SQL Server, Vastbase-SQL Server, and KingbaseES-SQLServer use a query-backed DDL shape. Block `0` is the DDL
  root; its target relation is `TARGET` and points to source query entry block
  `1` through `source_block_index`. Source SELECT relations keep ordinary query
  semantics with `ddl_role = UNKNOWN` and belong to the source block or one of
  its descendant blocks.
- Non-relation DDL such as `CREATE SCHEMA`, `CREATE SEQUENCE`,
  `CREATE SYNONYM`, and `DROP INDEX` does not produce a DDL relation. A dialect raw
  surface enters this projection only when it is normalized into one of the
  supported nodes above. Oracle, Dameng, Vastbase-Oracle, and KingbaseES-Oracle
  `SELECT ... INTO` remains an ordinary SELECT; `INTO` does not create a relation.
- A DDL target/reference with a relation selector continues to support the
  existing `SQLPARSER_PATCH_REPLACE`. After a successful patch, quote flags,
  name segments, DDL role, and source block are rebuilt in the new generation;
  old graph views become stale, and independently parsed handles remain
  independent. Drop relations have no selector and cannot be patched directly
  through this projection.
- Strings, spans, and structs in a DDL graph remain owned by the handle and
  must not be freed by the caller. No ownership or lifetime rule is added.

### Session State

Supported database, schema, role, identity, transaction-characteristic, and
session-parameter statements are projected into
`sqlparser_graph_session_t`. When the current statement has no available
session projection, `sqlparser_query_graph_session()` returns success with
action `SQLPARSER_GRAPH_SESSION_ACTION_UNKNOWN` and `item_count = 0`.

When `sqlparser_graph_session_value_t.kind` is
`SQLPARSER_GRAPH_SESSION_VALUE_IDENTIFIER`, `literal.quoted_identifier` uses
the same exact-token rule to report delimiter presence. Ordinary single-quoted
strings and quote styles generated internally for dialect compatibility do not
set the flag. Query-graph strings and structures remain owned by the handle and
must not be freed by the caller.

```c
sqlparser_query_graph_view_t graph;
sqlparser_graph_session_t session;
sqlparser_graph_session_item_t item;
sqlparser_graph_session_value_t value;
size_t item_index;
size_t value_index;

sqlparser_statement_query_graph(handle, 0, &graph, &err);
sqlparser_query_graph_session(&graph, &session, &err);

for (item_index = 0; item_index < session.item_count; item_index++) {
    sqlparser_query_graph_session_item_at(
        &graph, item_index, &item, &err);

    for (value_index = 0; value_index < item.value_count; value_index++) {
        sqlparser_query_graph_session_value_at(
            &graph, item.value_offset + value_index, &value, &err);
    }
}
```

`action` reports operations such as `set`, `reset`, `switch`, and `discard`.
An item's `scope` is `session`, `local`, or `transaction`; `target_kind`
identifies targets such as a parameter, database, schema, or role. `name` can
be an explicit SQL name or a canonical semantic name such as `timezone` or
`search_path`; it is `NULL` when unavailable, and a canonical name need not
appear verbatim in the SQL.

Each value can also carry an optional `name` that labels a value with distinct
semantics inside the same item. For example, the second value in MySQL
`SET NAMES ... COLLATE ...` uses `name = "collation"`. The field is `NULL`
when no distinct semantic label is available.

Use the remaining value fields according to `kind`:

| `kind` | Valid fields |
| --- | --- |
| `SQLPARSER_GRAPH_SESSION_VALUE_IDENTIFIER` | `text` |
| `SQLPARSER_GRAPH_SESSION_VALUE_KEYWORD` | `text` |
| `SQLPARSER_GRAPH_SESSION_VALUE_LITERAL` | `literal` |
| `SQLPARSER_GRAPH_SESSION_VALUE_BIND` | `bind_key`, `bind_kind`, `bind_sql`, `bind_position`, `has_bind_position` |
| `SQLPARSER_GRAPH_SESSION_VALUE_EXPRESSION` | `text` |

`bind_position` starts at `1` and follows SQL occurrence order across all
statements in the same handle. Borrowed string pointers in the returned
structures, and graph data referenced by an item's value span, remain valid
only while the owning query graph view remains valid.

## JSON Export and Patch

| Function | Summary |
| --- | --- |
| `sqlparser_export_view_json()` | exports View JSON on demand |
| `sqlparser_apply_patch()` | applies structured patches |

`sqlparser_export_view_json()` `pretty` values:

- `0`: compact JSON
- non-zero: formatted JSON

`sqlparser_apply_patch()` accepts `sqlparser_patch_list_t`. Each patch uses a
selector to address a writable node.

```c
sqlparser_patch_t patch;
sqlparser_patch_list_t patches;

memset(&patch, 0, sizeof(patch));
patch.op = SQLPARSER_PATCH_REPLACE;
patch.selector = "stmt[0].assignment[0]";
patch.sql = "'carol'";

patches.items = &patch;
patches.count = 1;
sqlparser_apply_patch(handle, &patches, &err);
```

Patch operations:

| Operation | Meaning |
| --- | --- |
| `SQLPARSER_PATCH_REPLACE` | replaces a relation, name, value, assignment, literal, where literal, clause, MERGE branch condition, MERGE attached-delete condition, insert cell, MERGE INSERT target column or complete cell, select target, or select target list |
| `SQLPARSER_PATCH_INSERT_COLUMN` | adds only a column name or a paired column/value to a regular `INSERT ... VALUES`, adds an `INSERT ... SELECT` target column, adds only a column name or a paired column/value to an explicit VALUES branch of Oracle/Dameng `INSERT ALL/FIRST`, adds a target column only, a value only, or both to a MERGE INSERT, inserts a SELECT output target, or inserts a target/receiver pair into a paired DML result list |
| `SQLPARSER_PATCH_DELETE_COLUMN` | deletes an `INSERT ... VALUES` column, deletes an `INSERT ... SELECT` target column, deletes a MERGE INSERT target/value pair together, or deletes a SELECT output target |
| `SQLPARSER_PATCH_DELETE_ROW` | deletes an `INSERT ... VALUES` row |
| `SQLPARSER_PATCH_APPEND_CONDITION` | appends a condition to a `where` clause with `AND` or `OR` |
| `SQLPARSER_PATCH_INSERT_ASSIGNMENT` | inserts an assignment into a root or nested `UPDATE`, a root `INSERT` conflict-update list, or a MERGE matched UPDATE action |
| `SQLPARSER_PATCH_DELETE_ASSIGNMENT` | deletes an assignment from a root or nested `UPDATE`, a root `INSERT` conflict-update list, or a MERGE matched UPDATE action |
| `SQLPARSER_PATCH_REPLACE_ASSIGNMENT` | replaces a full assignment in a root or nested `UPDATE`, a root `INSERT` conflict-update list, or a MERGE matched UPDATE action |
| `SQLPARSER_PATCH_INSERT_ARGUMENT` | inserts a function argument at an index selected by `expression_args` |
| `SQLPARSER_PATCH_DELETE_ARGUMENT` | deletes a function argument selected by `expression_args`, including deletion to zero arguments |

`sqlparser_apply_patch()` mutates the same handle in list order. Each
`source_selector` reads the current state after earlier patches. Borrowed patch
input strings are snapshotted before the generic path can invalidate their
storage; source-selector values are resolved sequentially, not snapshotted from
the initial AST. The first confirmed error stops application. Some checks,
including completed-SQL parsing and final list-width validation, occur only
after a combined batch, so an invalid intermediate fragment may be diagnosed
later. Failure releases partial state and marks the handle failed; there is no
rollback or usable partial result.

Every successful nonempty apply advances the generation and invalidates old
views, uniformly across identical-value replacements, modify-then-undo batches,
and other patch shapes. Failure also invalidates views and leaves only a failed
handle to destroy. A successful empty patch list preserves the generation and
views. SQL equality does not change this rule. See
[Release notes](../RELEASE_NOTES.en.md).

`stmt[S].expression[E]` and `stmt[S].expression_arg[E][A]` are valid `SQLPARSER_PATCH_REPLACE` targets. `stmt[S].expression_args[E]` is used for argument insertion and deletion. Functions are treated as variadic: the library validates selectors, indices, and parseability of the resulting SQL, but not function signatures, arity, or argument types. Opaque expressions support whole-expression replacement only.

A regular single-table `INSERT ... VALUES` uses the
`stmt[S].insert_columns` selector. When
`SQLPARSER_PATCH_INSERT_COLUMN` provides only a non-empty `name` and
`index`, with no `sql`, `default_sql`, `source_selector`, `literal`,
or `bind`, it inserts only the target-column name and does not modify any
VALUES row. When exactly one value source is supplied through `default_sql`,
`source_selector`, `literal`, or `bind`, the existing paired behavior
inserts a cell at the same position in every VALUES row. One patch list may
combine multiple name-only column patches, paired insertion, and
`REPLACE insert_cell`.
Column and cell counts may differ temporarily within the batch, but every
VALUES row must contain exactly as many cells as the final explicit column
list before successful completion. Otherwise the whole batch returns
`SQLPARSER_STATUS_INVALID_ARGUMENT`, releases its state and marks the handle
failed. The name-only VALUES mode does not apply to `DEFAULT VALUES` or
MySQL `INSERT ... SET`; the existing target-column insertion semantics for
`INSERT ... SELECT` remain unchanged.

An explicit VALUES branch in the currently modeled Oracle, Dameng,
Vastbase-Oracle, and KingbaseES-Oracle `INSERT ALL/FIRST` forms uses
`stmt[S].insert_branch_columns[B]`, where `B` is the branch ordinal. The
same name-only payload adds a column name only to that branch and does not
modify its cells, any other branch, or the source SELECT. Supplying one value
source keeps the existing paired insertion behavior. One patch list may
modify multiple branches and combine these operations with
`REPLACE insert_cell`. Before successful completion, every branch touched by a
name-only patch must have the same number of columns and cells; otherwise the
batch fails, releases its state and marks the handle failed. The current boundary
excludes a branch without `VALUES` and multiple tuples within one branch. MERGE
INSERT follows the separate rules below.

All three assignment patch operations accept `stmt[S].assignment[A]`,
`stmt[S].assignment[D][A]`, `stmt[S].merge_assignment[W][A]`, or
`stmt[S].merge_assignment[D][W][A]` as their target selector.

Target `insert_branch_columns` with `SQLPARSER_PATCH_INSERT_COLUMN` for a MERGE
INSERT. Three payload shapes are accepted. A non-empty `name` alone inserts a
target column at `index`. With no `name`, exactly one value source from
`default_sql`, `source_selector`, `literal`, or `bind` inserts a VALUES cell at
`index`. Supplying both inserts a column and cell at the same `index`. An action
with VALUES exposes the selector even when its target-column list is omitted:
a name-only patch materializes the list, while a value-only patch keeps it
omitted.

One patch batch may combine all three insertion shapes with individual
replacement, and its intermediate column and value counts may differ. Before
successful completion, every touched branch that ends with an explicit
target-column list must have equal column and value counts. A mismatch returns
`SQLPARSER_STATUS_INVALID_ARGUMENT`, releases state and marks the handle failed.
A branch whose list remains omitted permits value-only insertion and is not
subject to explicit-list width validation. For individual replacement, target
`merge_insert_column` or `merge_insert_cell` with `SQLPARSER_PATCH_REPLACE`.
A column replacement takes its identifier from `sql`; a complete cell takes
its new value from exactly one of `sql`, `source_selector`, `literal`, or
`bind`.

`SQLPARSER_PATCH_DELETE_COLUMN` remains paired. Use the same
`insert_branch_columns` selector and `index`; deletion requires matching
explicit target-column and VALUES lists before the operation. An omitted list,
an invalid index, or deletion of the last pair fails. `MERGE INSERT DEFAULT
VALUES` has no VALUES list, so both the three insertion shapes and paired
deletion return `SQLPARSER_STATUS_UNSUPPORTED`. An omitted-list DEFAULT VALUES
action has zero columns and zero rows and exposes no target-list selector. An
explicit-list form may expose its existing selector, but that selector does not
make either operation available. This contract covers successfully parsed
MERGE statements through all thirteen project dialect entry points; it does not
claim that every corresponding database server provides the syntax natively.

For a DML result channel with an explicit paired receiver list, target the
`dml_result_targets` list selector with `SQLPARSER_PATCH_INSERT_COLUMN`.
`index` is the common insertion position in both lists, `default_sql` supplies
the new target SQL, and `name` supplies its receiver. The receiver is a colon
bind for Oracle, Dameng, Vastbase-Oracle, and KingbaseES-Oracle compatibility
mode, and an explicit sink column for SQL Server, Vastbase SQL Server, and
KingbaseES SQLServer compatibility mode. `sqlparser_apply_patch()` inserts both
sides as one paired operation. Unequal list lengths, an invalid index or receiver,
or an invalid payload-field combination fails, releases state and marks the
handle failed; the caller must destroy it.

The value-source fields in `sqlparser_patch_t` are mutually exclusive for one
rewrite position: provide only one of `sql`, `default_sql`, `source_selector`,
`literal`, or `bind`. `source_selector` clones SQL from an existing
`insert_cell`, `merge_insert_cell`, `select_target`, or assignment; assignment
cloning accepts both `assignment` and `merge_assignment` selectors. `literal`
and `bind` are rendered by the library according to the handle dialect.

## Deparse and String Free

| Function | Summary |
| --- | --- |
| `sqlparser_deparse()` | deparses the current AST into SQL |
| `sqlparser_string_free()` | releases strings returned by the library |

Each successful `sqlparser_deparse()` returns independently allocated SQL and
keeps the current handle usable for further apply/deparse rounds. Free each
output with `sqlparser_string_free()`, independently of handle destruction. On
failure, partial state is released and the handle is marked failed; destroy it
exactly once without further use. The `const` parameter type does not grant
post-failure reusability or concurrent-read safety.

When `sqlparser_deparse()` succeeds and the handle generation is `0`, it
returns the input SQL byte for byte, including identifier quoting, case,
keywords, whitespace, line breaks, comments, semicolons, and multi-statement
boundaries. When the generation is greater than `0`, SQL is generated from the
current handle state and no blanket byte-for-byte guarantee applies. If a
full-AST deparse is required, original whitespace, case, and `ROW` / `ROWS`
spelling may be canonicalized, but modeled pagination families remain valid
for the selected dialect.

## Common Usage Patterns

### Field and Value Attribution

1. Call `sqlparser_statement_query_graph()`.
2. Traverse `relations`, `fields`, `values`, and DML structures.
3. Apply caller-defined rules to the structured fields.

### Selector-Driven Rewrite

1. Read selectors from query graph or View JSON.
2. Build `sqlparser_patch_t`.
3. Call `sqlparser_apply_patch()`.
4. Call `sqlparser_deparse()`.
5. Parse the generated SQL again with the same dialect to validate syntax.

### SELECT Target-List Rewrite

1. Use `query_graph.targets[]` to locate the target or target-list selector.
2. Use `sqlparser_apply_patch()` or SELECT target APIs to add, delete, or
   replace output targets.
3. Deparse and reparse to validate the result.

## Related Examples

| Example | Description |
| --- | --- |
| `examples/patch/08_view_patch.c` | View JSON export, patch replay, and SQL regeneration |
| `examples/patch/13_select_target_patch.c` | `SELECT *` expansion, output-target insertion, and output-target deletion through patches |
| `examples/patch/14_where_patch.c` | WHERE insertion and condition append through patches |
| `examples/patch/15_insert_columns_patch.c` | `INSERT ... VALUES` column insertion and deletion through patches |
| `examples/patch/16_clause_patch.c` | SELECT output-list, WHERE, and ORDER BY rewrite through generic clause patches |
| `examples/patch/17_update_set_patch.c` | `UPDATE SET` assignment append, delete, and full-assignment replacement through patches |
| `examples/patch/19_oracle_multi_insert_patch.c` | Oracle `INSERT ALL` branch column and value rewrites through patches |
| `examples/convenience/18_structured_fragment_rewrite.c` | structured UPDATE assignment insertion and SELECT `*` expansion |
| `examples/inspect/01_select_inspect.c` | `SELECT` inspection and multi-relation extraction |
| `examples/inspect/03_insert_select_inspect.c` | structural inspection for `INSERT ... SELECT` |
| `examples/inspect/07_multi_statement_walk.c` | traversal of multi-statement input |
| `examples/dialect/10_mysql_dialect.c` | MySQL dialect parsing and patch-based rewrite |
| `examples/dialect/11_oracle_dialect.c` | Oracle dialect parsing and rewrite |
| `examples/dialect/12_sqlserver_dialect.c` | SQL Server `IF ... ELSE` control flow, DML result channels, and deparse |
| `examples/dialect/17_dameng_dialect.c` | Dameng dialect parsing and deparse |
| `examples/dialect/20_vastbase_dialect.c` | Vastbase compatibility-mode parsing and deparse |
