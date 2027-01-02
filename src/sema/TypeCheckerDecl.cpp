/**
 * @file TypeCheckerDecl.cpp
 * @brief Declaration type checking: var decl, fn/struct/enum/error/extern/array/module-import.
 * @details Part of the TypeChecker pass (Issue #7), split from the original
 *          monolithic TypeChecker.cpp by category (mirrors AST.h's
 *          ASTExpr/ASTStmt/ASTDecl/ASTAccess split -- see
 *          docs/architecture/compiler_pipeline.md).
 *
 * @author a2ys
 * @copyright Copyright (c) 2026 TurfLang contributors.  Apache License.
 */

#include "sema/TypeChecker.h"
#include "sema/Decisions.h"
#include "sema/SpanLabels.h"
#include "frontend/TestAnnotation.h"
#include "frontend/TestRegistry.h"

// AST.h is needed for the full definition of every node type.
// It drags in LLVM headers, but TypeChecker itself does not use any LLVM API.
#include "frontend/AST.h"

#include "resolve/SymbolTable.h"

#include "diagnostics/Errors.h"
#include "diagnostics/SuggestionIndex.h"

#include "sema/Builtins.h"

#include "sema/TypeCheckerInternal.h"

#include "sema/Monomorphize.h" // TYPE-002 (S11b): report-only instantiation collector
#include "sema/TypeWalk.h" // SMP-002: shared containsOpenParam() walker

#include "llvm/ADT/SmallString.h" // OVH-014: folded-immut-constant decimal rendering

#include <cassert>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>


// Whether a value of type Ty holds a non-null reference (`&U`, never `&?U`)
// inside it -- a struct field, at any depth through struct and sized-array
// fields, but never through a reference (what that points to is not part of
// the value). Path is set to the field that does, spelled from Name
// (`H.own`, `H.inner.own`). Structs are resolved through the registry, a
// generic instance by its instantiated name; one that can't be resolved
// answers false (nothing to require), unless ReadTemplate finds the fields in
// the generic struct's own declaration.
static bool nonNullRefFieldPath(const TurfType *Ty, const std::string &Name,
                                std::string &Path, bool ReadTemplate = false, int Depth = 0) {
  if (!Ty || Depth > 16)
    return false;
  if (Ty->isReference()) {
    Path = Name;
    return true;
  }
  if (const auto *AT = dynamic_cast<const ::ArrayType *>(Ty))
    return AT->getSize() >= 0 &&
           nonNullRefFieldPath(AT->getElementType(), Name + "[i]", Path, ReadTemplate,
                               Depth + 1);
  const TurfStructType *ST = dynamic_cast<const TurfStructType *>(Ty);
  if (!ST && Symbols()) {
    TurfTypePtr Registered;
    if (dynamic_cast<const NamedType *>(Ty))
      Registered = Symbols()->LookupType(Ty->getName());
    else if (const auto *GT = dynamic_cast<const GenericType *>(Ty))
      Registered = Symbols()->LookupType(
          Monomorphize::instantiatedDeclName(GT->getBaseName(), GT->getTypeArgs()));
    ST = dynamic_cast<const TurfStructType *>(Registered.get());
  }
  const auto *GT = dynamic_cast<const GenericType *>(Ty);
  if (!ST && ReadTemplate && GT && Symbols()) {
    const TurfTypePtr Template = Symbols()->LookupType(GT->getBaseName());
    if (const auto *TT = dynamic_cast<const TurfStructType *>(Template.get()))
      for (const auto &F : TT->getFields())
        if (nonNullRefFieldPath(
                TypeWalk::substitute(
                    F.Type, TypeWalk::structTypeArgSubst(*TT, GT->getTypeArgs()))
                    .get(),
                                Name + "." + F.Name, Path, ReadTemplate, Depth + 1))
          return true;
  }
  if (!ST)
    return false;
  for (const auto &F : ST->getFields())
    if (nonNullRefFieldPath(F.Type.get(), Name + "." + F.Name, Path, ReadTemplate, Depth + 1))
      return true;
  return false;
}


// True if Ty is, after unwrapping any number of pointer/reference/array
// layers, an uninstantiated generic type parameter -- i.e. built directly
// from a generic template's own type parameter (FREEZE.md §6.1).
// Deliberately does NOT unwrap a TurfStructType -- that is
// containsUninstantiatedGenericParam()'s job, kept as a separate,
// non-recursive-into-structs function below specifically so THIS function
// can be called on a struct's own field types without risking the
// unbounded recursion a self/mutually-referential struct field would
// otherwise cause (see that function's comment).
//
// A bare `TurfGenericParamType` DOES reach here for a generic struct's own
// field: Resolver::visitStructDecl() registers the struct's TurfStructType
// with each of its own type parameters as a TurfGenericParamType("T"), and
// that registered type is the one copy of the resolved field types (F-S3);
// the declaration keeps NamedType("T") as written. List<T>'s `data: T*`
// reads back as TurfPointerType(TurfGenericParamType("T")). The NamedType
// branch below is a defensive fallback (OVH-006's change record, *Known
// pitfalls*); an ordinary generic struct field never reaches it.
//
// External linkage (TypeCheckerInternal.h), not anonymous-namespace-local:
// TypeCheckerCall.cpp's visitFuncCall/visitMethodCall need this too, as of
// S14a -- see isFullyConcreteType()'s own doc comment just below for why.
// SMP-002: thin wrapper over the shared walker (TypeWalk.h). The
// NamedType-fallback logic (Resolver::resolveWritten() already
// guarantees, for every field of an already-declared struct, that a bare
// field NamedType's name is exactly one of: a known primitive, a registered
// struct/enum/error type, or one of the enclosing struct's OWN generic type
// parameters -- anything else is already a compile error at
// struct-declaration time -- so a name that is neither a primitive nor
// globally registered can only be the third case) now lives once, in
// TypeWalk::containsOpenParam()'s own NamedType branch; this call site
// supplies `Symbols()->LookupType()` as the registry lookup.
// ParamScope::ThroughWrappers is this function's exact original scope: it
// never looked inside a GenericType's own argument list (see
// isFullyConcreteType()'s own comment below for why that scope needs to).
bool isOrWrapsGenericParam(const TurfType *Ty) {
  return TypeWalk::containsOpenParam(
      Ty, TypeWalk::ParamScope::ThroughWrappers,
      [](const std::string &Name) {
        return Symbols() && Symbols()->LookupType(Name) != nullptr;
      });
}

/// TYPE-002 (S11b): true when @p Ty has no open generic parameter ANYWHERE
/// in its shape -- unlike isOrWrapsGenericParam() above, this recurses
/// into a GenericType's own type-argument list too (needed to tell
/// `Box<int>` apart from `Box<T>` inside a still-uninstantiated template,
/// which isOrWrapsGenericParam() alone can't do -- it has no GenericType
/// case at all, since its one existing caller never needed one). Used only
/// to decide whether a declared variable's type is a real instantiation
/// request worth recording, never to change any type-checking outcome.
///
/// External linkage (TypeCheckerInternal.h): TypeCheckerCall.cpp's
/// visitFuncCall/visitMethodCall gate their own MonoCollector_->record()
/// calls on this too, as of S14a -- found live, not anticipated: neither
/// call site originally checked whether its OWN computed Subst was fully
/// concrete before recording, only whether it was non-empty. A generic
/// function calling ANOTHER generic function using its own still-open type
/// parameter (`fn<T> outer(x: T): T { return inner(x); }`, `inner`'s OWN
/// call site inside OUTER's un-substituted TEMPLATE body) unifies
/// `inner`'s `T` against `outer`'s OWN (still-generic) `T` -- a non-empty
/// but NOT concrete "substitution" (mapping one open parameter to another)
/// -- and recorded a bogus instantiation request like "inner<T>" anyway.
/// Completely harmless under erasure (the resulting bogus clone was dead
/// code nothing ever called, and getLLVMType(TurfGenericParamType) just
/// returned ptr without complaint) -- but once S14a asserts INV-GEN-1 in
/// getLLVMType()/CastToType(), this bogus clone's own literal
/// TurfGenericParamType parameter trips the assertion the moment it
/// reaches Codegen. Confirmed live via
/// tests/38_monomorphization/03_nested_generic_call.tr.
// SMP-002: thin wrapper. ParamScope::ThroughGenericArgs is this function's
// exact original scope -- everything ThroughWrappers already covers, plus a
// GenericType's own type-argument list (see this function's doc comment
// above for why that extra reach is needed).
bool isFullyConcreteType(const TurfType *Ty) {
  return Ty && !TypeWalk::containsOpenParam(
                   Ty, TypeWalk::ParamScope::ThroughGenericArgs,
                   [](const std::string &Name) {
                     return Symbols() &&
                            Symbols()->LookupType(Name) != nullptr;
                   });
}

