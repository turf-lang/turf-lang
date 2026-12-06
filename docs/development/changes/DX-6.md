# DX-6 — Notes that show the related code

The roadmap item DX-6 (`docs/planning/ROADMAP_v3.0.0.md`, TDP-2-028): a related
location is printed with its own source line. Issue #371.

| | |
|---|---|
| **Status** | landed |
| **Dates** | 2026-11-30 |
| **Line** | 2.4.0 |
| **Depends on** | DX-5 (secondary spans), DX-10 (snapshots) |

## Why

DX-5 draws the related locations it can as secondary spans: in the
diagnostic's own file, on its line or an earlier one. Every other one (in
another file, on a later line, past the first three) was a `Note:` with words
and a `file:line:col`, so the reader opened the other file to see what
"declared here" or "imports `cycle_a_module` here" pointed at.

## How it works

- **A note prints its line.** `printDiag()` (`Lexer.cpp`) follows each note
  with the line it points at, underlined `───` from its column, through
  `renderNoteLine()`, the gutter and colours of the snippet. The note's place is
  set off with ` · `, as on the code line.
- **Up to five.** An instantiation chain is five notes, each a place worth
  seeing (`MaxNoteSnippets`); a note past those is its line of words only.
- **A signature is already code.** `RelatedLocation::ShowSource` (`Lexer.h`) is
  `false` for a note whose words are a function's signature (`candidate:`,
  `overload:`, `declared:`, the overload sites of `TypeCheckerCall.cpp`), or a
  list of candidates would print every signature twice.
  `withRelated(const RelatedLocation &)` on `TurfError` and `TurfWarning` keeps
  the flag where the type checker copies its related locations into an error.
- **A dependency's module names its file.** A note about a declaration in a
  dependency's module carries the module's identity (`geometry/geometry`).
  `ResolveModuleFile()` finds a module by its import *name* and found nothing
  for an identity, so the note said `<module geometry/geometry>` and had no line
  to show. `LoadedModuleFile()` (`Parser.h`) answers from what the parser
  loaded for that identity; `InModuleFile()` and `candidateLocation()` ask it
  first.
- **JSON is unchanged.** `related` already carried every location.

## Tests

- `tests/snapshots/diagnostics/`: E019, E025, E069, E088 and E182 carry notes.
- `tests/38_monomorphization/fail_generic_requires_operator.tr` pins the
  instantiation chain's anchor on the code line, now that the chain's notes
  show lines of `set.tr`.

## Known pitfalls

- A note whose location has no file is shown in the diagnostic's file. A raise
  site whose related location is in another module must say which file.
- A note into a file the compiler never read (a location it made up) has no
  line to show and stays words only.
