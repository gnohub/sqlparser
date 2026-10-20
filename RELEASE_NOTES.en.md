# v2.17.9 Release Notes

Version 2.17.9 adds string-literal type reading and explicit rewrite forms.

## Changes

- Add one-byte `string_type` fields to distinguish ordinary strings, national strings, escape forms, charset introducers, hexadecimal literals, and bit literals.
- Retain existing rewrite rules by default; explicit types select SQL forms supported by the dialect. Payloads remain textual, without charset conversion or binary encoding/decoding.
- Add type-reading and rewrite regression coverage across all 13 dialect entries.

## API Compatibility

- `sqlparser_literal_view_t` and `sqlparser_literal_value_t` gain `uint8_t string_type`. Callers must recompile and zero-initialize literal input structures; `SQLPARSER_STRING_TYPE_AUTO` is the default value `0`.
- No public functions are added. Selectors and calling rules remain unchanged.

## Calling Rules

- Reuse a successfully parsed handle across apply/deparse rounds. Successful deparse does not destroy the handle; each returned SQL string is independently allocated and freed with `sqlparser_string_free()`.
- After apply or deparse failure, internal state is released. Destroy the handle exactly once; do not inspect, retry or mutate it. To recover, parse a new handle from caller-saved SQL.
- Every nonempty apply invalidates old borrowed views, including identical-value and modify-then-undo batches. Reacquire views after success. Only a successful empty patch list preserves them.
- Caller SQL remains unchanged; source selectors read the current state in execution order. Previously returned independent SQL/JSON strings remain valid across later handle edits or destruction.
- Convenience mutation APIs follow the same failure-handling requirement. Concurrent mutation of one handle is unsupported.

See the [Test guide](tests/README.en.md) and [Benchmark guide](bench/README.en.md) for check commands and reproduction.