namespace {
// True if Ty is an uninstantiated generic template instance: either the
// bare TurfGenericParamType itself (pointer/array-wrapped or not), or a
// struct at least one of whose OWN fields is declared directly against a
// type parameter (e.g. List<T>'s `data: T*`, ParserDecl.cpp's "fields use
// TurfGenericParamType" comment). Used by SEM-003's `guess` inference to
// reject `mut l = List::default();` (§11.6): the call's own type is a bare
// NamedType("List") with no type arguments at all, and even once resolved
// to List's registered (type-erased) TurfStructType, that struct's fields
// still carry the raw TurfGenericParamType('T') -- there is genuinely
// nothing to infer T from, unlike an ordinary `Point::default()` whose
// resolved StructTy has no generic-typed fields at all.
//
// Checks each field with isOrWrapsGenericParam() -- NOT a recursive call
// to this function -- and deliberately does not descend into a nested
// TurfStructType field's OWN fields at all. A field of struct type only
// says something about THAT struct's genericity, and TYPE-001 explicitly
// permits a struct to reference itself (or another struct that references
// it back) through a pointer field -- a linked-list node's `next: Node*`
// is the textbook case. Recursing into struct fields transitively here,
// unlike the bounded pointer/array unwrapping above, has no depth limit
// tied to the type's own structure, so it would stack-overflow on exactly
// that ordinary, already-legal shape the moment it was named as a
// `guess`-inferred variable's default-constructor target.
bool containsUninstantiatedGenericParam(const TurfType *Ty) {
  if (!Ty)
    return false;
  if (isOrWrapsGenericParam(Ty))
    return true;
  if (const auto *ST = dynamic_cast<const TurfStructType *>(Ty)) {
    // !isFullyConcreteType, not isOrWrapsGenericParam: a collection's only
    // field is its header handle (`h: &ListHeader<T>`, LEC-009), where the
    // open `T` sits in a GenericType's arguments. This still reads only the
    // field's own type, never the fields of a struct it names.
    for (const auto &F : ST->getFields())
      if (F.Type && !isFullyConcreteType(F.Type.get()))
        return true;
  }
  return false;
}
} // namespace

/// TYPE-002 (S15/D2): record a Struct-kind instantiation request for every
/// concrete GenericType occurrence reachable from a struct FIELD's declared
/// type -- through any number of pointer/reference/array wrappers, and
/// recursively into a GenericType's OWN type arguments (so `struct Holder {
/// items: List<List<Big>> }` requests both List<Big> and List<List<Big>>,
/// not just the outer one).
///
/// Why this was missing: visitVarDecl (below) already records a Struct-kind
/// request for a bare `mut b: Box<int> = ...;`, and visitMethodCall/
/// visitFieldAccess (TypeCheckerCall.cpp) record one for a method call or
/// field read on a GenericType-typed value -- but nothing ever walked a
/// STRUCT DECLARATION's own field list, so `struct Holder { items:
/// List<Big>, n: int }` with no `Holder` variable ever instantiated
/// anywhere in the program left `List<Big>` completely invisible to the
/// census: drainStructRequests() never saw it, its per-instantiation
/// TurfStructType never got created, and getLLVMType()'s GenericType branch
/// fell into its forward-declared opaque-stub fallback -- silently wrong
/// layout (sizeof(Holder) == 8, not 32) whenever nothing else in the
/// program happened to force List<Big> into existence some other way, and
/// an "Internal compiler error: generated LLVM IR is invalid" the moment a
/// real `Holder` variable's own alloca/GEP needed the real (unsized-stub)
/// layout.
///
/// A no-op whenever @p Collector is null (every ordinary compile) --
/// matches every other MonoCollector_->record() call site's own gate.
/// isFullyConcreteType() (not isOrWrapsGenericParam()) is the correct
/// concreteness check here, same reasoning as visitVarDecl's own DeclGT
/// gate just below: a generic STRUCT's own declaration (Resolver::
/// visitStructDecl() already registered its field types with
/// TurfGenericParamType, per this file's own comment above) must NOT record
/// a bogus non-concrete request for its own still-open type parameter (the
/// S14a "inner<T>" bug this predicate exists to prevent -- see
/// isFullyConcreteType()'s own doc comment).
void recordGenericFieldInstantiations(const TurfTypePtr &Ty, SourceLocation Loc,
                                      ExprAST *Site,
                                      Monomorphize::InstantiationCollector *Collector) {
  if (!Ty || !Collector)
    return;
  if (const auto *GT = dynamic_cast<const GenericType *>(Ty.get())) {
    if (isFullyConcreteType(GT)) {
      Collector->record({Monomorphize::InstantiationKind::Struct,
                         GT->getBaseName(),
                         TypeIdentity::owningModule(GT->getBaseName()),
                         GT->getTypeArgs(), Loc},
                        Site);
      for (const auto &Arg : GT->getTypeArgs())
        recordGenericFieldInstantiations(Arg, Loc, Site, Collector);
    }
    return;
  }
  if (const auto *PT = dynamic_cast<const TurfPointerType *>(Ty.get())) {
    recordGenericFieldInstantiations(PT->getPointee(), Loc, Site, Collector);
    return;
  }
  if (const auto *AT = dynamic_cast<const ::ArrayType *>(Ty.get())) {
    recordGenericFieldInstantiations(AT->getElementTypePtr(), Loc, Site, Collector);
    return;
  }
}

// A generic struct with no type arguments: the template itself, which a
// monomorphized instantiation never is (its TurfStructType lists no type
// parameters). `struct Holder<T> { n: int }` has no field for
// containsUninstantiatedGenericParam() to find open, so
// `mut h = Holder::new(4);` is caught only here.
bool TypeChecker::isGenericTemplate(const TurfTypePtr &Ty) const {
  TurfTypePtr Struct = Ty;
  if (const auto *NT = dynamic_cast<const NamedType *>(Ty.get()); NT && Symbols())
    Struct = Symbols()->LookupType(NT->getName());
  const auto *ST = dynamic_cast<const TurfStructType *>(Struct.get());
  return ST && !ST->getTypeParams().empty();
}

// `mut l = List::default();` builds a generic struct with nothing to name
// its type arguments. A `::new(...)` whose arguments bind every one of them
// never gets here (LG-3, inferConstructedType()), so the hint shows the two
// places a type argument can go.
void TypeChecker::reportNothingToInferGeneric(const VarDeclExprAST &Node) {
  const auto *FC = dynamic_cast<const FuncCallExprAST *>(Node.getInitializer());
  const auto *SC = FC ? dynamic_cast<const ScopeAccessExprAST *>(FC->getCallee()) : nullptr;
  const std::string Struct =
      SC ? TypeIdentity::bareName(sem::leftName(*SC)) : std::string("List");
  const std::string Member =
      SC && sem::resolvedKind(*SC) == ScopeAccessKind::ConstructorCall ? "new(...)" : "default()";
  const std::string Example = SC && sem::resolvedKind(*SC) != ScopeAccessKind::Unresolved
                                  ? Struct + "<int>"
                                  : std::string("List<int>");
  reportError(SpanLabels::spanOf(Node.getInitializer(),
                                 Node.getNameLoc().Line > 0 ? Node.getNameLoc() : Node.getLoc()),
              ErrCode::NothingToInfer,
              "I cannot infer the type arguments of a generic type.", {},
              "Write the type argument where it is built, e.g. `" + Example + "::" +
                  Member + "`, or on the variable, e.g. `mut " + Node.getName() + ": " +
                  Example + " = ...;`: `guess` has nothing to infer it from here.");
}

