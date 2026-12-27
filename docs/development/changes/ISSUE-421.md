# ISSUE-421: null and initialization checks follow the path that runs

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-27 · landed 2026-12-27 |
| **Line** | 2.5.0 |
| **Depends on** | [F-S4b](F-S4b.md) (#408), [ISSUE-418](ISSUE-418.md) |
| **Frozen decisions relied on** | F-INIT-1 (clarified), F-PTR-1 (amended) |

## Why

`NullabilityPass` and `DefiniteAssignmentPass` used facts from code that may not
have run. Safe code compiled and then read null or an unassigned variable.

## Language semantics

### Old behaviour

All of these compiled:

```turf
p != null && yes(); return p.val;                    // read through a null p
if p.next != null { return cut(p) recover run { return p.next.val; }; } // cut() clears p.next
for i in 0..3 { if (f(i) recover run { p = null; break; }) > 0 { } } p.val;
mut y: &Node; mut z: bool = a && set(y = n); y.val;  // y unassigned when a is false
```

### New behaviour

- A condition used as a statement proves nothing for the code after it.
- The `recover` block of a statement starts after the wrapped call ran, so a
  field proven before the statement is unproven in it, as after any call.
- A `break` or `continue` in the `recover` block of a condition takes what holds
  there to where it goes.
- An assignment in a part of a statement that may not run does not count after
  it. A condition keeps its outcomes apart, so `if a && set(y = 5) { y }` compiles.
- What a `defer` assigns is not assigned for the code after it.

### Is this breaking?

Yes. No program in this repository or in the 2.0 corpus is rejected. For the
release notes:

> **A null check or an assignment that may not have run no longer counts** (E081,
> E082 or E008). `a && set(y = 5); return y;` and `p != null && f(); return p.v;`
> stop compiling: they read an unassigned `y` and a null `p`. Give `y` a value
> first, and use `if p != null { ... }`. In a `recover` block, a field tested before
> the call has to be tested again, or kept in a local: `immut n: &Node = p.next;`.

## Compiler architecture

- **CFG/analysis** · `runForwardDataflow()` is one fixed point for both passes.
  `ExitFacts` carries what holds at a `break` or `continue` out of a region, which
  has no edge among the statement blocks. `AssignmentVisitor` follows the paths
  inside a statement. In `NullabilityPass`, a statement goes on with the meet of
  its two outcomes plus what it cannot have changed (`keptBy()`).
  `TurfBasicBlock::FailedStatement` and `OuterDeferredRuns` are new.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None

## Removed assumptions

- "Every definition in a statement holds after it." Only one on every path does.
- "A region's exits reach no block that is analysed." A `break` in one does.

## Tests

- `tests/39_nullable_references/null_check_on_another_path_rejected.tr` and
  `null_check_on_another_path_ok.tr`
- `tests/10_default_init/assigned_on_one_path_rejected.tr` and
  `assigned_on_every_path_ok.tr`

## Known pitfalls

- An assignment nested in an expression still does not end what was proven of a
  nullable variable (`q != null && (q = p) == null`). That is #420, with a `for`'s
  step, which definite assignment does not read.

## Handbook impact

None

## Related records

[F-S4b](F-S4b.md), [ISSUE-415](ISSUE-415.md), [ISSUE-418](ISSUE-418.md)
