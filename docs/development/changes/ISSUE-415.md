# ISSUE-415: null checks in ternaries, error payloads built by a callee

| | |
|---|---|
| **Status** | landed |
| **Dates** | started 2026-12-27 · landed 2026-12-27 |
| **Line** | 2.5.0 |
| **Depends on** | #404 and #405 (what a callee stores) |
| **Frozen decisions relied on** | F-PTR-1, F-MEM-5 (both amended) |

## Why

Two shapes of safe code read invalid memory, and one note named the wrong file.

- `b give p.v otherwise 0` with `p: &?P` compiled. `NarrowingVisitor` inherits
  empty methods from `ASTVisitor` and had none for a ternary, so neither value
  was looked at. With `p` null it faulted at `-O0` and printed garbage at `-O2`.
- `fn mk(p: &N): !int { return E::Bad(p); }` hid the escape that
  `return E::Bad(&n);` is. The payload was read back from a dead frame.
- E060 and E141 point a note at the function that writes. For one in a module
  the note had the module's line and the user's file name.

## Language semantics

### Old behaviour

Both programs in the issue compiled. A checked field path in a ternary
(`h.next != null give h.next.v otherwise 0`), which is safe, was E082 with a
message about a `defer`.

### New behaviour

- Each value of a ternary is checked with what the condition proves on the way to
  it: E081 or E082 where nothing does. `&&`, `||`, `!` and nested ternaries narrow.
  The checked field path compiles.
- `!x` proves what `x` does the other way round, in an `if` as well, so
  `if !(p == null) { p.v }` compiles.
- A call in a ternary ends what was proven of a field, as any call does.
- A call that puts a reference to a local in an error's payload is E086, as for an
  enum's. A callee that handles that error itself (`recover`) does not pass the
  store on to its callers, unless its handler returns the error, packs or stores
  the reference in it, or hands either to something that may.

### Is this breaking?

Yes, by owner decision (2026-12-26), under exception (a) of `ROADMAP_v3.0.0.md`
5.3. No program of the 2.0 corpus is rejected. For the release notes:

> **Two kinds of program stop compiling.** Both could read invalid memory.
>
> - **A nullable reference used in a ternary without a null check** is E081 (E082
>   for a conversion). Test it in the condition: write
>   `p != null give p.v otherwise 0` instead of `b give p.v otherwise 0`, or
>   `b && p != null give ...` to keep both conditions. If a value of the ternary
>   calls a function, a field checked before it (`h.next`) has to be checked
>   again after it, or named first: `immut n: &Node = h.next;`.
> - **Passing `&local` to a function that puts it in an error** is E086. Pass
>   `heap(local)`, or give the error the value instead of a reference:
>   `error E { Bad(p: N) }`. This also applies where the caller handles the error
>   itself (`mk(&x) recover produce 0`), which was safe.

## Compiler architecture

- **CFG/analysis** · `NarrowingVisitor::visitIf()`; `!` in `visitBinary()`;
  `keptAcross()`, which keeps a fact that testing it again would lose, so neither
  change rejects a program for a repeated null test. `StoreScan` records an error
  variant's construction under `ErrorPath`, beside the enum's; its
  `visitRecoverExpr()` drops the recovered call's own, and `HandlerLetsOut` says
  when it may not. A use of the error `HandlerLetsOut` does not know counts as
  letting it out.
- **Diagnostics** · `candidateLocation()` and `constantLocation()` name the
  declaring file. A bare `DeclLoc` has none, and is drawn in the file of the error.

## Runtime changes

None

## Standard-library changes

None

## New invariants

None. INV-MEM-6 and F-MEM-5 cover one more shape each.

## Removed assumptions

- A pass over expressions built on `ASTVisitor` does not see a node kind it has no
  method for, and nothing says so.

## Tests

`tests/39_nullable_references/`: `ternary_null_check_rejected.tr`,
`ternary_null_check_ok.tr`, `fail_escape_error_payload_built_by_callee.tr`,
`error_payload_built_by_call_rejected.tr`, `error_payload_built_by_call_ok.tr`.
`tests/48_unsized_array_params/fail_note_names_*.tr` and
`tests/07_functions_modules/fail_assign_to_imported_constant.tr` pin the file a
note names.

## Known pitfalls

`NarrowingVisitor` still has no method for a slice, and the statement of a
`defer` is not checked for an unproven variable: `xs[0..p.v]` and
`defer printline(p.v)` compile and fault on a null `p`. Fixing either rejects
programs that compile today, which this issue's decision does not cover.