void TypeChecker::visitVarDecl(VarDeclExprAST &Node) {
  // Where each kind of diagnostic about a declaration points: its name, its
  // type, or its initializer, never the `mut`/`immut` keyword.
  const SourceLocation &NameAt = Node.getNameLoc().Line > 0 ? Node.getNameLoc() : Node.getLoc();
  const SourceLocation &TypeAt = Node.getTypeLoc().Line > 0 ? Node.getTypeLoc() : NameAt;
  if (Node.isImmutable() && !Node.hasExplicitInit()) {
    reportError(NameAt, ErrCode::MissingInitializer,
                "The immutable variable `" + Node.getName() + "` has no initial "
                "value, and nothing can assign it one later.",
                {},
                "Give `" + Node.getName() + "` its value here, e.g. `immut " +
                    Node.getName() + ": int = 5;`, or declare it `mut`.",
                "");
  }

  // Visit the initializer first (bottom-up). A declared function type is what
  // a generic function named there is instantiated at.
  if (Node.getInitializer())
    visitWithExpectedType(Node.getInitializer(), sem::declaredTypePtr(Node));

  TurfTypePtr DeclTy = sem::declaredTypePtr(Node);

  // E140 (issue #260): `mut r: &int[]`, `mut l: List<int[]>`, ... A plain
  // `mut a: int[]` is an ArrayDeclExprAST instead (visitArrayDecl()).
  if (checkUnsizedArrayPlacement(DeclTy.get(), /*AllowAtTop=*/!Node.isExported(),
                                 TypeAt,
                                 "The variable `" + Node.getName() + "`", "")) {
    setType(&Node, nullptr);
    return;
  }

  // SEM-003 (§11.8): `guess` is resolved HERE, not the Parser. ParseType()/
  // ParseLetStatement() only ever produce the TurfGuess() placeholder (for
  // both spellings, §11.2); Resolver::visitVarDecl declares the variable
  // with that same placeholder (it does no type inference itself -- see
  // its own comment). Inference happens now, from the initializer's type
  // just computed above, and is recorded as BOTH the declaration's type
  // (setResolvedType(), in the SemanticModel, which Codegen reads through
  // getTypePtr()) and the declaration's own
  // VariableSymbol (ResolvedSymbol->Type) so every later reference to this
  // variable -- resolved by the Resolver to the SAME shared_ptr, but not
  // yet visited by the TypeChecker at this point in the file, since the
  // Resolver finishes the whole AST before the TypeChecker starts --
  // reads the real, concrete type once the TypeChecker does reach it.
  // Mirrors the pre-existing NamedType -> TurfStructType fixup immediately
  // below, and ForEachExprAST's loop-variable placeholder in
  // Resolver::visitForEach ("placeholder now, refine later").
  if (DeclTy && DeclTy->isGuess()) {
    if (!Node.getInitializer()) {
      // ParseLetStatement() leaves Init null for EVERY no-initializer
      // declaration now (SEM-004, F-INIT-1 -- no type-specific default is
      // ever synthesized there any more), so this is the only place
      // 'mut x: guess;' is ever caught: nothing to infer the type from.
      reportError(NameAt, ErrCode::MissingInitializer,
                  "`" + Node.getName() + "` is declared `guess` with no initial "
                  "value, so I have nothing to infer its type from.",
                  {}, "Give it an initial value, or write its type instead of `guess`.",
                  "");
      setType(&Node, nullptr);
      return;
    }

    TurfTypePtr InitTy = getType(Node.getInitializer());
    // A general expression's type is never auto-resolved from NamedType ->
    // TurfStructType the way a VarDecl's own annotation is (the block just
    // below only ever runs against DeclTy) -- `StructName::default()`
    // (TypeCheckerCall.cpp's DefaultConstruct branch) sets its own type to
    // a bare NamedType(StructName), so it must be resolved here too before
    // the generic-template check and the ordinary mismatch/representability
    // checks below can see the real struct type.
#ifndef TYPECHECKER_NO_ERRORS
    if (auto *InitNT = dynamic_cast<const NamedType *>(InitTy.get())) {
      if (Symbols()) {
        if (auto InitStructTy = Symbols()->LookupType(InitNT->getName()))
          InitTy = InitStructTy;
      }
    }
#endif

    if (!InitTy) {
      // The initializer's own visit already reported whatever is wrong
      // with it -- don't cascade a second, less specific error on top.
      setType(&Node, nullptr);
      return;
    }
    if (InitTy->isVoid()) {
      reportError(SpanLabels::spanOf(Node.getInitializer(), NameAt), ErrCode::NothingToInfer,
                  "I cannot infer the type of `" + Node.getName() +
                      "` from an expression that is `void`.",
                  {},
                  "Write the type of `" + Node.getName() + "` instead of `guess`.",
                  "");
      setType(&Node, nullptr);
      return;
    }
    if (InitTy->isNull()) {
      reportError(SpanLabels::spanOf(Node.getInitializer(), NameAt), ErrCode::NothingToInfer,
                  "I cannot infer the type of `" + Node.getName() + "` from `null`.",
                  {},
                  "Write the reference type, e.g. `mut " +
                      Node.getName() + ": &?Point = null;`.",
                  "");
      setType(&Node, nullptr);
      return;
    }
    // `immut tail = nums[2..];` (or `= arr` for a `T[]` parameter) makes a
    // local slice: a view that lives as long as this function's frame, which
    // is never longer than the array it views. E140 still refuses a slice
    // nested inside the inferred type, and an exported constant.
    if (checkUnsizedArrayPlacement(
            InitTy.get(), /*AllowAtTop=*/!Node.isExported(), Node.getLoc(),
            "The variable `" + Node.getName() + "`", "")) {
      setType(&Node, nullptr);
      return;
    }
    // E144: a `mut` view lets its owner write the array it looks at.
    if (!Node.isImmutable() && InitTy->isArray() &&
        static_cast<const ArrayType *>(InitTy.get())->getSize() < 0 &&
        checkMutableViewSource(Node.getInitializer(), Node.getLoc(),
                               Node.getName())) {
      setType(&Node, nullptr);
      return;
    }
    if (containsUninstantiatedGenericParam(InitTy.get()) || isGenericTemplate(InitTy)) {
      reportNothingToInferGeneric(Node);
      setType(&Node, nullptr);
      return;
    }

    // §11.6's whole defaulting story ("integer -> int, float -> double, ...,
    // the default is chosen first, THEN representability is checked")
    // requires no extra code here: every literal's own visit (visitNumber/
    // visitBool/visitChar/visitString) already assigns that same default
    // type unconditionally, regardless of any destination -- InitTy IS
    // already that default. Setting DeclTy = InitTy and falling through to
    // the ordinary mismatch/checkLiteralRepresentable() block below (they
    // now trivially agree) performs the representability check in exactly
    // that order for free.
    // `mut v = a.copy();` may become a `Slice<T>`, unless the function later points `v`
    // at something else, which may be an array on the stack: then a `T[]`.
    if (const auto *AT = dynamic_cast<const ArrayType *>(InitTy.get());
        AT && AT->isStoredView() && !Node.isImmutable() && !FuncStack_.empty() &&
        reassignedToBorrowedView(FuncStack_.back(), sem::getResolvedSymbol(Node)))
      InitTy = makeArrayType(AT->getElementTypePtr(), -1);
    DeclTy = InitTy;
    sem::setResolvedType(Node, InitTy);
    if (sem::resolvedSymbol(Node)) {
      sem::resolvedSymbol(Node)->Type = InitTy;
      sem::resolvedSymbol(Node)->WasGuessInferred = true;
    }
  }

#ifndef TYPECHECKER_NO_ERRORS
  // Resolve NamedType -> TurfStructType
  if (auto *NT = dynamic_cast<const NamedType *>(DeclTy.get())) {
    if (Symbols()) {
      if (auto StructTy = Symbols()->LookupType(NT->getName())) {
        DeclTy = StructTy;
        sem::setResolvedType(Node, StructTy);
        if (sem::resolvedSymbol(Node)) {
          sem::resolvedSymbol(Node)->Type = StructTy;
        }
      }
    }
  }
#endif

  setType(&Node, DeclTy);

  // TYPE-002 (S11b, report-only): a declared type is a struct
  // instantiation request even with no method call anywhere on it -- e.g.
  // `mut b: Box<int> = Box { val: 5 }; return b.val;` never calls a
  // method, but Box<int> must still exist as its own real type/layout
  // once monomorphization lands (S13a). Recorded here, not just at method
  // call sites, so this case isn't invisible to the census. A no-op
  // whenever MonoCollector_ is null (every ordinary compile).
  if (MonoCollector_) {
    if (auto *DeclGT = dynamic_cast<const GenericType *>(DeclTy.get())) {
      if (isFullyConcreteType(DeclGT))
        MonoCollector_->record({Monomorphize::InstantiationKind::Struct,
                               DeclGT->getBaseName(),
                               TypeIdentity::owningModule(DeclGT->getBaseName()),
                               DeclGT->getTypeArgs(), TypeAt},
                              &Node);
    }
  }

  // TYPE-002 (S13b): `mut b: Box<Big> = Box::default();` -- tell the
  // construction call which CONCRETE instantiation it's building, since it
  // structurally cannot know on its own (U-5: `Box::default()`'s own type
  // is always the bare NamedType("Box"), never a GenericType -- see
  // TypeCheckerCall.cpp's DefaultConstruct branch). Only set when DeclTy is
  // a real GenericType and the initializer is exactly a construction call
  // (`StructName::default()`/`StructName::new(...)`) -- every other
  // initializer shape is unaffected. Read back by FuncCallExprAST::codegen()'s
  // DefaultConstruct/ConstructorCall branch (CodegenFunc.cpp) so its own
  // alloca uses the per-instantiation TurfStructType (drainStructRequests(),
  // S13a), not the shared, erasure-era base struct.
  noteConstructed(Node.getInitializer(), DeclTy);

  // `unsafe { }` gate (issue #238): declaring a raw ptr/T*-typed variable
  // is one of the three explicitly-gated "uses" (declaration, cast,
  // dereference -- see FINAL_SPRINT.md's Track A). Checked after
  // NamedType resolution above so a struct-pointer field's real type is
  // seen here, not a placeholder.
  checkUnsafeGate(DeclTy.get(), TypeAt, &Node);

  // Optional: validate that the initializer type is compatible
  if (Node.getInitializer() && DeclTy) {
    TurfTypePtr InitTy = getType(Node.getInitializer());
    if (InitTy) {
      if (InitTy->isNull()) {
        // A `&T` safe reference (issue #238) is deliberately excluded even
        // though isPointer() is true for it (inherited from
        // TurfPointerType, see that class's own doc comment) -- its whole
        // point is a compiler-guaranteed non-null contract, so `null` must
        // be rejected here exactly like any other non-pointer type. Mirrors
        // typesCompatible()'s own Rule 1 (src/sema/Types.cpp).
        if ((!DeclTy->isPointer() || DeclTy->isReference()) &&
            !DeclTy->isNamed("ptr") && !DeclTy->isNamed("void*")) {
#ifndef TYPECHECKER_NO_ERRORS
          NullAssignmentError(SpanLabels::spanOf(Node.getInitializer(), NameAt), Node.getName(),
                              DeclTy->getName())
              .raise();
#else
          throw std::runtime_error("NullAssignmentError: " + Node.getName());
#endif
        }
      }
      // Mismatch check: use unified typesCompatible logic
      // OVH-005: an untyped literal (`mut n: int32 = 5;`) acquires 'int32'
      // directly rather than being rejected as an 'int -> int32' narrowing
      // -- see untypedLiteralAcquiresInt32()'s own doc comment.
      if (!typesCompatible(InitTy.get(), DeclTy.get()) &&
          !literalAcquiresType(Node.getInitializer(), DeclTy.get())) {
        // The types of the identifiers in the initializer, for the SLM: the
        // initializer is what the fix usually edits, and a name declared above
        // the code window (or by `guess`) has its type on no line the model sees.
        SLM::DiagnosticHints Hints;
        addIdentifierTypes(Node.getInitializer(), Hints);
        // SL-6: the structs on either side.
        addStructDecl(DeclTy.get(), Hints);
        addStructDecl(InitTy.get(), Hints);
        std::string Hint = hintForMismatch(InitTy.get(), nullptr, "", DeclTy.get());
        // #365: name both sides; a copy-out or a `void` value keeps its own hint.
        if (Hint.empty())
          Hint = hintForDeclarationMismatch(Node.getName(), InitTy.get(), DeclTy.get(),
                                            /*Plural=*/false);
        // `mut a: &N[2] = [r1, r2];`: `&` takes the whole type after it, so
        // the declaration is a reference to an array, and the literal is an
        // array of references (turf-fuzz findings/wrong-message/
        // array-of-references-type-name).
        const auto *DeclPtr = dynamic_cast<const TurfPointerType *>(DeclTy.get());
        const auto *InitArr = dynamic_cast<const ::ArrayType *>(InitTy.get());
        if (DeclPtr && (DeclTy->isReference() || DeclTy->isNullableReference()) &&
            DeclPtr->getPointee()->isArray() && InitArr &&
            (InitArr->getElementType()->isReference() ||
             InitArr->getElementType()->isNullableReference()))
          Hint = "Write an array of references with parentheses, e.g. `mut " +
                 Node.getName() + ": " + InitTy->getName() + " = ...`: `" +
                 DeclTy->getName() + "` is a reference to an array, since `&` "
                 "takes the whole type after it.";
        // DX-5: the initializer is the primary span; the written type is
        // where the expectation came from.
        Hints.Label = SpanLabels::thisIs(InitTy.get());
        std::vector<RelatedLocation> Related;
        if (const SourceLocation &T = Node.getTypeLoc(); T.EndCol > T.Col)
          Related.push_back({T, "`" + Node.getName() + "` is " +
                                    SpanLabels::aType(DeclTy.get()) +
                                    " because of this"});
        reportError(SpanLabels::spanOf(Node.getInitializer(), Node.getLoc()),
                    codeForMismatch(InitTy.get(), nullptr, ErrCode::TypeMismatch),
                    "I cannot store " + SpanLabels::aType(InitTy.get()) + " in `" +
                        Node.getName() + "`, which is " +
                        SpanLabels::aType(DeclTy.get()) + ".",
                    Related, Hint, "", Hints);
      } else {
        // SEM-002: typesCompatible() only checks the KIND of conversion
        // (e.g. "int-literal -> int is fine"), never the literal's own
        // exact value -- this is the destination-representability check
        // FREEZE.md §6.2 rows 3/6/9 add on top.
        checkLiteralRepresentable(Node.getInitializer(), DeclTy.get(), Node.getLoc());

        // OVH-014 (docs/development/changes/OVH-014.md), FREEZE.md
        // §6.2 row 6: an `immut int` whose initializer just passed the
        // representability check above, IF that initializer is itself pure
        // literal arithmetic, records its exact value on the shared
        // VariableSymbol -- see VariableSymbol::HasFoldedIntConstant's own
        // doc comment (ResolverSymbolBase.h) for why -- so a LATER
        // reference to this local (`immut b = a + 1;`) can be folded and
        // checked here too, at compile time, instead of only ever being
        // caught by the runtime-checked-arithmetic trap. `checkLiteralRepresentable()`
        // itself has already exited the process (raise()) on any failure
        // above, so reaching this line means the fold below (if it
        // succeeds) is a value already proven to fit `int`. Only for
        // exactly `int` -- `int32`/`double` locals are never referenced as
        // an operand of further int literal arithmetic.
        if (Node.isImmutable() && DeclTy->isNamed("int") && sem::resolvedSymbol(Node)) {
          if (auto Folded = tryFoldUntypedIntConstant(Node.getInitializer(),
                                                       /*IsTopLevel=*/true)) {
            llvm::SmallString<48> S;
            Folded->toString(S, 10, /*Signed=*/true);
            sem::resolvedSymbol(Node)->HasFoldedIntConstant = true;
            sem::resolvedSymbol(Node)->FoldedIntConstant = S.str().str();
          }
        }
      }
    }
  }
}


