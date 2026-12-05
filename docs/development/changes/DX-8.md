# DX-8 — Every independent error in one run

The roadmap item DX-8 (`docs/planning/ROADMAP_v3.0.0.md`, TDP-2-028): a run
reports every independent error, not the first one. Issue #372.

| | |
|---|---|
| **Status** | landed |
| **Dates** | 2026-12-05 |
| **Line** | 2.4.0 |
| **Depends on** | F-S2 (a compilation owns its state), F-S3 (`SemanticModel`: "not decided" is a state a reader can ask about) |

## Why

A file with four independent mistakes in four functions prints `(1 error)`:

```turf
fn a(): int { immut x: int = "s"; return x; }
fn b(): int { immut y: bool = 3; return 0; }
fn c(): int { return undefined_name; }
fn main(): int { immut z: string = 4; return 0; }
```

The run reports `undefined_name` and stops. The writer fixes it, compiles
again, and meets the next one.

## How errors stop a run

- **`raise()` unwinds.** A `TurfError` records its diagnostic and throws
  `RecoverUnwind` to the innermost recovery point. Most Resolver errors (120
  sites) and about 90 TypeChecker sites raise; the TypeChecker's other 120
  sites call `reportError()`, which records and continues.
- **The driver arms one recovery point per phase.** `runCompilerMain()`
  (`src/driver/main.cpp`) wraps the whole `resolveAll()` and the whole
  `checkAll()` in one `try` each, so the first raise in any declaration ends
  the phase, and a Resolver error ends the run before the TypeChecker starts.
- **Per-declaration recovery already exists**, opt-in (issue #246):
  `resolveAll(Nodes, /*RecoverPerDeclaration=*/true)` and the same for
  `checkAll()`. The query facade (`src/tooling/AnalysisFacade.cpp`) uses it;
  the CLI does not.
- **The parser** recovers per top-level declaration: an error in a body skips
  to the next `fn`/`struct`/... at depth 0.
- **The engine** (`DiagnosticEngine`, `src/frontend/Lexer.h`) keeps at most one
  error per source line and prints sorted by line, so the pre-pass and the
  main pass reporting one mistake twice print it once.

## Decisions

- **A declaration whose resolution failed is not type-checked.** Its nodes are
  partly resolved, and checking them would report what the resolution error
  already explains. Every other declaration is checked.
- **Statements recover on their own.** In a body, a statement whose resolution
  or check raises is abandoned and the next one is processed. A statement the
  Resolver abandoned is marked `ResolutionFailed` in the model and the
  TypeChecker skips it. A failed local `struct`, `enum`, `error`, `machine` or
  `fn` declaration leaves the rest of its block unresolved, since every use of
  its name would be reported.
- **The undecided type.** A variable whose declaration failed stays declared,
  with `UndecidedType` (`src/sema/Types.h`), even when a type is written: the
  written type may be what failed (`immut b: mod::Box = ...` with `mod` not
  imported). It is compatible with every type, and
  `DiagnosticEngine::add()` drops any diagnostic whose text names it, so the
  operator, call, field and comparison checks need no case of their own. It
  is a type, not a model entry: what is undecided is the variable's type, and
  every check already reads a variable's type from its symbol. One mistake,
  one diagnostic. Tools show it as `unknown`: `turf::typeSpelling()`
  (`include/turf/Analysis.h`) is how a type is written for a reader, and
  turf-lsp's hover uses it. A model entry for undecided expressions, which
  would replace both this type and the null an expression gets when a check
  reports and continues, is left to F-S3b (#375).
- **One mistake, one diagnostic, beyond variables too.** A use of a module
  whose `import` failed abandons its statement silently (E027 explains it;
  `ParserState::MissingModules`). A failed array declaration declares its
  name like a variable. A second declaration of a struct (E034) keeps the
  first one's fields (`ParserState::StructDeclaredAt`), so code using the
  first is checked against them. A `pub`/`public` rejected as a name is not
  reported again at its uses. A DX-7 recognized declaration (`x: int = 5;`,
  `let y = 3;`, `int x = 5;`) declares its name like a failed `mut`. A
  `recover ... run` block with an abandoned statement is not also E132.
- **Codegen never runs after an error** (unchanged): every phase that recovers
  only reports.
- **The exit status is unchanged** (F-CLI-1): 1 when there is an error.
- **`--error-limit <n>`**, default 20, 0 for none. The run that reaches it says
  how many errors it did not print. Warnings are not counted.

## Stages

1. **Per declaration in the CLI.** The driver resolves and type-checks with
   per-declaration recovery; the TypeChecker skips the declarations whose
   resolution failed. A pre-pass failure leaves the reporting to the main pass.
   Hoisting (Pass 1) failures still end the phase. **Landed**: the four-function
   file above prints `(4 errors)`; a parse error in one function no longer
   hides a type error in another (`tests/59_independent_errors/`).
2. **Per statement, and the undecided type.** Resolver and TypeChecker
   recover per statement in a body (not inside a `compile_error` test, whose
   first error ends it); a variable whose declaration failed is declared with
   `UndecidedType`. **Landed**: errors inside loops,
   lambdas and `if` bodies are each reported, and the uses of a failed
   variable are not (`tests/59_independent_errors/`).
3. **The parser resynchronizes at the next statement** inside a body, not only
   at the next top-level declaration. With `ParserState::RecoverStatements`
   (set by the driver's main pass and the query facade, never by the pre-pass,
   which compiles bodies), `ParseBlock()` reports a statement that fails and
   skips to the next one (`SkipToNextStatement()`: past its `;`, to the
   block's `}`, or to a statement keyword on a later line). A `mut`/`immut`
   that fails after its name leaves a parse-failed `VarDeclExprAST`, which the
   Resolver declares with `UndecidedType`, so its uses are not reported.
   **Landed.**
4. **`--error-limit`.** Driver interface minor bump (1.17, feature
   `error-limit`); `turf` passes it through; the JSON stream
   (`--diagnostics=json`) is bounded the same way. **Landed.**
5. **Corpus and docs.** Tests with several independent errors per phase; every
   compat-corpus program whose set of codes grows is reviewed and recorded;
   reference (`docs/reference/cli_and_diagnostics.md`), release notes,
   TDP-2-028. **Landed**, TDP-2-028 is marked at the release.

## Compat corpus review

Of the 1552 programs in `tests/compat/2.0/`, one reports a larger set of
codes than `roadmap/v2.4.0` before DX-8:

| Program | Before | After | Review |
|---|---|---|---|
| `09_boss_fights/fail_recursive_struct.tr` | E134 | E134 ×2, E066 | Independent: each `ptr to Node` is its own E134, and `mut check: Node = h.next;` stores a `ptr` in a `Node`. |

Every compiling program in `tests/`, `showcase/` and `examples/` (817)
compiles to the same `-O0` IR as before DX-8, with the compiler's own path
normalized.

## Verification

Per stage: the suite, `turf-api-tests`, diagnostic snapshots, the compat
corpus (`scripts/check/compat_corpus_check.py`), and IR identical over the
corpus of compiling programs (no stage changes what a correct program
compiles to). Full `verify.sh` before the merge.
