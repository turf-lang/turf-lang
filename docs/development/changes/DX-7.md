# DX-7 — Messages that recognize the intent

The roadmap item DX-7 (`docs/planning/ROADMAP_v3.0.0.md`, TDP-2-028): the
commonest mistakes are recognized for what the writer meant, before the
parser would say "I expected a `;`". Issue #371.

| | |
|---|---|
| **Status** | landed |
| **Dates** | 2026-11-30 |
| **Line** | 2.4.0 |
| **Depends on** | DX-5 (labelled spans), DX-6 (notes with their lines), TDP-2-001 (checked fixes) |

## Why

A forgotten `mut` was E102 "I expected a `;`" at the `:`. `int x = 5;` was
E110 with a hint about generic type arguments. An unclosed `(` was reported
at the `;` after it, an unclosed `{` at the function's own brace, and
`func f()` was one error followed by two more about what came after it.

## How the set was chosen

From the SL-3 corpus (`scripts/slm/slm_benchmark/corpus/`, 480 mutated
programs in 45 kinds, `fail_test` and `hard_negative` left out) and the
mutation kinds of turf-fuzz (`tier0/mutate.py`: `delete_semicolon`,
`swap_type`, `drop_closing_brace`, `typo_identifier`, and token deletion,
which removes a `mut`). Each kind was compiled before and after, and the set
is the kinds whose first diagnostic named a different mistake than the one
made. The kinds the roadmap names come first; the corpus decided their
spellings and which other spellings to add.

| Corpus kind | Cases | Before | After | With a fix |
|---|---|---|---|---|
| `foreign_decl_var` (`var x = 1`) | 13 | E103 | E202 | 13 |
| `foreign_decl_let` (`let x: int = 1`) | 12 | E103 | E202 | 4 |
| `foreign_decl_auto` | 11 | E103 | E202 | 3 |
| `foreign_decl_const` (`const x: int`, `const int x`) | 11 | E102, E103 | E202 | 10 |
| `foreign_decl_walrus` (`x := 1`) | 11 | E102 | E202 | 3 |
| `foreign_decl_let_mut` | 10 | E102 | E202 | 10 |
| `foreign_const_keyword` | 9 | E103 | E202 | 9 |
| `foreign_field_c` (`int count;`) | 10 | E108 | E204 | 10 |
| `foreign_param_c` (`fn f(int x)`, `fn<T> f(T x)`) | 10 | E108, E106 | E204 on 8 (not `Box<string> b`, `T[N] a`) | 8 |
| `foreign_decl_c` (`int x = 1`, `Point p = ...`) | 10 | E103, E110, E102 | E204 on 6 (not `&?Node p`, `void* p`, `Wrap<T> c`) | 3 |
| `foreign_fn_keyword` (`func`, `def`, `fun`) | 10 | E014 + 2 more | E014 alone | 10 |
| `drop_paren` | 11 | E104 at the `;` | E104 at the `(` | 4 |
| `drop_closing_brace` | 10 | E104 at the outer block | E104 at the block left open (5); E105 in a struct (5) | 0 |
| `foreign_cast_c` (`(string)x`, `float(x)`) | 12 | E110, hint about generics | E205 | 10 |
| `foreign_cast_call` (`int(x)`) | 10 | E110, E103, E041 | E205 on 7 (not `ptr(p)`, an enum `Direction(i)`) | 4 |
| `foreign_return_arrow` (`) -> int`) | 12 | E106, no fix | E206 | 12 |
| `foreign_logic_word` (`and`, `or`, `not`) | 10 | E107, E104 | E207 on the 1 real case; 9 are the mutator turning the `!` of a fallible return type into `not` (`fn f(): not int`), still E107 | 1 |
| `foreign_array_brace` (`= {1, 2}`) | 10 | E103 | E208 | 10 |

A `let`, `auto` or `:=` has a fix only where one reading compiles (below), so
the rest of those cases get the hint alone, by design.

`=` for `==` (E203) is not a corpus kind; the roadmap names it.

Not in the set, with their counts: `print`/`println` (11, E041, an unknown
function, which already names the mistake), `new T()` (7, E102),
`switch`/`case`/`break`, `.length`/`.toString()` (the method's own
diagnostics), a `#` comment.

## How it works

- **E201 declaration without `mut` or `immut`** (`x: int = 5;`): a name then
  `:` at a statement's start (Turf has no labels). `ReportDeclarationMistake()`
  in `ParserStmt.cpp`, before the statement is parsed as an expression.
- **E202 declaration written in another language's way**: `let`, `var`,
  `const`, `val`, `auto`, `let mut`, `x := v`. Where the word says which it
  means, that is the fix (`var`, `let mut` → `mut`; `const`, `val` → `immut`);
  `const int x` is fixed as a whole, `immut x: int`.
- **E203 `=` where a condition compares**: `TypeChecker::checkCondition()`,
  for an `AssignmentExprAST` condition whose type is not `bool`. A `bool`
  assignment (`if b = true`) has compiled since 2.0 and still does.