// TDP-2-006: as Resolver::visitFuncDef() (ResolverDecl.cpp) -- an error
// inside a compile_error test's body ends only that declaration, and is the
// test's (TestRegistry.h).
void TypeChecker::visitFuncDef(FuncDefExprAST &Node) {
  if (sem::fact(Node, SemanticModel::Fact::TestBodyFailed))
    return;
  // LG-5: a lambda whose return type came from its body is checked already;
  // one still without a type is in a statement that was reported.
  if (Node.IsLambda && (SettledLambdas_.count(&Node) || hasOmittedTypes(Node)))
    return;
  if (!TestRegistry::isExpectedToFail(Node)) {
    checkFuncDef(Node);
    return;
  }
  const auto SavedReturns = ReturnTypeStack_;
  const auto SavedFuncs = FuncStack_;
  const auto SavedNarrow = MachineNarrowStack_;
  const auto SavedLoopVars = LoopVarTypes_;
  const int SavedUnsafe = UnsafeDepth_;
  const size_t SavedUnsafeUsed = UnsafeUsed_.size();
  const bool SavedCallerLocation = InCallerLocationFunc_;
  const std::string SavedFuncName = CurrentFuncName_;
  const std::string SavedModule = CurrentModule_;
  const bool SavedRecover = g_recoverActive;
  // A compile_error test's first error ends its body here (DX-8: no
  // statement recovery inside it).
  const bool SavedRecoverStatements = RecoverStatements_;
  RecoverStatements_ = false;
  g_recoverActive = true;
  try {
    checkFuncDef(Node);
  } catch (const RecoverUnwind &) {
    g_recoverActive = SavedRecover;
    RecoverStatements_ = SavedRecoverStatements;
    if (!TestRegistry::lastErrorCaptured())
      throw;
    ReturnTypeStack_ = SavedReturns;
    FuncStack_ = SavedFuncs;
    MachineNarrowStack_ = SavedNarrow;
    LoopVarTypes_ = SavedLoopVars;
    UnsafeDepth_ = SavedUnsafe;
    UnsafeUsed_.resize(SavedUnsafeUsed);
    InCallerLocationFunc_ = SavedCallerLocation;
    CurrentFuncName_ = SavedFuncName;
    CurrentModule_ = SavedModule;
    sem::setFact(Node, SemanticModel::Fact::TestBodyFailed);
    return;
  }
  g_recoverActive = SavedRecover;
  RecoverStatements_ = SavedRecoverStatements;
}

