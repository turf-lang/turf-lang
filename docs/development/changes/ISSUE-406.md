# ISSUE-406: error return traces and closed error sets

| | |
|---|---|
| **Status** | in progress: part 1 of 3 |
| **Dates** | started 2027-01-02 |
| **Line** | 2.5.0 |
| **Design** | [TDP-2-013](https://turflang.org/tdp/2-013) |
| **Frozen decisions** | F-ERR-1, F-ERR-2 (new) |

## Why

An error that reached the top of a program was lost. `main` could be declared
`!int` or `!void`, but the process exited with 0 or 1 by accident and printed
nothing.

## Language semantics

### Old behaviour

`fn main(): !int { return 7; }` exited 1. A `main` that returned an error, or
passed one on with `try`, exited 0 and printed nothing.

### New behaviour

**Part 1.** A `!int` main exits with its value and a `!void` main with 0. On an
error either prints `error: ` and the message to stderr, or the qualified name
(`ConfigError::NotFound`) when there is no message, and exits 1.

The hint of E095 in a `main` that returns `int` or `void` offers `!int` or `!void`.

### Is this breaking?

No program that gave a right result changes. 2.0 compiled a `main` with any
return type, so other `!T` are not rejected: they exit with the value of a number,
`bool` or `char`, and with 0 for anything else, which was the low byte of a struct.

## Compiler architecture

- **Codegen** · `WrapMainWithRuntimeBootstrap()` takes the `FallibleValue` apart.
  The wrapper sees only LLVM types, so `MainStatus` records what `T` was.
- **TypeChecker** · the E095 hint in `main`.

## Runtime changes

- `runtime/turfrt_error.c`: `turf_rt_report_error()`. `TurfErrorValue` in
  `turfrt.h` mirrors `getErrorValueType()`.

## Standard-library changes

None

## New invariants

None

## Removed assumptions

- "The `main` wrapper has the type of the user's `main`, except for `void`."

## Tests

- `tests/25_errors/31_main_returns_fallible.tr`, `32_main_returns_fallible_void.tr`,
  `fail_main_returns_error_bare.tr`, `fail_main_returns_error_message.tr`
- `scripts/smoke/runtime_smoke.sh` and its PowerShell twin, check 8: exact exit
  status and report at `-O0` and `-O2`

## Known pitfalls

- `turf_rt_shutdown()` runs on both ways out of the wrapper.

## Handbook impact

The chapter on errors says `try` cannot be used in `main`.

## Related records

[LEC-004](LEC-004.md), which added `try`
