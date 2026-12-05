# F-S3 — The `SemanticModel`

The architecture item F-S3 (`docs/planning/ROADMAP_v3.0.0.md` Part 6,
`docs/planning/ARCHITECTURE_SIMPLIFICATION.md` phase 3). Internal: no program
compiles, runs or is diagnosed differently.

| | |
|---|---|
| **Status** | landed |
| **Dates** | 2026-11-30 |
| **Line** | 2.4.0 |
| **Depends on** | F-S2 (a compilation owns its state), F-S4a (`AnalysisFacts`, the first side table) |
| **Needed by** | DX-8 (#372): every independent error in one run |

Issue #370. Folds in D18 (two type-inference engines,
`docs/archive/ARCHITECTURE_OVERHAUL.md` §27) and the generic-substitution split
(`ARCHITECTURE_SIMPLIFICATION.md` §6).

## Why

The Resolver and the TypeChecker write their results onto the AST: about thirty
kinds of field (`ResolvedSymbol`, `ResolvedCallTarget`, `ResolvedCandidates`,
`GenericSubstitution`, `ConstructedType`, a written type replaced through
`setTypePtr()`, ...), read some 800 times by later passes, the query facade and
turf-lsp. Three things follow.

- **No defined state after an error.** A node a phase stopped short of has
  whatever fields the phase reached, and a later reader cannot tell "not
  resolved" from "resolved to nothing". DX-8 continues past an error, so it
  needs to ask the question and get an answer.
- **Two type-inference engines (D18).** The TypeChecker records a type for each
  expression it checks; Codegen never reads it and re-derives types with
  `getExprType()` (`src/codegen/CodegenCore.cpp`, about 600 lines, 59 call
  sites), which rebuilds mangled names to find a call's return type, unifies a
  template's parameters against argument types itself, and falls back to
  Codegen's own scope. The two have disagreed with user-visible results (a
  string-returning module call compared with pointers instead of `strcmp`;
  `typeof('a')`, which is why `FuncCallExprAST::TypeOfOperand` exists).
- **The generic-substitution split.** A generic struct's field types exist twice,
  on its declaration node (rewritten by the Resolver) and in its registered
  `TurfStructType`, and code that reads one can see a different answer from
  code that reads the other (`isOrWrapsGenericParam()`'s NamedType fallback).

## Decision (D-30, owner, 2026-11-30)

**Side tables, not mutation in place.** The AST holds what the parser built.
A `SemanticModel`, owned by the compilation the way its `SymbolTable` (F-S2) and
`AnalysisFacts` (F-S4a) are, holds what resolution and type checking decide.

- **Keyed by node id** (`ExprAST::getNodeID()`), never by pointer. Ids are unique
  in a process and never reused, so the pre-pass and main-pass trees, a nested
  analysis (a compiler fix's re-check) and a freed tree can never alias an entry.
- **A monomorphized clone is a new tree** with new ids and its own entries. It
  is syntax a semantic pass synthesized, resolved and checked like any other;
  the template's entries are never overwritten for it.
- **The entry is the state.** A node with no entry was not decided: the phase
  never reached it, or stopped at an error there. A reader asks the model and
  handles "no entry"; it never infers one. DX-8 marks a statement whose
  resolution stopped at an error (`ResolutionFailed`), and gives a variable
  whose declaration failed the undecided type (`UndecidedType`); see
  `docs/development/changes/DX-8.md`.
- **One type-inference engine.** The TypeChecker's type for an expression is the
  type Codegen lowers. Codegen has no inference of its own.
- **One copy of a generic struct's field types**: the registered
  `TurfStructType`'s. The declaration node keeps the fields as written.
- **Tools read the model through the facade** (`include/turf/Analysis.h`), not
  AST fields: turf-lsp moves to facade queries before the fields go, so each
  stage leaves the consumer fixtures green.

Rejected: keeping the fields on the nodes, grouped in one per-node struct only
the passes write. Less work, but the AST still carries semantics, a re-check
still overwrites a node in place, and DX-8 still cannot tell "undecided" from
"decided".

## What the model holds

| Group | Where it was before F-S3 | Written by |
|---|---|---|
| Expression types | `TypeChecker::NodeTypes_` (keyed by pointer), `TypeOfOperand`, `IndirectCalleeType`, `CachedType`, `FieldTypes`, `ResolvedSuccessType` | TypeChecker |
| Resolved written types | `setTypePtr()` / `setReturnType()` / `setElementTypePtr()` on declarations | Resolver, Monomorphizer |
| Symbols | `ResolvedSymbol`, `ResolvedVar`, `ResolvedLoopVar`, `ResolvedValueVar`, `ResolvedIndexVar`, `ResolvedConstant`, `ResolvedDef`, `ResolvedKind`, `IsStructName`, `Captures`, `CaptureReads` | Resolver |
| Calls | `ResolvedCandidates`, `ResolvedCallTarget`, `ResolvedIntrinsic`, `ResolvedViaUFCS`, `ResolvedOperatorTarget`, `ResolvedIndexGet/Set{Candidates,Target}` | Resolver, TypeChecker |
| Instantiations | `GenericSubstitution` (calls, method calls), `ConstructedType`, `ConstructedTypeInferred`, the `InstantiationCollector`'s requests | TypeChecker, Monomorphizer |

`NeedsNonNull` (a `&?T` place the TypeChecker let through) is an analysis
fact and is in `AnalysisFacts`, beside `RecoverBlockInCFG`.
Written syntax stays on the node: a call's written type arguments
(`TypeArgs`), spans, names, the declared type as spelled.

## Stages

Each stage is one or more commits on `feat/issue370`, and each leaves the
compiler shippable.

1. **The model and expression types** (landed). `src/sema/SemanticModel.{h,cpp}`,
   `Model()` / `SemanticModelScope` (the F-S2 pattern); the driver and each
   facade analysis own one. `TypeChecker::getType()` / `setType()` read and
   write it by node id; the facade's `typeOf()` reads it.
2. **One engine** (landed). `getExprType()` reads the model, resolving a declared
   struct, enum or error name to its registered type, and Codegen's own
   inference (about 840 lines, and the `FuncReturnTypes` table only it read) is
   deleted. An expression with no entry is null, which every caller already
   handles. Before the deletion, a differential run compared both answers at
   every node Codegen asked about over the 815 corpus programs that compile:
   the model had a type wherever the old inference had one; they differed only
   in representation (the model's `&T` where the old one said `T*`, `Box<int>`
   where it said the bare `Box`, an unresolved `NamedType` for an operator's
   result), and none of those changed a byte of IR.
3. **Calls and instantiations** (landed). The model holds each node's
   overload sets and the overload chosen, by `OverloadSite` (a call's
   candidates; `operator<sym>`; a desugared `!x`'s `operator!`; an `a[i]`'s
   `operator[]` and `operator[]=`), a call's bare intrinsic, an indirect
   callee's type, a `typeof` operand's type, a method call's lowering (UFCS,
   receiver load, machine transition), a call's generic substitution and a
   construction call's type. The node getters and setters (`callCandidates()`,
   `operatorTarget()`, `setGenericSubstitution()`, ...) read and write the
   current model by node id; a clone has new ids, so nothing is copied for it.
   A call's chosen function moved with the symbols (stage 4): turf-lsp read
   it after the analysis, when no model is current.