void TypeChecker::checkReturnTypePlacement(FuncDefExprAST &Node) {
  if (sem::returnType(Node) && sem::returnType(Node)->isGuess())
    return; // checked once the body has given it (inferLambdaReturn())
  checkUnsizedArrayPlacement(
      sem::returnType(Node), /*AllowAtTop=*/false,
      Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : Node.getNameLoc(),
      "The return type of `" + sem::functionName(Node) + "`",
      "Return a `Slice<{E}>`, which `.copy()` makes from any array, or a sized "
      "array, e.g. `{E}[5]`: a returned `{E}[]` would view storage that no "
      "longer exists.");
  recordGenericFieldInstantiations(sem::returnTypePtr(Node),
                                   Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : Node.getNameLoc(),
                                   &Node, MonoCollector_);
}

void TypeChecker::checkFuncDef(FuncDefExprAST &Node) {
  // Unconditional (issue #238, "disallow outright" -- see
  // checkNoRawPointersInSignature()'s own doc comment): a plain function's
  // raw pointer parameter/return type is never fixable by wrapping in
  // `unsafe { }`, so this runs regardless of UnsafeDepth_.
  checkNoRawPointersInSignature(Node);

  // E140 (issue #260): `T[]` is legal as a parameter's own type -- that is
  // what it is for -- and nowhere else in a signature.
  for (const auto &Param : sem::params(Node)) {
    if (Param.Name == "self")
      continue;
    checkUnsizedArrayPlacement(
        Param.Type.get(), /*AllowAtTop=*/true,
        Param.TypeLoc.Line > 0 ? Param.TypeLoc : Node.getNameLoc(),
        "The parameter `" + Param.Name + "` of `" + sem::functionName(Node) + "`", "");
  }

  // A generic type named only by this signature (`fn f(p: Box<int>)` with no
  // other `Box<int>` in the program) still needs its layout: the function's
  // parameter slot is that struct. Before, nothing recorded it and the
  // compile died with "monomorphized struct instantiation 'Box_gen1_int' was
  // never given a real layout" (found by turf-fuzz: a helper taking a
  // `List<int>` that no local instantiates). Same census as a struct field's.
  for (const auto &Param : sem::params(Node))
    if (Param.Name != "self")
      recordGenericFieldInstantiations(Param.Type,
                                       Param.TypeLoc.Line > 0 ? Param.TypeLoc : Node.getNameLoc(),
                                       &Node, MonoCollector_);
  checkReturnTypePlacement(Node);

  // F-1 phase 2 (#368): a lambda's own copy of each local it captures has
  // the type of the value read where the lambda is written (checked first:
  // the lambda comes after the declaration it is written in). A captured
  // value is the lambda's own; only what a captured handle refers to is
  // shared, so only that may be written, and as the local was declared.
  for (auto &C : sem::mutCaptures(Node)) {
    if (!C.Inner)
      continue;
    if (!C.Type && C.Outer)
      C.Type = C.Outer->Type;
    C.Inner->Type = C.Type;
    C.Inner->IsImmutable = C.OuterImmutable || !isHandleType(C.Type.get());
  }

  // Push the declared return type so visitReturn() can validate it
  ReturnTypeStack_.push_back(sem::returnTypePtr(Node));
  FuncStack_.push_back(&Node);

  // STD-002: save/restore rather than a blind push/pop pair, since a `fn`
  // CAN be declared lexically inside another function's body block in this
  // language (ParseBlock() accepts a nested `fn`/`struct`/`enum`/`machine`
  // declaration as an ordinary statement) -- an inner, non-`@caller_location`
  // function nested inside an outer `@caller_location` one must not leak
  // the outer function's InCallerLocationFunc_ = true into its own body.
  bool SavedInCallerLocationFunc = InCallerLocationFunc_;
  InCallerLocationFunc_ = Node.hasCallerLocation();
  const std::string SavedFuncName = CurrentFuncName_;
  CurrentFuncName_ = sem::functionName(Node);

  // LEC-002: this body was WRITTEN in the function's own declaring module.
  // A monomorphized clone has had its SourceModule CLEARED on purpose
  // (Monomorphize.cpp, a mangling requirement) and is checked by a checker
  // that was already told the template's module (setCurrentModule()) -- an
  // empty SourceModule therefore means "keep the context I was given", not
  // "the main file". (A main-file function's context is "" anyway.)
  const std::string SavedModule = CurrentModule_;
  if (const auto *Def = sem::getResolvedDef(Node))
    if (!Def->SourceModule.empty())
      CurrentModule_ = Def->SourceModule;

  // A template with a size parameter is checked per instantiation only,
  // where every `T[N]` has a real length and `N` a value: a body error is
  // reported at the call that needs it, like any error in a generic body.
  if (Node.getBody() && Node.SizeParams.empty())
    const_cast<ExprAST *>(Node.getBody())->accept(*this);

  CurrentModule_ = SavedModule;
  InCallerLocationFunc_ = SavedInCallerLocationFunc;
  CurrentFuncName_ = SavedFuncName;
  ReturnTypeStack_.pop_back();
  FuncStack_.pop_back();
  setType(&Node, TurfVoid());
}


