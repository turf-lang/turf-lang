# F-S3b — Type syntax separate from semantic types

The architecture item F-S3b (`docs/planning/ROADMAP_v3.0.0.md` Part 6). Internal:
no program compiles, runs or is diagnosed differently.

| | |
|---|---|
| **Status** | landed (stages 1 and 2) |
| **Dates** | 2026-12-05 to 2026-12-06 |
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

Stage 1 left the AST holding `TurfType` objects, the parser's, and two names
the Resolver still rewrote on the node; stage 2 removes both.

## Stage 2: a type-syntax layer (landed)

- **`TypeRepr`** (`src/frontend/TypeRepr.h`). `ParseType()` builds type
  syntax: a builtin keyword, a name with its module and type arguments as
  written, a pointer or reference, an array (a size or a size parameter), a
  function type, `!T`, and the parser's own reference to a type parameter
  (a lambda's `::<T>` forwarding). Each records where it starts; a name also
  where the name itself is. Every AST type field holds one; the kinds that
  are both syntax and semantics take their type as a template argument
  (`WrittenField`/`StructField`, `WrittenParam`/`ParamDecl`,
  `WrittenErrorVariant`/`ErrorVariantInfo`). It is immutable and shared, and
  deliberately not polymorphic, so a `dynamic_cast` from one to a `TurfType`
  class does not compile (one did, silently, while the AST was converted).
- **`lowerSyntax()`** builds the type a syntax names with nothing resolved:
  the parser's provisional registrations, and the answer the `sem::`
  accessors give for a node the Resolver never reached (DX-8 recovery). It
  is computed once per `TypeRepr` and kept by it, so a raw pointer into the
  answer lives as long as the syntax.
- **Resolution from syntax.** `Resolver::resolveSilently()` (was
  `resolveTypeSpellingsSilently()`) and `Resolver::resolveWritten()` (was
  `validateNamedType()`) read a `TypeRepr`. A name in the enclosing
  declaration's type parameters becomes a `TurfGenericParamType` there and
  then, so a semantic type never holds a type parameter as a `NamedType`;
  `substituteTypeParams()` is gone, and `TypeWalk::substitute()` matches only
  `TurfGenericParamType`. Pass 1b keeps what it resolved by syntax node
  (`Pass1bResolved_`); pass 2 resolves the same syntax again, taking those as
  resolved -- the chain the type object's own mark used to carry. A
  monomorphized clone's types (and a duplicate declaration's registered ones)
  are resolved already and only checked (`checkResolvedType()`).
- **`NamedType`/`GenericType` are semantic only**: a `TypeIdentity` and
  nothing else. The spelled module, the `Resolved`/`BaseResolved` flags,
  `isResolvedIdentity()`, `isBaseResolved()`, `resolvedAs()` and
  `withResolvedBase()` are deleted. A name nothing could resolve, already
  reported, keeps its written name.
- **Names recorded, not rewritten.** The `Left` of `Left::Right`
  (`resolveLeftTypeTo()`, deleted) is `sem::leftName()`/`leftTypeIdentity()`;
  a method's receiver (`Func->setName("m::Pt.twice")` in pass 1b) is
  `sem::functionName()`, with `sem::sourceName()` for messages.
- **Interning** (`TypeTable`, `src/sema/Types.h`). A structural semantic type
  -- a name, a generic instantiation, a pointer, reference or nullable
  reference, an array, a function type, `!T`, a type parameter, a size value
  -- is built only by the table (its constructors take a `TypeTableKey` only
  the table makes), once per structure: equal types are one object, and
  `isEquivalent()` answers the same pointer first. Entries are held weakly
  and swept, for a long-lived turf-lsp. The primitives were singletons
  already; a struct, enum, machine or error type is a declaration's registry
  entry and is not interned.
- **turf-lsp** (branch `feat/turf-lang-375`): `SemanticQuery` reads the
  written types as `TypeRepr` (`spelling()` for a token's length and hover
  text). It now sees a scope access's and a method's names as written, not
  their identities.

Not done: DX-8's note on the issue -- a model entry for "this expression's
type was not decided" in place of `UndecidedType` and
`DiagnosticEngine::add()`'s cascade filter. It changes which diagnostics are
reported, which this item promised not to, so it stays its own change.

## Verification

- `-O0` IR byte-identical, and the same exit status and diagnostic codes, for
  all 1,603 programs of `tests/`, `showcase/` and `examples/` (822 of which
  emit IR), before and after.
- The suite (1,788 passed), the 2.0 compat corpus, the diagnostic snapshots and
  `turf-api-tests` unchanged.
- Stage 2, after each of its four steps (the AST on `TypeRepr`; resolution
  from syntax; interning; the two names): `-O0` IR, exit status and the full
  diagnostic text, not only the codes, identical for the same 1,603
  programs; the suite, the diagnostic snapshots and `turf-api-tests`
  unchanged. Compile time unchanged (0.06 s for `showcase/kv_store_server.tr`
  before and after).

## Known pitfalls

- A new reader of a written type must decide which it wants. `getWrittenTypePtr()`,
  `getDestTypePtr()`, `getFields()` and friends are syntax (`TypeRepr`); the
  `sem::` accessors and `resolvedFieldsOf()` are the meaning. The same holds
  for `ScopeAccessExprAST::getLeftName()` (`sem::leftName()`) and
  `FuncDefExprAST::getName()` (`sem::functionName()`). Reading the
  spelling where the meaning was wanted works for a main-file type (whose
  identity is its bare name) and fails only for a module's, so test with a
  type from an imported module.
- A new node kind that holds a written type needs a slot, a `sem::` accessor,
  a recording site in the Resolver (`resolveTypeAt()`), and a case in the
  Monomorphizer's `substituteTypesInBody()` if a type parameter can appear in
  it.
- `sem::params()`, `resolvedFieldsOf()` and `resolvedVariantsOf()` return by
  value (the answer for a node nothing resolved is built from its syntax).
  Never keep a reference or pointer into the vector past the expression:
  two such references (a layout-cycle note, an overload candidate's
  parameter) dangled until stage 2's verification caught them.
- A structural type is built with `TypeTable::...()`; `std::make_shared` of
  one does not compile.
