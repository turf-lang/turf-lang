# ISSUE-425: a needed bounds check was left out after a `break` in a condition

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-27 · landed 2026-12-27 |
| **Line** | 2.5.0 (2.4.0 has the bug, 2.0.0 does not) |
| **Depends on** | [F-S4b](F-S4b.md) (#408), [ISSUE-421](ISSUE-421.md) |

## Why

A `break`, `continue` or `return` in the `recover` block of a condition had no
edge among the statement blocks. Every pass took the loop's test for the only way
out, so safe code could read outside an array:

```turf
while i < 8 { if (f(i) recover run { break; }) > 0 { i++; } }
if i > 10 { return 0; }
return a[i - 8];   // i >= 8 looked proven: read a[-8]
```

## Language semantics

### Old behaviour

The program above compiled, and read outside `a`. So did one that leaves by
`continue`.

### New behaviour

- It panics with `Array index out of bounds`.
- E086, E018 and E009 follow such an exit too, and reject a local's address, a
  freed pointer or a missing `return` it leads to.

### Is this breaking?

Yes. No program in this repository or in the 2.0 corpus is rejected. For the
release notes:

> **A `break` or `continue` in the `recover` block of a condition counts as a way
> out of the loop.** 2.4 could leave out a bounds check after such a loop and read
> outside the array; the check now stays. A function that ends there without a
> `return` (E009), returns the address of a local (E086) or uses a freed pointer
> (E018) stops compiling.

## Compiler architecture

- **CFG/analysis** · `TurfBasicBlock::InnerSuccessors` and `InnerPredecessors`
  hold these edges. They are apart from `Successors` because nothing the block's
  test proves holds on them. `getAllSuccessors()` gives both.
- The range and constant solvers, `EscapePass`, `AliasAnalysisPass`, liveness,
  reachability and `hasUnbreakableLoop()` follow them. A loop with such an exit is
  not checked for E184 to E186.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None. INV-OPT-2 names the new edges.

## Removed assumptions

- "A loop is left by its test or by a `break` that is a statement of its body."

## Tests

- `tests/43_check_elision/panics_in_functions.tr`: `panics_break_in_condition_not_elided`
  and `panics_continue_in_condition_not_elided`
- `tests/43_check_elision/03_ranges_elided_still_correct.tr`: `left_by_break`, whose
  check still goes
- `tests/14_cfg_analysis/exits_of_a_condition_rejected.tr`

## Known pitfalls

- A pass that follows `Successors` for what can run next has the old bug. Use
  `getAllSuccessors()`, and take no fact from the block's test on an inner edge.

## Handbook impact

None

## Related records

[F-S4b](F-S4b.md), [ISSUE-421](ISSUE-421.md), [ISSUE-423](ISSUE-423.md)