void TypeChecker::visitCallerLocation(CallerLocationExprAST &Node) {
  // STD-002 (ARCHITECTURE_OVERHAUL.md §8/§15.6(a)): mirrors the unsafe
  // gate's enforcement shape (TypeChecker is the sole gate; Resolver and
  // Codegen barely know this expression exists, see
  // docs/architecture/pointers_and_references.md §2.5's "Resolver and
  // Codegen barely know unsafe{} exists" precedent). Codegen's own
  // guarantee (BuildCallerLocationValue() always finding a live
  // NamedValues["caller_location"] entry to forward, CodegenCore.cpp) rests
  // entirely on this check having already rejected every other case.
  if (!InCallerLocationFunc_) {
#ifndef TYPECHECKER_NO_ERRORS
    CallerLocationOutsideMarkedFunctionError(Node.getLoc()).raise();
#else
    throw std::runtime_error("CallerLocationOutsideMarkedFunctionError");
#endif
  }
  setType(&Node, TurfString());
}


void TypeChecker::checkEnumPayloads(EnumDeclExprAST &Node) {
  const std::vector<ErrorVariantInfo> Variants =
      resolvedVariantsOf(Node.getName(), Node.Payloads);
  checkPayloadFields(Node, Node.getName(), Variants, Node.getLoc());
  // Zero-filled storage holds the first variant with zero-filled fields, and a
  // `&T` has no zero value.
  for (const auto &F : Variants.front().Fields) {
    std::string Path;
    if (!nonNullRefFieldPath(F.Type.get(), F.Name, Path, /*ReadTemplate=*/true))
      continue;
    const std::string Full =
        TypeIdentity::bareName(Node.getName()) + "::" + Variants.front().Name;
    ErrorPayloadError(F.TypeLoc.Line > 0 ? F.TypeLoc : F.Loc,
                      "The first variant, `" + Full + "`, holds a reference that is never null (`" +
                          Path + "`), so this enum has no default value.",
                      "Put a variant without one first, such as a `None`, or make it a `&?T`.")
        .raise();
    return;
  }
}

// The fields of an error type's or an enum's variants.
void TypeChecker::checkPayloadFields(ExprAST &Node, const std::string &TypeName,
                                     const std::vector<ErrorVariantInfo> &Variants,
                                     const SourceLocation &Loc) {
  bool Gated = false;
  // The payloads as resolved (F-S3b): the declaration's own are as written.
  for (const auto &Variant : Variants) {
    for (const auto &Field : Variant.Fields) {
      checkUnsizedArrayPlacement(Field.Type.get(), /*AllowAtTop=*/false,
                                 Loc,
                                 "The payload field `" + Field.Name + "` of `" +
                                     TypeName + "::" + Variant.Name + "`",
                                 ""); // E140
      if (!Gated && isRawPointer(Field.Type.get())) {
        checkUnsafeGate(Field.Type.get(), Loc, &Node);
        Gated = true;
      }
      recordGenericFieldInstantiations(Field.Type, Loc, &Node, MonoCollector_);
    }
  }
}

void TypeChecker::visitEnumDecl(EnumDeclExprAST &Node) {
  if (Node.hasPayloads())
    checkEnumPayloads(Node);
  setType(&Node, TurfVoid());
}


void TypeChecker::visitMachineDecl(MachineDeclExprAST &Node) {
  // Declaration itself has no value-type, mirroring visitEnumDecl -- all the
  // real per-use typing happens at MachineName::State access sites, which
  // already goes through the ordinary enum ScopeAccess path unchanged (see
  // TurfMachineType's doc comment in src/sema/Types.h).
  setType(&Node, TurfVoid());
}


void TypeChecker::visitErrorDecl(ErrorDeclExprAST &Node) {
  // LEC-004: a payload field is a struct field in every way the checker
  // cares about. A raw pointer needs `unsafe` (one diagnostic per
  // declaration, as a struct gives one), and a generic type used ONLY as a
  // field -- `List<string>` -- would otherwise never be recorded as an
  // instantiation request, so its layout would never be built (TYPE-002 S15/D2;
  // see recordGenericFieldInstantiations()).
  checkPayloadFields(Node, Node.getName(), resolvedVariantsOf(Node.getName(), Node.getVariantInfos()), Node.getLoc());

  // Declaration itself has no value-type, mirroring visitEnumDecl/
  // visitStructDecl.
  setType(&Node, TurfVoid());
}


void TypeChecker::visitStructDecl(StructDeclExprAST &Node) {
  const auto &Fields = resolvedFieldsOf(Node);
  // `unsafe { }` gate (issue #238): a raw ptr/T*-typed FIELD is a gated
  // use, but unlike a var-decl/cast, the diagnostic is raised once against
  // the struct's OWN location (not each field) -- the resolved design
  // (FINAL_SPRINT.md's Track A) requires the ENTIRE struct declaration to
  // be lexically inside `unsafe { }` if it has even one raw pointer field,
  // so "which field" isn't the actionable part of the message.
  for (const auto &Field : Fields) {
    if (isRawPointer(Field.Type.get())) {
      // Pointed at the field's type, which the message names.
      checkUnsafeGate(Field.Type.get(), Field.TypeLoc.Line > 0 ? Field.TypeLoc : Node.getNameLoc(),
                      &Node);
      break; // one diagnostic per struct is enough
    }
  }

  // E140 (issue #260): a field outlives any one call, so it can't hold a
  // slice of someone else's array.
  for (const auto &Field : Fields)
    checkUnsizedArrayPlacement(
        Field.Type.get(), /*AllowAtTop=*/false,
        Field.TypeLoc.Line > 0 ? Field.TypeLoc : Node.getLoc(),
        "The field `" + Field.Name + "` of `" + Node.getName() + "`",
        "Give the field a size, e.g. `{E}[5]`, use a `Slice<{E}>` to keep a "
        "view, or a `List<{E}>` for a collection that grows.");

  // TYPE-002 (S15/D2): a generic type used only as a struct FIELD (no
  // variable of that type, no method called on it, anywhere in the
  // program) was never recorded as an instantiation request -- see
  // recordGenericFieldInstantiations()'s own doc comment for the full
  // story. Recorded here, once per struct declaration TypeChecker visits
  // (every struct in the program, generic templates included -- the
  // concreteness gate inside the helper skips a template's own
  // still-open type parameters).
  for (const auto &Field : Fields)
    recordGenericFieldInstantiations(Field.Type,
                                     Field.TypeLoc.Line > 0 ? Field.TypeLoc : Node.getNameLoc(),
                                     &Node, MonoCollector_);

  setType(&Node, TurfVoid());
}


// ─── Arrays ───────────────────────────────────────────────────────────────────

