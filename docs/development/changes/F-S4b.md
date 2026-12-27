# F-S4b — One CFG, built once

The architecture item F-S4b (`docs/planning/ROADMAP_v3.0.0.md` Part 6, the
second step of the Turf IR, F-S4). Internal.

| | |
|---|---|
| **Status** | landed |
| **Dates** | 2026-12-27 |
| **Line** | 2.5.0 |
| **Depends on** | [F-S4a](F-S4a.md) |

Issue #408.

## Why

A function's control-flow graph was built twice: once by the flow phase, and
again in `FuncDefExprAST::codegen()` for check elision (OPT-002). Neither had
the branches inside a statement. `a && f(b)`, a ternary, `try`, a `recover` in
a condition and `compare` as a value were one opaque statement, so a fact
proven on the graph was not always true of the code that runs.

## How it works

- **One build.** The flow phase builds each function's graph.
  `ValueRangePass::runOnCFG()` solves the ranges once and uses the solution for
  both its diagnostics and the checks Codegen may leave out. A function the
  phase leaves to Codegen has its graph built there, once, before its body.
- **Two levels, one builder.** `CFGBuilder` builds both together, and one `CFG`
  owns them (`src/analysis/CFG.h`):
  - `TurfBasicBlock`: runs of whole statements. Names, order and edges are
    unchanged, so every pass that reads them gives the answers it gave.
  - `FlowBlock`: the basic blocks of the emitted code. `&&`, `||`, a ternary,
    `try`, `recover`, `matches` and `compare` branch; a failing `try` runs the
    pending `defer`s and leaves the function; a `defer` runs at every exit.
    `src/analysis/CFGExpr.cpp` builds the ones inside a statement.
- **Regions.** The `run` block of a `recover` in a condition is a `CFGRegion`,
  found with `CFG::regionOf()`. So is a deferred statement with branches of its
  own. `NullabilityPass` reads them instead of building graphs of its own, so
  `buildRegionCFG()` is gone.
- **A function with no graph** (a statement after a `return`) is recorded as
  `AnalysisFacts::MalformedFlow`. Codegen stops there, as it did when its own
  build raised the error.

No pass that decides anything reads the `FlowBlock`s yet. Moving one over
changes what it proves or reports, which this change must not do. #416 (check
elision) is the first planned reader, and the fixes below are the next.

## Held back

### Proofs, for #416

Each check below stays today and the `FlowBlock` edges prove it unnecessary.
Counted with `TURF_ELISION_STATS=1`; `a` is an `int[8]`.

| Expression | Check |
|---|---|
| `i >= 0 && i < 8 && a[i] > 0` as a value | bounds |
| the same as the condition of an `if` | bounds |
| `i < 0 \|\| i >= 8 \|\| a[i] > 0` | bounds |
| `while i < 8 && a[i] > 0 { i++; }`, `i` from 0 | bounds |
| `i >= 0 && i < 8 give a[i] otherwise 0` | bounds |
| `i < 100 give i + 1 otherwise 0` | overflow |
| `compare i { 1 => i + 1, _ if i < 100 => i + 2, _ => 0 }` as a value | overflow, both arms |
| `compare i { 0..8 => a[i], _ => 0 }` as a value | bounds |
| `k + 1` in the `recover run` block of a condition, `k` known | overflow |

Also possible, with more work: `computeTrackedVars()` gives up on a variable
written inside an expression (`a && (k = 5) > 0`) or in a `defer`. The
`FlowBlock`s place both writes where they run.

### Programs wrongly accepted or rejected

All of them behave the same before and after this change. Each was fixed later,
in the change record of its issue ([ISSUE-421](ISSUE-421.md) and so on).

| Issue | What is wrong |
|---|---|
| #421 | Null and initialisation checks trust code that may not have run: the right side of `&&` after its statement, a `recover` block's entry, a `break` out of one in a condition, an assignment on one side of `&&` |
| #422 | E010 rejects recursion that ends at `&&`, `\|\|` or a failing `try` |
| #423 | E009 and E012 are missed, and E074, E157, E159 and E160 are false, around a failing `try` and a condition's `recover` block |
| #425 | A needed bounds check is left out after a loop that a `break` in a condition's `recover` block leaves |

## Verification

Compared with a compiler built from the unchanged base (8aed8628):

- The same diagnostics, with every lint on, exit codes, elided check counts and
  `-O0` IR for the 3,289 programs in the repository, `tests/compat/2.0/`
  included.
- The same `-O2` IR for the 1,614 programs `ir_snapshot.py` covers.
- The `FlowBlock`s match the branches in the emitted `-O0` IR in 129,664
  functions. The 12 differences are branches on a constant, which LLVM folds.
- `scripts/test_runner.sh` passes at the default level and at `-O0`, with
  `14_cfg_analysis`, `39_nullable_references`, `40_defer` and
  `43_check_elision` unedited. `compat_corpus_check.py` holds.

### Compile time

`scripts/dev/bench.py`, Apple arm64 (10 cores), Release, 7 rounds, minimums:

| Benchmark | Base | F-S4b | |
|---|---|---|---|
| `compile_stdlib_check` | 1.334 s, 1.340 s | 1.355 s, 1.358 s | +1.3% to +1.6% |
| run-time benchmarks | | | within noise (same IR) |

`compile_showcase` could not be measured: `showcase/llvm_ffi_selfhost_demo.tr`
does not link on this machine with either compiler. CPU time over 20 paired
runs: `--check` of the `json` module +1.9%, `--check` of
`config_and_dice` +0.6%, emitting the `-O0` IR of `http_server`
-1.2%. `--check` never built the second graph, so it pays for the `FlowBlock`s
and saves nothing; a build saves the second graph and range solution.

## Tests

`tests/api/analysis_test.cpp` checks the shape of the `FlowBlock` graph for
`&&`/`||`, ternaries, `try` with a `defer`, `recover`, `compare`, loops and
closures. Each test also checks that edges agree in both directions, that no
block has more than two successors, and that every expression is evaluated by
exactly one step. No existing test was edited.

## Known pitfalls

- **`CFGExpr.cpp` mirrors Codegen.** A change to how a `codegen()` branches or
  orders its operands belongs in both. The shape tests catch a change to the
  builder, not one to Codegen.
- **Walk a step with `CFG::hasOwnStep()`.** An operand evaluated in an earlier
  block has a step of its own. A walk that enters it again sees it twice.
- **A region's exits are inner edges.** `getBlocks()` does not list a region's
  blocks, and a `break` inside one is not among `getSuccessors()`. That was the
  cause of #425 and of part of #421 and #423; use `getAllSuccessors()`
  ([ISSUE-425](ISSUE-425.md)).
- **Comparing two compilers: run both from the same directory.** Panic messages
  hold the path of `lib/std`, which is found relative to the compiler, so the
  IR of an identical compiler in another directory differs.
