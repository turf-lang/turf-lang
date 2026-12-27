# ISSUE-423: the flow diagnostics see every way out of a statement

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-27 · landed 2026-12-27 |
| **Line** | 2.5.0 |
| **Depends on** | [F-S4b](F-S4b.md) (#408), [ISSUE-425](ISSUE-425.md) |

## Why

Two ways out of a statement were missing from the flow diagnostics: a `try` that
fails, and a `break`, `continue` or `return` in the `recover` block of a condition.

## Language semantics

### Old behaviour

```turf
while true { if (f(n) recover run { break; }) > 0 { return 1; } }      // no E009 after it
if (f(n) recover run { return 1; io::printline(2); }) > 0 { return 2; } // no E012
while true { n = n + 1; mut x: int = try f(n); }                       // false E159, E157
defer io::printline(x); x = 2; mut y: int = try f(n); x = 3;           // false E160 for x = 2
```

### New behaviour

The first two are rejected. The last two compile without a warning.

### Is this breaking?

Yes. No program in this repository or in the 2.0 corpus is rejected. For the
release notes:

> **E009 and E012 look inside the `recover` block of a condition.** A function that
> a `break` there takes to its end without a `return`, and a statement after a
> `return` there, stop compiling. A loop left by a `try` that fails is no longer
> called endless.

## Compiler architecture

- **CFG/analysis** · A `try` that fails is an inner edge from its block to the
  function's exit (`CFGBuilder::leave()`). `CFG::reportFlowDiagnostics()` raises
  E012 for a region; `NullabilityPass` did before, and only when it ran on one.
  Liveness counts what the pending `defer`s read when a `try` fails as live.
- **Lints** · A `try` in a loop's body is a way out for E157.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None

## Removed assumptions

- "A `try` does not leave the function's loop."

## Tests

- `tests/14_cfg_analysis/exits_inside_a_statement_no_warn.tr`
- `tests/14_cfg_analysis/exits_of_a_condition_rejected.tr`

## Known pitfalls

- A deferred statement is built once for each exit it runs at, so its regions
  raise nothing in `reportFlowDiagnostics()` (`CFGRegion::Deferred`).

## Handbook impact

None

## Related records

[F-S4b](F-S4b.md), [ISSUE-425](ISSUE-425.md)