void TypeChecker::visitArrayDecl(ArrayDeclExprAST &Node) {
  const TurfTypePtr ElemTy = sem::elementType(Node); // as resolved (F-S3b)
  // An element of a function type is a place that names one: `[twice, id,
  // fn(x) { ... }]` (LG-5).
  for (const auto &Init : Node.getInitList())
    visitWithExpectedType(Init.get(), ElemTy && ElemTy->isFunc() ? ElemTy : nullptr);
  const TurfTypePtr DeclArrTy = makeArrayType(ElemTy, Node.getSize());
  if (Node.getInitExpr())
    visitWithExpectedType(Node.getInitExpr().get(), DeclArrTy);

  // A local `T[]` is a view (issue #260's range slicing): of an array
  // literal, which gets a slot in this frame (`immut nums: int[] = [1, 2]`),
  // or of an existing array (`= a`, `= a[1..]`, `= someParam`), whose storage
  // it shares. Only the outermost dimension may be unsized (E140 for
  // `int[2][]`), and it always needs something to view.
  if (checkUnsizedArrayPlacement(DeclArrTy.get(), /*AllowAtTop=*/true,
                                 Node.getLoc(),
                                 "The variable `" + Node.getName() + "`", "")) {
    setType(&Node, nullptr);
    return;
  }
  // A sized array's initializer EXPRESSION (`mut b: int[5] = a;`) was never
  // checked at all: an `int[2]` copied into an `int[5]` compiled, and read
  // the three missing elements from whatever followed `a` on the stack. A
  // `T[]` source can't be copied into a `T[N]` either: its length is only
  // known at run time (typesCompatible(), Types.cpp).
  if (Node.RangeStart) {
    // The parser sized the array from the range; only the element type is left.
    if (ElemTy && ElemTy->getName() != "int") {
      reportError(SpanLabels::spanOf(Node.getInitExpr().get(), Node.getLoc()),
                  ErrCode::ArrayTypeMismatch,
                  "I cannot fill `" + Node.getName() + "`, " + SpanLabels::aType(DeclArrTy) +
                      ", from a range: a range holds `int`s.",
                  {}, "Declare `" + Node.getName() + "` as `int[]`.", "");
      setType(&Node, nullptr);
      return;
    }
  } else if (Node.getSize() >= 0 && Node.getInitExpr()) {
    TurfTypePtr SrcTy = getType(Node.getInitExpr().get());
    if (SrcTy && !typesCompatible(SrcTy.get(), DeclArrTy.get())) {
      const auto *SrcArr = dynamic_cast<const ArrayType *>(SrcTy.get());
      const bool SameElem =
          SrcArr && SrcArr->getElementType()->isEquivalent(ElemTy.get());
      reportError(SpanLabels::spanOf(Node.getInitExpr().get(), Node.getLoc()),
                  SameElem ? ErrCode::ArraySizeMismatch : ErrCode::ArrayTypeMismatch,
                  "I cannot initialize `" + Node.getName() + "`, " +
                      SpanLabels::aType(DeclArrTy) + ", from " +
                      SpanLabels::aType(SrcTy.get()) + ".",
                  {},
                  SrcArr && SrcArr->getSize() < 0
                      ? "Declare `" + Node.getName() + "` as `" +
                            ElemTy->getName() +
                            "[]` to view the slice, or copy the elements in a "
                            "loop: a slice's length is known only when the "
                            "program runs."
                      : "Initialize it from an array of the same size and "
                        "element type.",
                  "");
      setType(&Node, nullptr);
      return;
    }
  }

  if (Node.getSize() < 0) {
    if (Node.getInitList().empty() && !Node.getInitExpr()) {
      reportError(Node.getLoc(), ErrCode::MissingInitializer,
                  "The slice `" + Node.getName() + "` has no array to view.",
                  {},
                  "Give it one, e.g. `immut " + Node.getName() +
                  ": " + DeclArrTy->getName() + " = other[1..];`, or give an "
                  "array of your own a size: `mut " +
                  Node.getName() + ": " + ElemTy->getName() +
                  "[5];`.",
                  "");
      setType(&Node, nullptr);
      return;
    }
    if (const ExprAST *Src = Node.getInitExpr().get()) {
      TurfTypePtr SrcTy = getType(Src);
      if (SrcTy && !typesCompatible(SrcTy.get(), DeclArrTy.get())) {
        reportError(SpanLabels::spanOf(Src, Node.getLoc()), ErrCode::ArrayTypeMismatch,
                    "I cannot make the slice `" + Node.getName() + "`, " +
                        SpanLabels::aType(DeclArrTy) + ", from " +
                        SpanLabels::aType(SrcTy.get()) + ".",
                    {},
                    "View an array with the same element type, e.g. an "
                    "`int[5]` or another `int[]` for an `int[]`.",
                    "");
        setType(&Node, nullptr);
        return;
      }
      // E144: a `mut` view of an immutable array.
      if (!Node.isImmutable() &&
          checkMutableViewSource(Src, Node.getLoc(), Node.getName())) {
        setType(&Node, nullptr);
        return;
      }
    }
  }

  // An array of non-null references, `(&N)[2]`, has no valid zero value: the
  // storage is zero-filled, so an element nothing wrote would read as a null
  // `&N` (owner, 2026-10-12). It needs an initializer; `(&?N)[2]` starts with
  // every element null and does not. The same holds for an element that
  // carries a `&U` inside it, `H[2]` with `H { own: &U }` (owner decision
  // 2026-10-12, found by turf-fuzz: `a[1].own` was null).
  if (Node.getSize() >= 0 && Node.getInitList().empty() && !Node.getInitExpr()) {
    const TurfType *Elem = ElemTy.get();
    while (const auto *Inner = dynamic_cast<const ::ArrayType *>(Elem))
      Elem = Inner->getElementType();
    std::string Holder; // "H.own" when the reference is a field of Elem
    if (Elem && !Elem->isReference() && nonNullRefFieldPath(Elem, Elem->getName(), Holder)) {
      reportError(Node.getLoc(), ErrCode::MissingInitializer,
                  "The array `" + Node.getName() + "`, " + SpanLabels::aType(DeclArrTy) +
                      ", needs an initial value: it would start zero-filled, and `" +
                      Holder + "` is a reference that cannot be null.",
                  {},
                  "Give every element a value, e.g. `= [" + Elem->getName() +
                      "::default(), ...]`.",
                  "");
      setType(&Node, nullptr);
      return;
    }
    if (Elem && Elem->isReference()) {
      reportError(Node.getLoc(), ErrCode::MissingInitializer,
                  "The array `" + Node.getName() + "`, " + SpanLabels::aType(DeclArrTy) +
                      ", needs an initial value: it would start zero-filled, and "
                      "a reference cannot be null.",
                  {},
                  "Give every element a value, e.g. `= [a, b]`, or declare it `(&?" +
                      static_cast<const TurfPointerType *>(Elem)->getPointee()->getName() +
                      ")[" + std::to_string(Node.getSize()) + "]` to start with no references.",
                  "");
      setType(&Node, nullptr);
      return;
    }
  }

  // Neither the init list's LENGTH nor its elements' TYPES were ever
  // checked against the declared array type here -- unlike the sibling
  // ArrayLiteralExprAST (visitArrayLiteral, just below), whose elements
  // ARE cross-checked against each other, and struct-literal field init,
  // whose values ARE checked against each field's declared type.
  // `int[3] arr = [1, "two", 3]` compiled with zero diagnostic and was
  // confirmed to be a genuine type-safety hole, not just a missing check:
  // reading `arr[1] to string` back printed the string literal's raw
  // pointer bits reinterpreted as an int. `int[3] arr = [1,2,3,4,5]` (5
  // elements into a declared size-3 array) also compiled clean.
  if (!Node.getInitList().empty()) {
    // A slice's literal sets its length, so there is no size to disagree with.
    if (Node.getSize() >= 0 &&
        Node.getInitList().size() != static_cast<size_t>(Node.getSize())) {
      reportError(Node.getLoc(), ErrCode::ArraySizeMismatch,
                  "`" + Node.getName() + "` is declared with " +
                      std::to_string(Node.getSize()) + " element" +
                      (Node.getSize() == 1 ? "" : "s") + ", and its initializer has " +
                      std::to_string(Node.getInitList().size()) + ".",
                  {},
                  "Change the declared size to " +
                      std::to_string(Node.getInitList().size()) +
                      ", or add or remove elements so the counts agree.",
                  "");
    }
    // ExprAST has no base-class getLoc() (each concrete node declares its
    // own, inconsistently), so this uses the array declaration's own
    // location rather than each individual initializer's -- matching what
    // visitArrayLiteral does just below for its own analogous mismatch.
    TurfTypePtr DeclaredElemTy = ElemTy;
    // #365: when every value has one type, the declaration may be the
    // mistake as well as the values; the hint names both.
    TurfTypePtr CommonTy;
    for (const auto &Init : Node.getInitList()) {
      TurfTypePtr T = getType(Init.get());
      if (!T || (CommonTy && CommonTy->getName() != T->getName())) {
        CommonTy = nullptr;
        break;
      }
      CommonTy = T;
    }
    for (const auto &Init : Node.getInitList()) {
      TurfTypePtr InitTy = getType(Init.get());
      if (DeclaredElemTy && InitTy) {
        if (!typesCompatible(InitTy.get(), DeclaredElemTy.get())) {
          std::string Hint;
          if (CommonTy && !literalAcquiresType(Init.get(), DeclaredElemTy.get()))
            Hint = hintForDeclarationMismatch(Node.getName(), CommonTy.get(),
                                              DeclaredElemTy.get(), /*Plural=*/true);
          if (Hint.empty() && !conversionExists(InitTy.get(), DeclaredElemTy.get()))
            Hint = "Write `" + DeclaredElemTy->getName() + "` values: there is no "
                   "conversion from `" + InitTy->getName() + "`.";
          reportError(SpanLabels::spanOf(Init.get(), Node.getLoc()), ErrCode::ArrayTypeMismatch,
                      "I cannot put " + SpanLabels::aType(InitTy.get()) +
                          " in an array of `" + DeclaredElemTy->getName() + "`.",
                      {}, Hint);
        } else {
          // SEM-002 -- see visitVarDecl()'s identical comment.
          checkLiteralRepresentable(Init.get(), DeclaredElemTy.get(), Node.getLoc());
        }
      }
    }
  }

  setType(&Node, DeclArrTy);
}