- **E204 type written before the name**: `ReportTypeBeforeName()`, at a
  statement's start, after `mut`/`immut`, at each parameter and at a field. A
  built-in type or `ptr`, or a capitalized word at a statement's start
  (`Point p`), or any word in a parameter list (`T x`). For a parameter list
  or a run of fields the fix rewrites all of them, since the parser stops at
  the first and a fix for it alone fails its re-check on the next.
- **E205 conversion written as a cast**: `(int)x` at the start of a
  parenthesised expression (`ReportCStyleCast()`) and `int(x)` where a built-in
  type starts an expression (`ReportCallStyleCast()`). The fix is `x to int`,
  in parentheses unless the cast already was the whole of a pair of them; its
  operand is one token, or a parenthesised expression on the same line. The
  Fix Score does not count `int(` as a call.
- **E206 `->` before a return type**: where a function, method, operator or
  extern declaration expects the return type's `:` (`ReportArrowReturnType()`).
  The fix is `): int`.
- **E207 word written for a logical operator**: `and`/`or` where the binary
  operator loop looks for the next operator (`ReportWordOperator()`; a word
  never follows a complete expression), `not` before an operand, unless
  something named `not` is in scope. The fixes are `&&`, `||` and `!`.
- **E208 array written with braces**: a `{` where an expression starts,
  closed on the same line with no `;` inside and something between, after `=`,
  `(`, `,`, `[` or `return` (`ReportBraceArray()`). Anywhere else a `{` is a
  misplaced block (`defer { }`) and keeps its E103.
- **Two readings.** Whether a variable is `mut` or `immut` is the writer's
  choice, so `let`, `auto`, `:=`, E201 and E204 without a modifier offer both
  as fix alternatives (`OfferBothModifiers()`). The compiler re-checks each and
  shows a fix only when exactly one compiles: a variable assigned again later
  gets `mut`; one never assigned again compiles either way and gets the hint
  alone, which names both.
- **`func f()`**: E014 is reported with `TurfError::report()`, which does not
  unwind, and the rest is parsed as the function it is (`ParseFuncDef()` with
  `ForeignKeywordLoc`). `AtForeignFunctionKeyword()` makes every top-level
  loop (both driver passes, the module loop and the query facade) treat it as
  the start of a declaration, so its name is declared and nothing after it is
  reported again.
- **An unclosed `(`** is reported at the `(` (`ReportUnclosedParen()`), with
  the place the parser gave up as a related span. A `)` before a `;` on the
  same line is the fix, which the re-check drops when another `(` is the one
  left open.
- **An unclosed `{`**: the parser only notices at the end of the file, at the
  outermost block still open. `ReportUnclosedBlock()` reads the indentation
  from that block down: the first line-leading `}` indented unlike the line
  that opened the block it closes marks that block as the one left open, and
  that `}` is a note ("this `}` is indented like an outer block"). The message
  no longer names a line in words (DX-6).

## Tests

- `tests/01_syntax/`: `fail_declaration_without_mut*.tr`,
  `fail_foreign_*_declaration*.tr`, `fail_foreign_const_type_first.tr`,
  `fail_type_before_*.tr`, `fail_unclosed_paren_reported_where_opened.tr`,
  `fail_function_keyword_reported_with_later_resolve_error.tr` (no E041 now).
- `tests/01_syntax/`: `fail_c_style_cast*.tr`,
  `fail_type_called_as_conversion.tr`, `fail_arrow_return_type.tr`,
  `fail_word_*_operator*.tr`, `variable_named_not_is_still_a_name.tr`,
  `fail_brace_array_literal.tr`; `fail_syntax_error_in_body_calls_not_unknown.tr`
  keeps `defer { }` an E103.
- `tests/03_typechecker/fail_assignment_in_condition.tr` and
  `assignment_of_bool_in_condition_compiles.tr`.
- `turf-api-tests` `testRecognizedIntent`: code, message, hint and position of
  each, no E041/E103 after `func`, and an unclosed `{` reported at the inner
  block with the stray `}` as a related location (in the API tests because
  `turf fmt`, which CI runs over `tests/`, would reindent such a file).
- `tests/snapshots/diagnostics/E201`–`E208`, `E104`.

## Known pitfalls

- `turf fmt` indents by brackets, so in a formatted file the `}` that took
  another block's place is indented like that block, and an unclosed `{` is
  reported at the outermost block again. The reading helps where a `}` was
  deleted from code that was formatted before.
- `not(x)` stays a call: a function named `not` may be declared further down.

- A struct whose `}` is missing runs into the next declaration and is still
  E105 ("a `,` or a `}` after this field"); the indentation reading is only
  done for a block.
- A fix is checked against the errors the compile reported. While a function
  stops at its first error (DX-8), a second mistake of the same kind later in
  it makes the first one's fix fail its re-check, and no fix is shown.
- E204 needs the type to be one word: `Box<string> b`, `T[N] a`, `&?Node p`
  and `void* p` are reported as before.
- E204 at a statement's start needs a capitalized type name. A lowercase
  user type (`point p = ...`) is not recognized; Turf's naming convention
  makes that rare.
