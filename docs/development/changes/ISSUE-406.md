# ISSUE-406: error return traces and closed error sets

| | |
|---|---|
| **Status** | done |
| **Dates** | started 2027-01-02 |
| **Line** | 2.5.0 |
| **Design** | [TDP-2-013](https://turflang.org/tdp/2-013) |
| **Frozen decisions** | F-ERR-1, F-ERR-2 (new), F-ERR-3 (new), F-ERR-4 (new) |

## Why

An error that reached the top of a program was lost. `main` could be declared
`!int` or `!void`, but the process exited with 0 or 1 by accident and printed
nothing.

A `!T` did not say which errors it can return, so a `compare` over one always needed
an `otherwise`, and a new error was never pointed out to the callers.

## Language semantics

### Old behaviour

`fn main(): !int { return 7; }` exited 1. A `main` that returned an error, or
passed one on with `try`, exited 0 and printed nothing.

### New behaviour

**Part 1.** A `!int` main exits with its value and a `!void` main with 0. On an
error either prints `error: ` and the message to stderr, or the qualified name
(`ConfigError::NotFound`) when there is no message, and exits 1.

**Part 2, AN-9.** The report lists each `try` the error came through:

```text
error: file not found: config.toml
  returned from read_config   at config.tr:6
  returned from load_settings at settings.tr:3
  returned from main          at chain.tr:3
```

The newest 32 steps are kept and a line counts the others. A `recover` discards
the trace, `return err;` included. A lambda is named `a lambda`.

**Part 3, F-15b.** A function may list the errors it can return:

```turflang
fn read_config(path: string): !Config error { ConfigError, NetError::Timeout } { ... }
```

It returns no other (E211), and a `compare` over the `err` of a call to it needs no
`otherwise` once it covers them. `FREEZE.md` §6.18 has the rules. Choices the issue
left open:

- An `operator` may have a set. A lambda and a function type may not.
- A pattern for an error the call does not list is E092, as for a declared error type.
- An entry listed twice, and a type listed with one of its variants, is E210.
- `err` may not be given an error its call does not list (E066).
- A `pub` function may not list a private error type (E089).

The hint of E095 in a `main` that returns `int` or `void` offers `!int` or `!void`.

### Is this breaking?

No program that gave a right result changes. 2.0 compiled a `main` with any
return type, so other `!T` are not rejected: they exit with the value of a number,
`bool` or `char`, and with 0 for anything else, which was the low byte of a struct.

## Compiler architecture

- **Codegen** · `WrapMainWithRuntimeBootstrap()` takes the `FallibleValue` apart.
  The wrapper sees only LLVM types, so `MainStatus` records what `T` was.
- **Codegen** · a failing `try` calls `turf_rt_trace_error()` with a constant for its
  place, and `recover as err` calls `turf_rt_forget_trace()`. `%TurfErrorValue` has a
  fourth field, `trace`. `%FallibleValue` is unchanged.
- **TypeChecker** · the E095 hint in `main`.
- **Parser** · `ParseErrorSet()`; `FuncDefExprAST::ErrorSet` holds the names.
- **Resolver** · `resolveErrorSet()` (`ResolverErrorSet.cpp`) gives the `ErrorSet`.
- **TypeChecker** · `TypeCheckerErrorSet.cpp` checks what leaves the function;
  `PatternCoverage` takes the set as the values an `err` can have.
- **Codegen** · nothing for sets. `return` of an error that is not a variant or a
  variable (`c give E::A otherwise E::B`, a call, a field) gave a success holding the
  error's address, in every version so far. It now asks the TypeChecker
  (`Fact::ReturnsError`).

## Runtime changes

- `runtime/turfrt_error.c`: `turf_rt_report_error()`, `turf_rt_trace_error()` and
  `turf_rt_forget_trace()`. The first `try` allocates a copy of the error and a trace
  that grows from 4 steps to 32, both on the GC heap. `TurfErrorValue` in
  `turfrt.h` mirrors `getErrorValueType()`.

## Standard-library changes

None

## New invariants

- INV-ERR-3: an error value with a trace has one owner.
- INV-ERR-4: the `err` of a call with an error set holds only listed errors.

## Removed assumptions

- "The `main` wrapper has the type of the user's `main`, except for `void`."
- "Every `try` hands on the same `TurfErrorValue*`." The first one hands on a copy.

## Tests

- `tests/25_errors/31_main_returns_fallible.tr`, `32_main_returns_fallible_void.tr`,
  `fail_main_returns_error_bare.tr`, `fail_main_returns_error_message.tr`
- `scripts/smoke/runtime_smoke.sh` and its PowerShell twin, check 8: exact exit
  status and report at `-O0` and `-O2`

- `tests/25_errors/33_error_sets.tr`, `error_sets_rejected.tr`, `fail_error_set_*.tr`
- `tests/25_errors/34_return_error_expression.tr`
- `tests/25_errors/fail_error_trace_*.tr`, `tests/41_gc/fail_error_trace_survives_collection.tr`

## Performance

A `try` that succeeds costs what it did. `scripts/dev/bench.py --runs 3`, Apple arm64
(10 cores), Release, minimum seconds, without traces and with them:

| Benchmark | Before | After |
|---|---|---|
| a loop of 1.2 billion successful `try`s (7 alternating runs) | 1.10 | 1.10 |
| gc_alloc (10 alternating runs) | 0.61 | 0.61 |
| json_roundtrip | 0.406 | 0.403 |
| map_churn | 0.531 | 0.532 |
| particles | 0.019 | 0.018 |
| strings | 0.972 | 0.839 |
| structs | 0.361 | 0.366 |
| compile_stdlib_check | 1.425 | 1.465 |

`strings` uses no `try`; its difference is the noise of three runs. `compile_showcase`
was not measured: a library it links is missing on that machine.

## Known pitfalls

- A bare `E::V` is a constant in read-only memory, so a trace is never written to an
  error value that has none. One buffer for the whole program does not work either: a
  `defer` can raise and handle an error while another is on its way up.
- Two error types can share a name across modules. `ErrorSet::shown()` adds the module
  then, and `PatternCoverage` tells them apart by that name.
- E169 does not see an error returned as a call's result or a field. It now sees one
  returned from a `compare` arm or a `give ... otherwise`.
- `turf_rt_shutdown()` runs on both ways out of the wrapper.

## Handbook impact

The chapter on errors says `try` cannot be used in `main`, and that an `err` always
needs `otherwise`.

## Related records

[LEC-004](LEC-004.md), which added `try`
