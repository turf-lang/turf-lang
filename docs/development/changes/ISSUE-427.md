# ISSUE-427: a function value inside a `compile_error` test belongs to the test

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-28 · landed 2026-12-28 |
| **Line** | 2.5.0 |

## Why

`turfc --test` stopped with an internal error, so no test of the file ran, when a
function value inside a `compile_error` test had an error of the type checker:

```turf
@test(compile_error, E066, "")
fn t(): void {
    immut f = fn(): int { mut x: int = "a"; return x; };
}
```

With an error of the resolver there, such as an unknown name, the file's other
tests were reported as `FAILED (not built)`.

## Language semantics

### Old behaviour

As above. Only `turfc --test` was affected, not a program.

### New behaviour

The test passes, and the file's other tests run.

### Is this breaking?

No.

## Compiler architecture

- **Driver, resolver, type checker, analysis, codegen** · The Parser hoists a
  function value into a declaration of its own. Every phase recovered around a
  `compile_error` test, but not around such a declaration, so its error ended the
  pre-pass before generic types had a layout. `TestRegistry::isExpectedToFail()` is
  true for both, and every phase asks it.
- The type checker also restores `FuncStack_` after such an error.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None

## Removed assumptions

- "An error inside a `compile_error` test is in the test's own declaration."

## Tests

- `tests/57_test_functions/09_rejected_function_value.tr`

## Known pitfalls

- A phase that treats a `compile_error` test specially must ask
  `isExpectedToFail()`, not `TestAnnotation::isCompileErrorTest()`.

## Handbook impact

None

## Related records

[ISSUE-420](ISSUE-420.md), where it was found
