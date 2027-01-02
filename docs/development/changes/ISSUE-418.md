# ISSUE-418: null checks in slices, a `for` step and deferred statements

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-27 · landed 2026-12-27 |
| **Line** | 2.5.0 |
| **Depends on** | #415 ([ISSUE-415](ISSUE-415.md)) |
| **Frozen decisions relied on** | F-PTR-1 (amended) |

## Why

`NullabilityPass` never looked at three places, so safe code read through null
there: a slice (`xs[0..p.v]`), the step of a `for`, and a deferred statement.

## Language semantics

### Old behaviour

All three compiled and faulted on a null `p`. A `defer` that set a variable to
null did not end what was proven of it. E082's own hint, `defer if h.next !=
null { ... }`, was E082 again.

### New behaviour

- A slice's base and bounds, and a `for`'s step, are checked like any expression.
- A deferred statement is checked at every exit of its block after it: the end,
  `return`, `break`, `continue`, and a `try` that fails. A variable has to be
  proven at each. A field proven before the `defer` does not count, as before.
- A null test inside the deferred statement counts inside it.
- What a deferred statement assigns holds after its block.
- `defer take(p);` with `p` proven at every exit compiles. It was E082 always.

### Is this breaking?

Yes. No program of the 2.0 corpus is rejected. For the release notes:

> **A nullable reference used without a null check in a slice, in the `step` of a
> `for` or in a `defer` stops compiling** (E081, or E082 for a conversion). It
> could read through null. For a slice or a step, test the reference first. For a
> `defer`, write it after the test, or test inside it:
> `defer if p != null { p.close(); };`.

## Compiler architecture

- **CFG/analysis** · `NarrowingVisitor::visitSlice()`. The pass walks
  `getStatementsWithDeferredRuns()` and hands each deferred statement to
  `runDeferred()`, which gives one with blocks of its own a region CFG. The
  builder records the deferred statements a `try` leaves through (`TryExit`),
  since a `try` has no edge. A `for`'s step is evaluated in its step block.
- **Semantic analysis** · `rejectDeferredNullableUse()` leaves a variable the
  deferred statement tests itself to the pass.
- **Diagnostics** · in a `defer`, E081's hint puts the check inside it, and a note
  marks the `return` or `try` it fails at.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None

## Removed assumptions

- "A `defer`'s statement is checked where it is written." It was not checked.

## Tests

`tests/39_nullable_references/skipped_null_checks_rejected.tr` and
`skipped_null_checks_ok.tr`.

## Known pitfalls

`EscapePass` does not use `TryExit`, so it misses a deferred store that runs when
a `try` fails: `mut p: &N = &n; defer h.next = p; try f(); p = heap(n);` compiles
and leaves `h.next` in a dead frame. It is an E086 this change does not add.
