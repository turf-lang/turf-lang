# F-S3b — Type syntax separate from semantic types

The architecture item F-S3b (`docs/planning/ROADMAP_v3.0.0.md` Part 6). Internal:
no program compiles, runs or is diagnosed differently.

| | |
|---|---|
| **Status** | stage 1 landed; stage 2 open |
| **Dates** | 2026-12-05 |
| **Line** | 2.4.0 |
| **Depends on** | F-S3 (the `SemanticModel`) |
| **Needed by** | F-S4c/d (TIR's immutable type table) |

Issue #375.

## Why

F-S3 moved what the passes decide about a node off the AST. One level down,
inside the types, the Resolver still rewrote the parser's type objects in place:
`NamedType::resolveTo()` and `GenericType::resolveBaseTo()` turned a spelling
(`Node`) into its identity (`json::Node`) on the object the parser built.

- **Correctness rested on sharing.** One parsed type object was held by the AST
  node, the registered `TurfStructType`/`TurfUserErrorType` and the function
  symbol, so one rewrite reached all three. A copy taken before resolution
  silently missed it.
- **The written spelling was lost.** After resolution `getName()` returned the
  identity, so a tool reading a written type (turf-lsp's spans and hover text,
  `ASTDiff`) saw the resolved name.
- **Order dependence.** A reader saw a spelling or an identity in the same
  object depending on when it ran.

## Stage 1: copy-on-resolve (landed)

A type the parser builds is never modified (INV-TYPE-4).

- `Types.h`: `resolveTo()` and `resolveBaseTo()` are gone. A `NamedType`'s and
  a `GenericType`'s resolved state is fixed at construction; resolving one
  builds another (`NamedType::resolvedAs()`, `GenericType::withResolvedBase()`).
- `TypeWalk::mapNamed()` rebuilds a type with each `NamedType`/`GenericType`
  replaced, returning the same object when nothing changed, with
  `withPointee()`/`withElement()` for one level. `resolveTypeSpellingsSilently()`
  is `mapNamed()` over `tryResolveTypeSpelling()`; `validateNamedType()` checks
  the same positions it always did and returns the resolved type. Both are
  `[[nodiscard]]`.
- **Where the result goes.** A type written at a node is recorded in the
  `SemanticModel` (`SemanticModel::resolvedWritten()`, one slot per written
  type: `sem::TypeSlot::Own`, `Left`, `listed(I)`), read with
  `sem::declaredTypePtr()`, `sem::elementType()`, `sem::destType()`,
  `sem::typeArg()`, `sem::patternType()`, `sem::leftType()`,
  `sem::resolvedWrittenList()` and `sem::externParams()`; a function's
  signature with `setResolvedSignature()`, now for every function. A
  declaration's types are registered: pass 1b and `visitStructDecl()` replace
  the struct's `TurfStructType` with one holding the resolved fields
  (`registerResolvedFields()`), and pass 1b and `visitErrorDecl()` replace the
  error type in both registries (`registerResolvedPayloads()`), each only for
  the declaration registered under the name, never for a duplicate (E034).
  `resolvedFieldsOf()` reads the registered fields for every struct, not only a
  generic one, and `resolvedVariantsOf()` is its error-type twin.
- **Resolution stays incremental.** Pass 1b resolves silently; pass 2 validates
  the type as resolved so far and records the result. That is exactly the
  chain of rewrites the in-place version made, so it reports the same
  diagnostics.
- **Readers sorted.** A reader that wants the meaning reads the model or the
  registry: the TypeChecker's casts, `sizeof`, arrays, patterns, call type
  arguments, extern signatures and error payloads; Codegen's struct bodies,
  casts, `sizeof`, arrays and extern prototypes; the flow analyses' casts; the
  layout-cycle check and the field-visibility check. A reader that wants the
  spelling keeps the node: `ASTPrinter`, `ASTDiff`, turf-lsp's semantic tokens
  and hover, and the `sizeof(variable)` check.
- **Monomorphized clones.** A clone is resolved in its template's module with
  bare spellings taken as the call site's, so a spelling the template wrote has
  to reach it already resolved; before this it did, by sharing the template's
  rewritten objects. Now `sem::resolvedWritten()` answers a clone with no entry
  of its own from the node it was copied from (`getClonedFrom()`), and the
  Monomorphizer records the clone's substituted types under the clone's ids,
  substituting what the template's resolved to (`sem::params()` of the
  template, its slots, `resolvedFieldsOf()` of a generic struct). It no longer
  writes a clone's written types, except an instantiated struct's fields, which
  it synthesizes from the template's resolved ones.
- The AST setters only the Monomorphizer used (`setWrittenType()`,
  `setDestType()`, `setTypeArg()`, `setElementTypePtr()`,
  `setWrittenReturnType()`, `mutWrittenParams()`, `getVariantInfosMut()`) are
  gone.

Not covered: a `ScopeAccessExprAST`'s `LeftName` (`resolveLeftTypeTo()`) and a
method's receiver name (`Func->setName()`) are still rewritten to identities on
the node. They are strings, not type objects; moving them belongs with stage 2.

## Stage 2: a type-syntax layer (open)

- The parser produces type syntax (`TypeRepr`) on the AST; `TurfType` is
  semantic only, so a syntax tree cannot hold a resolved type by construction,
  and `isResolvedIdentity()` goes.
- All `ParseType()` callers, the AST type fields, `ASTDiff`, the
  Monomorphizer's substitution and turf-lsp's `SemanticQuery` move to
  `TypeRepr`.
- Semantic types are interned, so equality of resolved types is identity.
- DX-8's note on the issue: a model entry for "this expression's type was not
  decided" could replace `UndecidedType` and `DiagnosticEngine::add()`'s
  cascade filter.

## Verification (stage 1)

- `-O0` IR byte-identical, and the same exit status and diagnostic codes, for
  all 1,603 programs of `tests/`, `showcase/` and `examples/` (822 of which
  emit IR), before and after.
- The suite (1,788 passed), the 2.0 compat corpus, the diagnostic snapshots and
  `turf-api-tests` unchanged.

## Known pitfalls

- A new reader of a written type must decide which it wants. `getWrittenTypePtr()`,
  `getDestTypePtr()`, `getFields()` and friends are the spelling; the
  `sem::` accessors and `resolvedFieldsOf()` are the meaning. Reading the
  spelling where the meaning was wanted works for a main-file type (whose
  identity is its bare name) and fails only for a module's, so test with a
  type from an imported module.
- A new node kind that holds a written type needs a slot, a `sem::` accessor,
  a recording site in the Resolver, and a case in the Monomorphizer's
  `substituteTypesInBody()` if a type parameter can appear in it.
