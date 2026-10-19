# v2.17.8 Release Notes

Version 2.17.8 fixes prefixed string recognition and rewriting, and corrects literal ownership.

## Changes

- Recognize and rewrite Oracle `U/u` strings and MySQL text character set introducers while retaining prefix semantics.
- Correct literal ownership for mixed `UESCAPE` and `N` strings and Oracle multi-table INSERT, with related JSON regression coverage.

## API Compatibility

- Public function signatures, structure layouts, selectors, and calling rules remain unchanged from 2.17.7.

## Calling Rules

- Reuse a successfully parsed handle across apply/deparse rounds. Successful deparse does not destroy the handle; each returned SQL string is independently allocated and freed with `sqlparser_string_free()`.
- After apply or deparse failure, internal state is released. Destroy the handle exactly once; do not inspect, retry or mutate it. To recover, parse a new handle from caller-saved SQL.
- Every nonempty apply invalidates old borrowed views, including identical-value and modify-then-undo batches. Reacquire views after success. Only a successful empty patch list preserves them.
- Caller SQL remains unchanged; source selectors read the current state in execution order. Previously returned independent SQL/JSON strings remain valid across later handle edits or destruction.
- Convenience mutation APIs follow the same failure-handling requirement. Concurrent mutation of one handle is unsupported.

See the [Test guide](tests/README.en.md) and [Benchmark guide](bench/README.en.md) for check commands and reproduction.