4. **Symbols and call targets** (landed). The model holds the variable each
   name use, declaration, loop variable and pattern binding resolves to (by
   `SymbolSlot`: a for-each loop's value and index variable), the function a
   declaration registers or a bare name used as a value names, a call's and a
   method call's chosen function, a `Left::Right`'s `ScopeAccessKind`, a
   module constant read, the module a method call's base names, the
   struct-name and tag-operand facts, and a lambda's captures. A
   monomorphized clone of a generic lambda gets its template's captures,
   substituted, from the Monomorphizer, under its own id. A capture's reads
   (`VariableExprAST::CaptureReads`) stay on the tree: they are nodes the
   Resolver synthesizes, which every pass walks like the rest of the body.
   The facade answers `symbolOf()`, `indexSymbolOf()`, `functionOf()` and
   `scopeKindOf()` from the result's own model, and its `typeAt()`,
   `definitionOf()` and `typeOf()` read that model too, never the current
   compilation's (another analysis may be running on another thread);
   turf-lsp reads them instead of AST fields.
5. **Written types** (landed). A declaration keeps its type as written. The
   Resolver records a generic function's parameters and return type with its
   type parameters as open `TurfGenericParamType`s
   (`setResolvedSignature()`), and a variable's type in a generic body the
   same way; the TypeChecker records a `guess` variable's inferred type and a
   struct name's registered struct (`setResolvedType()`). `getParams()`,
   `getReturnTypePtr()` and `getTypePtr()` answer from the model, and fall
   back to the written type where nothing was recorded. A generic struct's
   resolved field types are the `TurfStructType` the Resolver registers, the
   one copy, read with `resolvedFieldsOf()`; the declaration's fields stay as
   written. A monomorphized clone copies the written types, and the
   Monomorphizer writes the clone's own concrete ones (`setWrittenType()`,
   `mutWrittenParams()`, `mutWrittenFields()`, ...): the clone is syntax it
   builds (D-30), not a parsed node a decision is recorded about.
6. **The fields go** (landed). The last fields a pass set on the AST are in
   the model: a `recover`'s and a `try`'s success type, an array literal's
   widened type and a struct pattern's matched type (`TypeRole`); a
   pattern's field types (`fieldTypes()`); and the facts `PassesThroughFallible`,
   `SubjectIsString`, `SubjectIsEnum`, `Exhaustive`, `FieldsIrrefutable` and
   `TestBodyFailed` (`Fact`). `NeedsNonNull` and a `recover` block's place in
   the CFG are in `AnalysisFacts`. The AST's accessors that forwarded to the
   model are gone: a pass asks with the free functions of
   `src/sema/Decisions.h` (`sem::resolvedSymbol(Var)`, `sem::params(Fn)`, ...),
   and `frontend/AST.h` no longer includes the model. A size parameter's read
   in a clone is found from the Resolver's symbol for the template node it was
   copied from: a clone records that node's id (`ExprAST::getClonedFrom()`),
   provenance and not a decision. `ScopeAccessKind`, which the facade returns,
   is in `include/turf/ScopeAccessKind.h`. The sandbox's structural
   comparison (`ASTDiff.h`) compares written types. `compiler_pipeline.md` §0,
   §3 and §4 and `AGENTS.md` describe the model.

## Verification

Every stage: `-O0` IR byte-identical, and the same diagnostic codes and exit
status, for every program of `tests/`, `showcase/` and `examples/` (1,470
programs; the F-S4a method); the suite, the 2.0 compat corpus, the diagnostic
snapshots, `turf-api-tests` and the consumer fixtures unchanged.
