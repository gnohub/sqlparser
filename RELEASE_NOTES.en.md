# v2.17.10 Release Notes

Version 2.17.10 exposes identifier delimiter state in name views.

## Changes

- `quoted_identifier` is 1 for a known delimited name and 0 for a bare name or one without a located source token. For example, `CLOSE "MiX"` and `CLOSE MiX` both return `MiX` in `value`, with flags 1 and 0 respectively.
- Scalar, bulk, and selector readers agree. After an explicit name rewrite, the flag reflects the replacement spelling.

## API Compatibility

- `sqlparser_name_view_t` gains `unsigned char quoted_identifier`. Public function signatures and selectors are unchanged; callers must recompile against the new header.

## Calling Rules

- Reuse a successfully parsed handle across apply/deparse rounds. Successful deparse does not destroy the handle; each returned SQL string is independently allocated and freed with `sqlparser_string_free()`.
- After apply or deparse failure, internal state is released. Destroy the handle exactly once; do not inspect, retry or mutate it. To recover, parse a new handle from caller-saved SQL.
- Every nonempty apply invalidates old borrowed views, including identical-value and modify-then-undo batches. Reacquire views after success. Only a successful empty patch list preserves them.
- Caller SQL remains unchanged; source selectors read the current state in execution order. Previously returned independent SQL/JSON strings remain valid across later handle edits or destruction.
- Convenience mutation APIs follow the same failure-handling requirement. Concurrent mutation of one handle is unsupported.

See the [Test guide](tests/README.en.md) and [Benchmark guide](bench/README.en.md) for check commands and reproduction.