void TypeChecker::visitArrayLiteral(ArrayLiteralExprAST &Node) {
  if (Node.getElements().empty()) {
    TypeError(Node.getLoc(), ErrCode::NothingToInfer,
              "I cannot tell what this empty array `[]` holds, and an array needs at least one element.",
              "Write at least one element, e.g. `[0]`, or use a `List<T>` for a collection that "
              "starts empty: `mut xs: List<int> = List::default();`.")
        .raise();
    return;
  }

  // LG-5: `[twice, fn(x) { ... }]` stored as a `(fn(int): int)[2]`.
  const TurfTypePtr WantElem = ExpectedElemSite_ == &Node ? ExpectedElemType_ : nullptr;
  for (const auto &Elem : Node.getElements())
    visitWithExpectedType(Elem.get(), WantElem);

  TurfTypePtr ElemType = getType(Node.getElements()[0].get());
  if (!ElemType) {
    setType(&Node, nullptr);
    return;
  }
  // References to one struct, with `null` among them or some nullable: the
  // literal is an array of `&?N` (`[heap(n), null]`). Only the reference
  // kinds are unified; any other mix is still the mismatch below. Found by
  // turf-fuzz once arrays of references existed (FREEZE §6.28).
  {
    TurfTypePtr Pointee;
    bool AllRefs = true, AnyNullable = false;
    for (const auto &E : Node.getElements()) {
      TurfTypePtr T = getType(E.get());
      if (!T) {
        AllRefs = false;
        break;
      }
      if (T->isNull()) {
        AnyNullable = true;
        continue;
      }
      const auto *PT = dynamic_cast<const TurfPointerType *>(T.get());
      if (!PT || !(T->isReference() || T->isNullableReference()) ||
          (Pointee && Pointee->getName() != PT->getPointee()->getName())) {
        AllRefs = false;
        break;
      }
      Pointee = PT->getPointee();
      AnyNullable |= T->isNullableReference();
    }
    if (AllRefs && Pointee && AnyNullable) {
      ElemType = TypeTable::nullableReference(Pointee);
      auto ArrTy = makeArrayType(ElemType, Node.getElements().size());
      sem::setTypeFor(Node, SemanticModel::TypeRole::Literal, ArrTy);
      setType(&Node, ArrTy);
      return;
    }
  }
  // `a.copy()` and a view of `a` are both spelled `int[]`: as an element the
  // first is a `Slice<int>`, and the second must not stand in for one.
  ElemType = settledType(ElemType);
  for (size_t i = 1; i < Node.getElements().size(); ++i) {
    TurfTypePtr ElemIType = settledType(getType(Node.getElements()[i].get()));
    if (!ElemIType || ElemIType->getName() != ElemType->getName()) {
      std::string gotName = ElemIType ? ElemIType->getName() : "unknown";
      TypeError(SpanLabels::spanOf(Node.getElements()[i].get(), Node.getLoc()), ErrCode::ArrayTypeMismatch, "Array literal type mismatch: expected " + ElemType->getName() + ", got " + gotName).raise();
    } else {
      // SEM-002 -- see visitVarDecl()'s identical comment. Element 0 also
      // establishes ElemType itself, so it's checked against that same
      // type too (a lone too-large first element would otherwise never be
      // checked at all).
      checkLiteralRepresentable(Node.getElements()[i].get(), ElemType.get(), Node.getLoc());
    }
  }
  checkLiteralRepresentable(Node.getElements()[0].get(), ElemType.get(), Node.getLoc());

  auto ArrTy = makeArrayType(ElemType, Node.getElements().size());
  sem::setTypeFor(Node, SemanticModel::TypeRole::Literal, ArrTy);
  setType(&Node, ArrTy);
}


// ─── Modules & misc ───────────────────────────────────────────────────────────

void TypeChecker::visitModuleImport(ModuleImportExprAST &Node) {
  // LEC-002: everything under this import was written in that module (each
  // function refines this from its own declaration, see visitFuncDef()).
  const std::string SavedModule = CurrentModule_;
  CurrentModule_ = Node.getModuleName();
  if (Node.getBody())
    const_cast<ExprAST *>(Node.getBody())->accept(*this);
  CurrentModule_ = SavedModule;
  setType(&Node, TurfVoid());
}


void TypeChecker::visitSizeOf(SizeOfExprAST &Node) {
  // `void` has no size. Codegen answers `sizeof` with DataLayout::
  // getTypeAllocSize(), which on LLVM's unsized `void` type never returns --
  // `malloc(sizeof(void))` hung the compiler forever (found by turf-fuzz).
  // Reject it here so the program never reaches Codegen. `void*` is fine: a
  // pointer is sized. Every other type the parser accepts after `sizeof(`
  // lowers to a sized LLVM type.
  if (const TurfTypePtr T = sem::typeArg(Node); T && T->isVoid()) {
    reportError(Node.TypeLoc.Line > 0 ? Node.TypeLoc : Node.getLoc(), ErrCode::UnsupportedOperation,
                "`sizeof(void)` has no answer: `void` has no size.",
                {},
                "Use `sizeof` on a type with a size, e.g. `sizeof(int)`, or "
                "write `sizeof(void*)` for the size of an untyped pointer.");
  }
  // sizeof(T) always produces int
  setType(&Node, TurfInt());
}


// ─── FFI ─────────────────────────────────────────────────────────────────────

void TypeChecker::visitExternFuncDecl(ExternFuncDeclExprAST &Node) {
  // Validate return type: must be a known/primitive type (not an unresolved
  // NamedType that was never registered as a struct).
  // Primitive and well-known types (int, double, bool, string, void, ptr, T*)
  // are always fine.  Only NamedType with an unknown struct name is an error.
  auto checkType = [&](TurfTypePtr Ty, const std::string &Context) {
    if (!Ty)
      return;
    // Unwrap pointer wrapper
    const TurfType *Base = Ty.get();
    if (const auto *PT = dynamic_cast<const TurfPointerType *>(Base))
      Base = PT->getPointee().get();
    // NamedType: must be either a primitive synonym or a registered struct.
    // (The Resolver has already validated struct names; here we only guard
    //  against types that slipped through — e.g. from invalid user input.)
    // We accept any NamedType that is not provably bad; Codegen will catch it.
    (void)Base;
    (void)Context;
  };

  // The signature as resolved (F-S3b): the declaration's own is as written.
  checkType(sem::externReturnType(Node), "return type");
  for (size_t I = 0; I < Node.getParams().size(); ++I)
    checkType(sem::externParamType(Node, I), "parameter `" + Node.getParams()[I].first + "`");

  // E140 (issue #260): C has no slice type, so an `extern fn` can't take or
  // return a `T[]` at all -- not even as a parameter's own type.
  const std::string ExternHint =
      "Declare the C parameter as a pointer, `{E}*`, plus a separate length, "
      "and pass `arr to {E}*` inside `unsafe { }`: C has no unsized-array type.";
  for (size_t I = 0; I < Node.getParams().size(); ++I)
    if (const auto &PName = Node.getParams()[I].first;
        checkUnsizedArrayPlacement(sem::externParamType(Node, I).get(), /*AllowAtTop=*/false,
                                   I < Node.ParamTypeLocs.size() ? Node.ParamTypeLocs[I]
                                                                 : Node.getNameLoc(),
                                   "The parameter `" + PName + "` of `extern fn " +
                                       Node.getName() + "`",
                                   ExternHint))
      break;
  checkUnsizedArrayPlacement(sem::externReturnType(Node).get(), /*AllowAtTop=*/false,
                             Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : Node.getNameLoc(),
                             "The return type of `extern fn " + Node.getName() + "`",
                             ExternHint);

  // The declaration itself has no runtime value.
  setType(&Node, TurfVoid());
}
