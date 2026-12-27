# ISSUE-422: recursion that stops inside a statement is accepted

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-27 · landed 2026-12-27 |
| **Line** | 2.5.0 |
| **Depends on** | [F-S4b](F-S4b.md) (#408) |

## Why

E010 took a call anywhere in a statement as always made, so it rejected functions
that do stop. E182 (mutual recursion) had the same fault.

## Language semantics

### Old behaviour

Both were rejected with E010:

```turf
fn down(n: int): bool { return n > 0 && down(n - 1); }
fn up(n: int): !int { mut x: int = try f(n); return try up(x + 1); }
```

### New behaviour

Both compile. `down` ends when `n` is 0, and `up` when `f` fails. A call that runs
before the test (`return down(n - 1) && n > 0;`) is still E010.

### Is this breaking?

No. It accepts more programs.

## Compiler architecture

- **CFG/analysis** · `CFG::allPathsCall()` serves E010, E182 and E183. After the
  search over statement blocks it looks for the exit again along the `FlowBlock`s,
  and stops only at a step that makes the call.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None

## Removed assumptions

- "A call in a statement runs whenever the statement does."

## Tests

- `tests/14_cfg_analysis/recursion_that_stops_inside_a_statement.tr`
- `tests/14_cfg_analysis/fail_recursion_before_the_test.tr` and
  `fail_recursion_inside_a_try.tr`: still rejected

## Known pitfalls

None

## Handbook impact

None

## Related records

[F-S4b](F-S4b.md)
