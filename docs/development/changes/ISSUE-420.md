# ISSUE-420: null, escape and initialization checks see every place a statement runs

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-27 · landed 2026-12-28 |
| **Line** | 2.5.0 |
| **Depends on** | [ISSUE-418](ISSUE-418.md), [ISSUE-421](ISSUE-421.md), [ISSUE-425](ISSUE-425.md) |
| **Frozen decisions relied on** | F-PTR-1 (amended), F-INIT-1 and F-MEM-5 (clarified) |

## Why

Safe code still compiled that read null, a dead frame or an unassigned variable.
The checks missed some places where a statement runs.

## Language semantics

### Old behaviour

All of these compiled:

```turf
if q != null && (q = p) == null { return q.v; }       // q is null
for x in l { }                                        // l is a &?List that is null
for k in 0..3 step n += q.v { }                       // q never assigned
for k in 0..3 step i += store(h, &n) { }              // h.next dangles
defer h.next = q; try fail(); q = heap(n);            // h.next = &n when fail() fails
```

### New behaviour

- An assignment inside an expression ends what was proven of the variable.
- A `for` over a nullable collection needs a null check first.
- A `for`'s step is read by definite assignment and the escape check.
- A deferred store is checked where a `try` that fails runs it, and where the
  `recover` block of a condition leaves by `return`, `break` or `continue`.
- A deferred `if` or loop is checked along each of its branches.
- A variable only a step reads is no longer called unused (E163), nor a value a
  `defer` reads as such a block leaves called dead (E160).

### Is this breaking?

Yes. No program in this repository or in the 2.0 corpus is rejected. For the
release notes:

> **More uses of null, dead and unassigned memory stop compiling** (E081, E086,
> E008): a variable set to a nullable value inside a condition, a `for` over a
> nullable collection, a `for`'s `step`, and a `defer` that stores the address of a
> local when a `try` fails. Test the variable again, put the `for` inside
> `if l != null { ... }`, assign before the loop, or store a `heap()` copy.

## Compiler architecture

- **CFG/analysis** · `EscapePass` runs on `runForwardDataflow()`, as the other two
  passes do (`runEscapeDataflow()`), so regions, deferred runs and their exits are
  followed in all three. `EffectsBeforeFailure` gives what a statement did before
  its `try` failed. `NarrowingVisitor::keepEffects()` drops the facts of a variable
  a sub-expression assigned; `checkIterated()` checks a `for`'s collection.
- **Diagnostics** · E081 has a wording for a collection: ``I cannot loop over `l` ``.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None

## Removed assumptions

- "Only a statement or a condition changes what is proven of a variable."
- "Every statement that runs is in a block's statement list." A `for`'s step is not.

## Tests

- `tests/39_nullable_references/memory_checks_in_expressions_rejected.tr` and
  `memory_checks_in_expressions_ok.tr`
- `tests/14_cfg_analysis/read_by_a_step_or_a_leaving_block_no_warn.tr`

## Known pitfalls

- A `compile_error` test whose function value has a rejected `defer` can stop the
  test build with an internal error (#427). Write such a test without one.

## Handbook impact

None

## Related records

[ISSUE-415](ISSUE-415.md), [ISSUE-418](ISSUE-418.md), [ISSUE-421](ISSUE-421.md)
