/**
 * @file ResolverCall.cpp
 * @brief Call & member/module access resolution: function calls, method calls, field access, recover, scope access.
 * @details Part of the Resolver name-resolution pass (Issue #18), split from
 *          the original monolithic Resolver.cpp by category (mirrors
 *          AST.h's ASTExpr/ASTStmt/ASTDecl/ASTAccess split -- see
 *          docs/architecture/compiler_pipeline.md).
 *
 * @author a2ys
 * @copyright Copyright (c) 2026 TurfLang contributors.  Apache License.
 */

#include "resolve/Resolver.h"
#include "sema/Decisions.h"
#include "frontend/TestAnnotation.h"
#include "resolve/SymbolTable.h"

#include <algorithm> // std::find

#include "frontend/AST.h"
#include "sema/Builtins.h"        // LookupBuiltin — for skipping bare intrinsics in visitFuncCall
#include "diagnostics/CompilerFix.h"     // arityAlternatives (SL-7)
#include "diagnostics/Errors.h"          // ReferenceError, DuplicateDeclarationError
#include "diagnostics/ErrorsFlow.h"      // SemanticError
#include "frontend/Parser.h"          // IsPreludeBareModule — the prelude tier of a bare call
#include "resolve/ResolverSymbolTable.h"
#include "resolve/ResolverInternal.h"
#include "diagnostics/SuggestionIndex.h" // SuggestionIndex::suggestVisible
#include "sema/Types.h"           // RankedSuggestions

#include <memory>
#include <unordered_set>

namespace {
// Where `Qualifier` is written in `Qualifier::Left::Right`, given where
// `Left` is: just before it and its `::`.
SourceLocation qualifierLoc(SourceLocation LeftLoc, const std::string &Qualifier) {
  const int Len = static_cast<int>(Qualifier.size());
  if (Len == 0 || LeftLoc.Col <= Len + 2)
    return LeftLoc;
  LeftLoc.Col -= Len + 2;
  LeftLoc.EndLine = LeftLoc.Line;
  LeftLoc.EndCol = LeftLoc.Col + Len;
  return LeftLoc;
}
} // namespace


TurfTypePtr Resolver::resolveTypeAt(const ExprAST &Node, size_t Slot, const TypeReprPtr &Written,
                                    SourceLocation Loc, bool AllowBareGeneric) {
  if (!Written)
    return nullptr;
  if (SuppressUnqualifiedVisibilityCheck_)
    if (TurfTypePtr Recorded = sem::recordedWritten(Node, Slot)) {
      checkResolvedType(Recorded, Loc, CurrentFuncTypeParams_, AllowBareGeneric);
      sem::setResolvedWritten(Node, Slot, Recorded);
      return Recorded;
    }
  TurfTypePtr T = resolveWritten(Written.get(), Loc, CurrentFuncTypeParams_, AllowBareGeneric);
  sem::setResolvedWritten(Node, Slot, T);
  return T;
}

const std::vector<ParamDecl> *Resolver::cloneSignature(const FuncDefExprAST &Node) const {
  return SuppressUnqualifiedVisibilityCheck_ ? ReadModel().params(Node.getNodeID()) : nullptr;
}

void Resolver::resolveWrittenTypeArgs(const ExprAST &Node, size_t Slot,
                                      const TypeReprPtr &Written, SourceLocation Loc) {
  resolveTypeAt(Node, Slot, Written, Loc);
}

void Resolver::resolveWrittenTypeArgs(const ExprAST &Node,
                                      const std::vector<TypeReprPtr> &Written,
                                      SourceLocation Loc) {
  for (size_t I = 0; I < Written.size(); ++I)
    resolveWrittenTypeArgs(Node, sem::TypeSlot::listed(I), Written[I], Loc);
}

void Resolver::resolveWrittenTypeArgs(ExprAST *Expr) {
  if (auto *V = dynamic_cast<VariableExprAST *>(Expr)) {
    resolveWrittenTypeArgs(*V, V->TypeArgs, V->getLoc());
  } else if (auto *S = dynamic_cast<ScopeAccessExprAST *>(Expr)) {
    resolveWrittenTypeArgs(*S, S->TypeArgs, S->getLoc());
    resolveWrittenTypeArgs(*S, sem::TypeSlot::Left, S->LeftType, S->getLeftLoc());
  } else if (auto *M = dynamic_cast<MethodCallExprAST *>(Expr)) {
    resolveWrittenTypeArgs(*M, M->TypeArgs, M->getNameLoc());
  }
}

// TDP-2-006 (issue #299): a test is never part of a build, so nothing may
// call it (E173). Every candidate the call could reach is checked: a test
// takes no arguments, so it is a candidate exactly when the call passes none.
static void rejectTestCall(const FuncCallExprAST &Node) {
  for (const auto &Cand : sem::callCandidates(Node))
    if (Cand && !Cand->annotationsNamed(TestAnnotation::Name).empty())
      TestFunctionUseError(Node.getLoc(), Cand->BaseName).raise();
}


// `radius: double, name: string`: a variant's fields as declared.
static std::string payloadSignature(const ErrorVariantInfo &Info) {
  std::string Sig;
  for (size_t I = 0; I < Info.Fields.size(); ++I)
    Sig += (I ? ", " : "") + Info.Fields[I].Name + ": " + Info.Fields[I].Type->getName();
  return Sig;
}

void Resolver::visitFuncCall(FuncCallExprAST &Node) {
  resolveWrittenTypeArgs(const_cast<ExprAST *>(Node.getCallee()));
  // Resolve argument expressions first so any nested variable lookups happen
  // before we inspect the callee.
  for (const auto &Arg : Node.getArgs())
    visitChild(Arg.get());

  sem::mutCallCandidates(Node).clear();

  const auto *VarCallee = dynamic_cast<const VariableExprAST *>(Node.getCallee());
  // `Module::func(args)` -- a ScopeAccessExprAST callee explicitly naming
  // its module, as opposed to VarCallee's bare/self-reference case below.
  // Handled here, specially and narrowly, rather than via the generic
  // visitScopeAccess() dispatch -- exactly mirroring how VarCallee is
  // special-cased instead of going through visitVariable(). A ScopeAccessExprAST
  // that ISN'T in call position (e.g. used as a bare value) never reaches
  // this branch at all; it falls through to visitChild() below and is
  // handled by visitScopeAccess() instead, which reports it as invalid
  // (no first-class functions).
  auto *ScopeCallee = dynamic_cast<ScopeAccessExprAST *>(
      const_cast<ExprAST *>(Node.getCallee()));
  if (!VarCallee && !ScopeCallee) {
    visitChild(Node.getCallee());
    return;
  }

  std::string CalleeName;
  std::vector<const ResolverFunctionSymbol *> CurrentFileMatches;
  std::vector<ResolverSymbolTable::ModuleFunctionMatch> ModuleMatches;

  if (VarCallee) {
    CalleeName = VarCallee->getName();

    // `main` is compiled directly as the real C-ABI entry point (see
    // CodegenFunc.cpp's argv/argc plumbing) -- its LLVM FunctionType is
    // forced to (argc: i32, argv: ptr) regardless of Turf's always-empty
    // Params list. A Turf-level call `main()` supplies zero arguments,
    // which would desync from that 2-arg signature and previously reached
    // Codegen's `EvaluatedArgs[Idx]` indexing with an out-of-bounds Idx
    // (main is otherwise an ordinary, calls-just-fine function symbol, so
    // nothing else in the Resolver would have caught this). Reject it here
    // with a clear diagnostic instead of letting it crash the compiler.
    if (CalleeName == "main") {
      SemanticError(Node.getLoc(),
                     "I cannot call `main`, because it is the program's "
                     "entry point.",
                     "Move the code both places need into a function of its "
                     "own, and call that from `main` and from here.")
          .raise();
      return;
    }

    // First-class functions: `f(3)` where `f` is a local variable/parameter
    // of fn(...):... type (holding a function VALUE), not the name of a
    // real top-level `fn`. Must be checked before the ordinary function-
    // overload lookup below -- a local variable and a top-level `fn` can
    // never share a name in the same scope anyway (SymTable_.declareVariable
    // enforces one flat name per scope), so this can never misfire against a
    // genuine direct call. When it matches, resolve the callee exactly like
    // an ordinary variable reference (ResolvedSymbol, not callCandidates()/
    // ResolvedCallTarget) -- Codegen detects this shape from the callee's
    // own resolved symbol type and emits an indirect call instead of the
    // usual mangled-name lookup.
    //
    // A variable that is NOT of function type but shares the callee's name
    // (`mut printline: int = 0; printline("x");`, or a parameter) used to
    // fall straight through to the function lookup below and silently call
    // the same-named top-level/imported function: the local is in scope, so it
    // is what the name means, and it cannot be called. (The old comment's
    // "can never share a name" only holds within ONE scope -- a local lives in
    // an inner scope and so never collided with the global `fn`.) Reject it,
    // as every language where a local shadows a function does.
    auto VarSym = SymTable_.lookupVariable(CalleeName);
    if (!VarSym)
      VarSym = captureOuterLocal(CalleeName);
    if (VarSym) {
      // An inferred local (`mut g = sq;`) is still `guess` here: the
      // TypeChecker infers it, and judges the call once it knows the type.
      if (VarSym->Type && (VarSym->Type->isFunc() || VarSym->Type->isGuess())) {
        sem::setResolvedSymbol(*const_cast<VariableExprAST *>(VarCallee), VarSym);
        return;
      }
      const std::string VarType = VarSym->Type ? VarSym->Type->getName() : "unknown";
      TypeError(Node.getLoc(), ErrCode::NotCallable,
                "I cannot call `" + CalleeName + "`, which is a variable of type `" +
                    VarType + "` and not a function.",
                "Rename the variable, or remove the `(...)` to use the variable "
                "itself.")
          .raise();
      return;
    }

    CurrentFileMatches = SymTable_.lookupCurrentFileFunctions(CalleeName);

    // Inside a MODULE's body, the main file's own functions are not in scope:
    // a module cannot see its importer. Without this, a module function's bare
    // call to its own `helper()` also matched the main program's unrelated
    // `helper()`, and the program silently called the wrong one (found while
    // implementing LEC-002 -- privacy makes same-named module helpers the
    // normal case, so the collision is no longer exotic). The one exception
    // is an `extern fn` declared inside a function body, which the Resolver
    // registers in the current-file table regardless of where it appears
    // (visitExternFuncDecl()); those must stay callable.
    if (!currentModuleName().empty()) {
      CurrentFileMatches.erase(
          std::remove_if(CurrentFileMatches.begin(), CurrentFileMatches.end(),
                         [](const ResolverFunctionSymbol *S) { return !S->IsExtern; }),
          CurrentFileMatches.end());
    }

    // A bare (unqualified) call may only resolve to a function declared in
    // the SAME module currently being walked -- i.e. genuine self-
    // reference, like math.tr's abs() calling its own fabs() bare, or
    // io.tr's print() calling its own printf() bare. It must NOT resolve
    // to some OTHER transitively-imported module's function just because
    // that module happens to be loaded somewhere in the program.
    //
    // This used to be an unconditional, unscoped SymTable_.findInModules(...)
    // search across EVERY loaded module, with no check that the CURRENT
    // file itself imported (let alone flat-imported) anything at all --
    // confirmed live: bare `printline("x");` compiled successfully with
    // ZERO import statements anywhere in user code, because
    // lib/std/prelude.tr always `import io;`-ed for every compile and this
    // lookup didn't care who actually asked for that visibility.
    // prelude.tr is gone now (see its removal), but the underlying
    // promiscuous lookup was the real bug, not just prelude.tr's existence
    // -- fixed here by scoping the search to currentModuleName() (empty =
    // main file, which has no "self" module to search) instead of every
    // module ever loaded.
    const std::string &SelfModule = currentModuleName();
    if (!SelfModule.empty()) {
      for (const auto &Match : SymTable_.findInModules(CalleeName))
        if (Match.ModuleName == SelfModule)
          ModuleMatches.push_back(Match);
    }

    // Also allow a bare call to resolve via an explicit on-demand import
    // (`import module::CalleeName;` / `module::[..., CalleeName, ...]` /
    // `module::[*]`) made by THIS same context -- currentModuleName() is
    // exactly the right key (empty = main file), matching whatever
    // registerOnDemandImports() registered things under during hoisting.
    if (const auto *Flat = SymTable_.lookupFlatFunctionImport(SelfModule, CalleeName)) {
      // LEC-002: the flat import only ever registered the name; overloads of
      // it that the module did not mark `pub` must not join resolution.
      for (const auto &Match : SymTable_.findInModules(CalleeName))
        if (Match.ModuleName == Flat->SourceModule && Match.Symbol->IsPublic)
          ModuleMatches.push_back(Match);
    }

    // Prelude tier (owner decision 2026-10-07): `printline("x")`, `abs(-3)` and
    // `exit(1)` work with no import. It is the LAST resort, consulted only when
    // nothing else answers to the name -- not this file's own functions, not the
    // module's own, not an explicit on-demand import. So the prelude can never
    // make a program ambiguous: declaring your own `max(a: int, b: int)` just
    // hides math's, the way a local item hides a prelude name in Rust. (The
    // cost: a local `print` of three arguments also hides io's `print`, and a
    // call to io's one-argument one then reports an arity error naming yours.)
    if (CurrentFileMatches.empty() && ModuleMatches.empty()) {
      for (const auto &Match : SymTable_.findInModules(CalleeName))
        if (IsPreludeBareModule(Match.ModuleName) && Match.Symbol->IsPublic)
          ModuleMatches.push_back(Match);
    }
  } else {
    // ScopeCallee: an explicit `Left::Right(args)` call.
    CalleeName = ScopeCallee->getRightName();
    // FDN-003: if Left names a type, LeftName becomes its TypeIdentity from
    // here on (and for the TypeChecker and Codegen) -- every registry below
    // is keyed by identity.
    resolveScopeLeftType(*ScopeCallee, ScopeCallee->getLeftLoc());
    const std::string &LeftName = sem::leftName(*ScopeCallee);

    if (SymTable_.isEnumName(LeftName)) {
      // e.g. `Color::Red(...)` -- a real enum, but variants aren't callable.
      sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::EnumVariant);
      TypeError(Node.getLoc(), ErrCode::NotCallable, "I cannot call `" + LeftName + "::" + CalleeName +
                                   "`, which is an enum variant and not a function.",
                "Remove the `(...)`, because `" + LeftName + "::" + CalleeName +
                    "` is already a complete value.")
          .raise();
      return;
    }

    // `Shape::Circle(2.0)`: one argument per field, in order (F-14b).
    if (auto ET = SymTable_.lookupPayloadEnum(LeftName)) {
      sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::PayloadEnumVariant);
      const ErrorVariantInfo *Info = ET->getVariantInfo(CalleeName);
      const std::string Full = TypeIdentity::bareName(LeftName) + "::" + CalleeName;
      if (!Info) {
        RankedSuggestions Suggestions;
        Suggestions.Local =
            SuggestionIndex::suggestVisible(CalleeName, ET->getVariantNames());
        NoSuchVariantError(ScopeCallee->getRightLoc(), "enum", LeftName, CalleeName, Suggestions)
            .raise();
      } else if (Info->Fields.empty()) {
        TypeError(Node.getLoc(), ErrCode::NotCallable,
                  "I cannot call `" + Full + "`, which is an enum variant with no fields.",
                  "Remove the `(...)`, because `" + Full + "` is already a complete value.")
            .raise();
      } else if (Node.getArgs().size() != Info->Fields.size()) {
        const size_t Want = Info->Fields.size(), Got = Node.getArgs().size();
        ErrorPayloadError(Node.getLoc(),
                          "`" + Full + "` declares " + std::to_string(Want) + " field" +
                              (Want == 1 ? "" : "s") + " (" + payloadSignature(*Info) +
                              "), but I found " + std::to_string(Got) + " argument" +
                              (Got == 1 ? "" : "s") + ".",
                          "Pass one argument per field, in order.")
            .raise();
      } else {
        sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::PayloadEnumConstruct);
      }
      return;
    }

    if (SymTable_.isErrorTypeName(LeftName)) {
      // `ErrorType::Variant(args)` is the construction of an error value. A
      // variant with N >= 1 declared payload fields takes those N arguments,
      // or N + 1 where the extra trailing `string` is the message (LEC-004,
      // FREEZE.md §6.18); a variant with no fields takes exactly one
      // argument, its message (STD-002). Any other count is rejected here, by
      // arity alone -- the TypeChecker checks what each argument's TYPE is.
      // Args are already resolved (visitChild() at the top of this function),
      // so only the variant's EXISTENCE and arity need checking, mirroring
      // visitScopeAccess()'s bare-reference branch below (same
      // NoSuchVariantError, same suggestion mechanism).
      auto ET = SymTable_.lookupErrorType(LeftName);
      if (ET && !ET->hasVariant(CalleeName)) {
        RankedSuggestions Suggestions;
        Suggestions.Local =
            SuggestionIndex::suggestVisible(CalleeName, ET->getVariantNames());
        NoSuchVariantError(ScopeCallee->getRightLoc(), "error", LeftName,
                           CalleeName, Suggestions)
            .raise();
        return;
      }

      const ErrorVariantInfo *Info = ET ? ET->getVariantInfo(CalleeName) : nullptr;
      const size_t FieldCount = Info ? Info->Fields.size() : 0;
      const size_t ArgCount = Node.getArgs().size();
      const std::string Full = TypeIdentity::bareName(LeftName) + "::" + CalleeName;

      if (FieldCount == 0) {
        if (ArgCount == 1) {
          sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::ErrorVariantConstruct);
          return;
        }
        // e.g. `MathError::DivisionByZero(...)` with no message or several --
        // a variant with no fields is a value, not a function, exactly like a
        // plain `enum` variant just above.
        sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::ErrorVariantRef);
        TypeError(Node.getLoc(), ErrCode::NotCallable, "I cannot call `" + Full + "`, which is an error variant and not a function.",
                  "Remove the `(...)`, or pass exactly one `string` message, as in `" +
                      Full + "(\"...\")`.")
            .raise();
        return;
      }

      if (ArgCount == FieldCount || ArgCount == FieldCount + 1) {
        sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::ErrorVariantConstruct);
        return;
      }

      std::string Sig;
      for (size_t I = 0; I < Info->Fields.size(); ++I)
        Sig += (I ? ", " : "") + Info->Fields[I].Name + ": " +
               Info->Fields[I].Type->getName();
      sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::ErrorVariantRef);
      ErrorPayloadError(
          Node.getLoc(),
          "`" + Full + "` declares " + std::to_string(FieldCount) + " field" +
              (FieldCount == 1 ? "" : "s") + " (" + Sig + "), but I found " +
              std::to_string(ArgCount) + " argument" + (ArgCount == 1 ? "" : "s") + ".",
          "Pass one argument per field, in order: `" + Full + "(...)` takes " +
              std::to_string(FieldCount) + ", or " + std::to_string(FieldCount + 1) +
              " with a trailing `string` message.")
          .raise();
      return;
    }

    if (SymTable_.isKnownStruct(LeftName)) {
      // `StructName::new(...)` / `StructName::default()` -- construction,
      // reserved and dispatched BEFORE the general static-method lookup
      // below (so a struct can never declare an ordinary static/instance
      // method literally named `new` or `default` that would otherwise
      // shadow this -- Resolver::visitFuncDef already rejects declaring
      // `default` at all and declaring `new` as `static`, so the only
      // `new`/`default` internal names that can ever exist are the ones
      // this dispatch expects).
      //
      // Unlike an ordinary static method call (existence-only, never
      // bare-visibility-gated -- see 2.7.1/2.8.1), CONSTRUCTING a struct is
      // treated the same as naming its TYPE: bare (unqualified)
      // construction respects the same isTypeVisibleUnqualified() gate a
      // `mut r: Rect = ...` type annotation already goes through
      // (resolveWritten(), visitVarDecl) -- this mirrors exactly what
      // the now-removed visitStructInit() enforced for the old brace-
      // literal form, so `Rect::new(...)`/`Rect::default()` still requires
      // `Rect` to be visible from this file/module, not merely to exist
      // somewhere in the program.
      if (CalleeName == "new" || CalleeName == "default") {
        if (ScopeCallee->getModuleQualifier().empty()) {
          if (!SymTable_.isTypeVisibleUnqualified(currentModuleName(), LeftName)) {
            UnqualifiedTypeNotVisibleError(Node.getLoc(),
                                           TypeIdentity::bareName(LeftName),
                                           SymTable_.getTypeOwningModule(LeftName))
                .raise();
            return;
          }
        } else if (!validateModuleQualifier(ScopeCallee->getModuleQualifier(),
                                            LeftName,
                                            qualifierLoc(ScopeCallee->getLeftLoc(),
                                                         ScopeCallee->getModuleQualifier()))) {
          return;
        }
      }

      if (CalleeName == "default") {
        sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::DefaultConstruct);
        const int DefaultArgCount = static_cast<int>(Node.getArgs().size());
        if (DefaultArgCount != 0) {
          DefaultConstructorArityError(Node.getLoc(), LeftName, DefaultArgCount).raise();
        }
        return;
      }

      if (CalleeName == "new") {
        sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::ConstructorCall);
        const int NewArgCount = static_cast<int>(Node.getArgs().size());
        const std::string OwningModule = SymTable_.getTypeOwningModule(LeftName);
        const std::string CtorKey = LeftName + ".new";

        std::vector<const ResolverFunctionSymbol *> RawCurrentFileMatches;
        std::vector<ResolverSymbolTable::ModuleFunctionMatch> RawModuleMatches;
        if (OwningModule.empty()) {
          RawCurrentFileMatches = SymTable_.lookupCurrentFileFunctions(CtorKey);
        } else {
          for (const auto &Match : SymTable_.findInModules(CtorKey))
            if (Match.ModuleName == OwningModule)
              RawModuleMatches.push_back(Match);
          // LEC-002: `m::T::new(...)` where `new` is not `pub`. (`default()`
          // is never gated -- see FREEZE.md §6.15.)
          if (!filterToVisibleOverloads(RawModuleMatches, Node.getLoc(), CtorKey))
            return;
        }

        if (RawCurrentFileMatches.empty() && RawModuleMatches.empty()) {
          NoConstructorDefinedError(Node.getLoc(), LeftName).raise();
          return;
        }

        // Build a self-stripped copy of each overload (dropping Params[0],
        // always self -- 'new' can never be declared 'static', enforced by
        // visitFuncDef above) with ReturnType overridden to the struct's
        // own NamedType (its real declared return type is always 'void':
        // it mutates self in place, but the CALL EXPRESSION `StructName::
        // new(...)` itself evaluates to the constructed value). Pushing
        // these into callCandidates() lets EVERY downstream consumer --
        // the shared arity/signature code just below, and TypeChecker's
        // own overload-narrowing in visitFuncCall -- treat this exactly
        // like an ordinary resolved call, entirely unmodified. Codegen
        // reconstructs the TRUE (self-included) mangled name from this
        // stripped candidate instead of needing the original preserved
        // anywhere (see FuncCallExprAST::codegen()).
        auto stripSelf = [&](const ResolverFunctionSymbol &Sym) {
          auto Copy = std::make_shared<ResolverFunctionSymbol>(Sym);
          if (!Copy->Params.empty())
            Copy->Params.erase(Copy->Params.begin());
          Copy->ReturnType = makeResolvedNamedType(LeftName);
          return Copy;
        };

        std::vector<std::shared_ptr<ResolverFunctionSymbol>> StrippedCandidates;
        for (const auto *Sym : RawCurrentFileMatches)
          StrippedCandidates.push_back(stripSelf(*Sym));
        for (const auto &Match : RawModuleMatches)
          StrippedCandidates.push_back(stripSelf(*Match.Symbol));

        bool AnyArityMatch = false;
        for (const auto &Cand : StrippedCandidates) {
          if (Cand->arity() == NewArgCount ||
              (Cand->isVarArg() && NewArgCount >= Cand->arity())) {
            AnyArityMatch = true;
            break;
          }
        }

        if (!AnyArityMatch) {
          std::vector<std::string> AllSignatures;
          for (const auto &Cand : StrippedCandidates)
            AllSignatures.push_back(Cand->signature());
          auto Err = WrongArityError(Node.getLoc(), LeftName + "::new",
                                     NewArgCount, AllSignatures);
          for (const auto *Sym : RawCurrentFileMatches)
            Err.withRelated(toSourceLocation(Sym->DeclLoc), "candidate");
          for (const auto &Match : RawModuleMatches)
            Err.withRelated(candidateLocation(*Match.Symbol), "candidate");
          Err.raise();
          return;
        }

        for (const auto &Cand : StrippedCandidates) {
          if (Cand->arity() == NewArgCount ||
              (Cand->isVarArg() && NewArgCount >= Cand->arity()))
            sem::mutCallCandidates(Node).push_back(Cand);
        }
        if (sem::callCandidates(Node).size() == 1)
          sem::setResolvedCallTarget(Node, sem::callCandidates(Node)[0]);
        rejectTestCall(Node);
        return;
      }

      // `StructName::method(args)` -- a true STATIC method call: no
      // instance involved at all (unlike `instance.method(args)`, handled
      // entirely separately by visitMethodCall/MethodCallExprAST). A
      // static method is registered under the exact same "StructName.method"
      // internal name an INSTANCE method would be (see ParseFuncDef()'s
      // `::`-declaration branch), just without a `self` parameter -- so the
      // lookup here is byte-identical to the ModuleFunctionRef branch below,
      // just scoped to the struct's OWNING module (main file "" or a real
      // module name) instead of a qualifier that names a module directly.
      // Qualified access is never gated by bare-type visibility (2.7.1 in
      // the architecture doc) -- isKnownStruct() alone (existence) is the
      // only requirement, exactly like a qualified type annotation.
      sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::StaticMethodRef);
      // `Module::StructName::method(...)` -- the parser reinterprets a
      // second consecutive '::' the same way it does for
      // Module::EnumName::Variant (see ParsePrimaryBase()'s TOK_SCOPE
      // branch), landing the leading module name in ModuleQualifier rather
      // than LeftName/RightName. Without this check, a WRONG qualifier
      // (`mem::Vec2::zero()` when Vec2 actually lives in a different
      // module) was silently ignored entirely -- LeftName/RightName alone
      // determine the lookup below, and ModuleQualifier was never
      // consulted, so any qualifier (right or wrong) produced the same
      // result. Confirmed live before this check existed.
      if (!validateModuleQualifier(ScopeCallee->getModuleQualifier(), LeftName,
                                   qualifierLoc(ScopeCallee->getLeftLoc(),
                                                ScopeCallee->getModuleQualifier())))
        return;
      // A method may be declared outside the struct's owning module: a
      // file can add `static fn List.mine(...)` to a struct it imports
      // (issue #374). So search the same places the instance-call path
      // (`x.method()`, TypeChecker's MethodCallExprAST visit) searches --
      // this file's own functions and every module's -- not only the
      // owning module. Searching only the owning module left such a
      // method declared but uncallable: `List::mine(...)` was E054 while
      // `l.second()` on the same file's instance method worked.
      const std::string MethodKey = LeftName + "." + CalleeName;
      CurrentFileMatches = SymTable_.lookupCurrentFileFunctions(MethodKey);
      ModuleMatches = SymTable_.findInModules(MethodKey);
      if (!CurrentFileMatches.empty()) {
        // This file's own method is callable here, so a private one of
        // another module with the same name is simply not a candidate,
        // never a visibility error.
        const std::string From = currentModuleName();
        std::erase_if(ModuleMatches, [&](const auto &Match) {
          return Match.ModuleName != From && !Match.Symbol->IsPublic;
        });
      } else if (!filterToVisibleOverloads(ModuleMatches,
                                           ScopeCallee->getRightLoc(),
                                           MethodKey)) {
        // LEC-002: `T::method(...)` on a method its module did not mark `pub`.
        return;
      }
    } else if (!SymTable_.hasModule(LeftName)) {
      // Not an enum, struct, or module -- but if it's a real, declared
      // variable (an instance), give the specific "you meant '.'" error
      // instead of the generic "unknown qualifier" one. `p::get()` where
      // `p: SomeStruct` is a genuinely common mistake to make right after
      // learning static methods exist, and "isn't a known enum, struct,
      // or module" doesn't actually tell the user what they did wrong.
      if (SymTable_.lookupVariable(LeftName)) {
        ScopeOperatorOnInstanceError(ScopeCallee->getLeftLoc(), LeftName, CalleeName).raise();
        return;
      }
      RankedSuggestions QualifierSuggestions;
      auto QualifierSugg = SuggestionIndex::suggestVisible(
          LeftName, unknownQualifierSuggestionCandidates());
      for (const auto &S : QualifierSugg)
        QualifierSuggestions.Local.push_back(S + "::" + CalleeName);
      // ScopeCallee->getLeftLoc(), not Node.getLoc() -- the latter is the
      // whole call expression's location (lands on the call's '(' for a
      // `nosuchmodule::foo()`-shaped call), not the unresolved qualifier
      // token itself.
      abandonIfModuleMissing(LeftName);
      UnknownScopeQualifierError(ScopeCallee->getLeftLoc(), LeftName,
                                 QualifierSuggestions)
          .raise();
      return;
    } else {
      // LEC-008: the module exists, but this FILE must have imported it.
      if (!requireModuleImported(LeftName, currentModuleName(),
                                 ScopeCallee->getLeftLoc(), CalleeName))
        return;
      sem::setResolvedKind(*ScopeCallee, ScopeAccessKind::ModuleFunctionRef);
      // A 3-part `ModuleQualifier::LeftName::RightName` chain only has a
      // defined meaning when LeftName is an enum or struct (Module owns
      // it -- validated above/below); modules aren't nested inside other
      // modules via '::' at all, so a qualifier here is always meaningless.
      // Without this check it was silently IGNORED entirely -- LeftName
      // alone determined the lookup, so `mem::io::printline(...)` compiled
      // identically to `io::printline(...)` regardless of what the leading
      // qualifier said. Confirmed live before this check existed.
      if (!ScopeCallee->getModuleQualifier().empty()) {
        // The qualifier is what is wrong: `mem` in `mem::io::printline`,
        // written just before `io::`.
        const SourceLocation QualLoc =
            qualifierLoc(ScopeCallee->getLeftLoc(), ScopeCallee->getModuleQualifier());
        TypeError(QualLoc, ErrCode::InvalidModuleQualifier, "I cannot qualify the module `" + LeftName + "` with `" +
                                     ScopeCallee->getModuleQualifier() + "::`.",
                  "Remove the `" + ScopeCallee->getModuleQualifier() +
                      "::` prefix and write `" + LeftName + "::" + CalleeName +
                      "(...)`.")
            .raise();
        return;
      }
      // Explicit qualification means the search is scoped to EXACTLY the
      // named module -- no self-reference concept applies here, unlike the
      // bare-call case above.
      for (const auto &Match : SymTable_.findInModules(CalleeName))
        if (Match.ModuleName == LeftName)
          ModuleMatches.push_back(Match);
      // LEC-002: `m::helper(...)` where m did not mark `helper` `pub`.
      if (!filterToVisibleOverloads(ModuleMatches, ScopeCallee->getRightLoc(),
                                    CalleeName))
        return;
    }
  }

  if (CurrentFileMatches.empty() && ModuleMatches.empty()) {
    // An explicit `Module::func(...)` call where Module IS real but doesn't
    // have `func` needs its own, much more specific error than the bare-call
    // path below -- that path's hints ("import the module that defines it")
    // are actively confusing once the user has ALREADY written the
    // qualifier. ModuleMethodNotFoundError existed in Errors.h for exactly
    // this shape (written for the old dot-based module-call syntax) but was
    // never actually wired up anywhere -- confirmed by grep, dead code until
    // now.
    if (ScopeCallee && sem::resolvedKind(*ScopeCallee) == ScopeAccessKind::ModuleFunctionRef) {
      const std::string &LeftName = sem::leftName(*ScopeCallee);
      RankedSuggestions Suggestions;
      Suggestions.Local = SuggestionIndex::suggestVisible(
          CalleeName, SymTable_.getModuleFunctionNames(LeftName));
      ModuleMethodNotFoundError(Node.getLoc(), LeftName, CalleeName, Suggestions).raise();
      return;
    }

    // Same idea as ModuleMethodNotFoundError above, for the struct case:
    // `StructName::method(...)` where StructName is real but has no
    // (static OR instance -- either would show up here, since both share
    // the "StructName.method" registration name) method by that name.
    // Reuses StructMethodNotFoundError, the exact class the INSTANCE
    // (`instance.method()`) not-found path already raises, for one
    // consistent message regardless of which call form the user wrote.
    if (ScopeCallee && sem::resolvedKind(*ScopeCallee) == ScopeAccessKind::StaticMethodRef) {
      const std::string &LeftName = sem::leftName(*ScopeCallee);
      const std::string Prefix = LeftName + ".";
      std::vector<std::string> AllNames = SymTable_.getAllCurrentFileFunctionNames();
      std::vector<std::string> ModuleNames = SymTable_.getAllModuleFunctionNames();
      AllNames.insert(AllNames.end(), ModuleNames.begin(), ModuleNames.end());
      std::vector<std::string> BareMethodNames;
      for (const auto &N : AllNames)
        if (N.size() > Prefix.size() && N.compare(0, Prefix.size(), Prefix) == 0)
          BareMethodNames.push_back(N.substr(Prefix.size()));
      RankedSuggestions Suggestions;
      Suggestions.Local = SuggestionIndex::suggestVisible(CalleeName, BareMethodNames);
      StructMethodNotFoundError(
          Node.getLoc(), LeftName, CalleeName, Suggestions,
          SymTable_.isTypeVisibleUnqualified(currentModuleName(), LeftName))
          .raise();
      return;
    }

    // Before emitting an error, check whether the callee is a true language-level
    // bare intrinsic — one that is callable WITHOUT a module qualifier AND has no
    // module home in the standard library.
    //
    // As of now these are the bare intrinsics:
    //   - typeof(x)             — compile-time type name, no module
    //   - gc_alloc(n)           — MEM-001, typed-allocation surface for
    //   - gc_alloc_zeroed(n)      turf_rt_alloc/_zeroed/turf_rt_realloc
    //   - gc_realloc(p, n)        (src/sema/Intrinsics.h category 1)
    //   - heap(expr)            — FDN-001, safe-heap-allocation: heap(expr): &T
    //
    // Everything else comes from lib/std:
    //   - print / printline / input  → io.tr   (call as io.printline(...))
    //   - malloc / realloc / free    → mem.tr   (call as mem.malloc(...))
    //   - abs / power / sqrt / …     → math.tr  (call as math.abs(...))
    //   - assert / fail / assert_eq  → test.tr  (call as test::assert(...))
    //   - length (was lengthof(x))   → strings.tr (call as strings::length(x),
    //     part of the prelude -- see STRING_UFCS_OPERATOR_CHAR_RFC.md §7)
    //
    // A module-qualified call (io.printline(...)) never reaches this
    // function at all -- it's a MethodCallExprAST, handled by
    // visitMethodCall instead. This function only ever sees bare,
    // unqualified names, so no stdlib function name belongs in the
    // BareIntrinsics set below no matter how "primitive" it feels.
    // assert/fail/lengthof used to be listed here too, back when they were
    // compiler intrinsics; they're now ordinary, real Turf functions in
    // lib/std, resolved through the exact same module-function path as
    // everything else in this comment.
    //
    // We are only on this branch because NO declared function (the file's,
    // the module's, an import's, the prelude's) has this name, so a program
    // that declares its own `heap`/`typeof`/`gc_alloc` never gets here and its
    // function is called like any other. The answer is recorded on the call
    // (Node.resolvedIntrinsic()); no later pass compares the name again. The one
    // list of names is LookupIntrinsic() in src/sema/Intrinsics.h.
    if (BareIntrinsic Which = LookupIntrinsic(CalleeName); Which != BareIntrinsic::None) {
      // True bare intrinsic — skip error, TypeChecker validates arity/types.
      sem::setResolvedIntrinsic(Node, Which);
      return;
    }

    // The file has a definition of this name that failed to parse; its own
    // syntax error is already reported. Reporting every call to it as an
    // unknown function too only buries that error (turf-fuzz: a bad
    // `defer { }` in f() also gave E041 at each call of f). The calling
    // declaration is abandoned exactly as E041's raise() would abandon it --
    // it cannot be compiled without its callee -- just without a diagnostic.
    // With no recovery point armed raise() would exit instead, so E041 is
    // reported as before.
    if (FunctionFailedToParse(CalleeName) && g_recoverActive)
      throw RecoverUnwind{};

    RankedSuggestions Suggestions;

    auto CurrentNames = SuggestionIndex::suggestVisible(
        CalleeName, SymTable_.getAllCurrentFileFunctionNames());
    for (const auto &SuggestedName : CurrentNames) {
      for (const auto *Sym : SymTable_.lookupCurrentFileFunctions(SuggestedName)) {
        Suggestions.Local.push_back(Sym->signature());
      }
    }

    // Exact-name matches in OTHER modules (checked before the fuzzy pass
    // below, which deliberately skips exact matches -- see
    // SuggestionIndex::suggestFromCandidates' `Candidate == Query` guard,
    // since it exists for typo-correction, not this case). This is now the
    // single most common way to land in this branch: a real, correctly-
    // spelled function that exists in some OTHER imported module, called
    // bare with no qualifier -- e.g. `printline(x)` when `io.printline(x)`
    // was meant. Surface it as a real suggestion instead of the generic
    // "double-check the spelling" fallback, which is actively wrong here
    // (the spelling IS correct; the qualifier is just missing).
    for (const auto &Match : SymTable_.findInModules(CalleeName))
      Suggestions.Module[Match.ModuleName].push_back(Match.Symbol->signature());

    auto ModuleNames = SuggestionIndex::suggestVisible(
        CalleeName, SymTable_.getAllModuleFunctionNames());
    for (const auto &SuggestedName : ModuleNames) {
      for (const auto &Match : SymTable_.findInModules(SuggestedName)) {
        Suggestions.Module[Match.ModuleName].push_back(Match.Symbol->signature());
      }
    }

    // Issue #8 fix: also search intrinsic/builtin names (assert, fail,
    // typeof) so typos like `asert()` produce a proper suggestion.
    auto BuiltinMatches = SuggestionIndex::suggestBuiltins(CalleeName);
    for (const auto &B : BuiltinMatches)
      Suggestions.Local.push_back(B + "(...)");

    UnknownFunctionError(Node.getLoc(), CalleeName, Suggestions,
                         visibleTypeKind(CalleeName))
        .raise();
    return;
  }

  // ── Arity check ───────────────────────────────────────────────────────────
  // The symbol table already knows every overload's arity.  Before handing
  // the candidates to the TypeChecker, verify that at least one overload
  // accepts the number of arguments supplied at this call site.
  //
  // This is the authoritative arity check — no hardcoded maps anywhere.
  // WrongArityError fires here; Codegen never sees an arity mismatch.
  const int ArgCount = static_cast<int>(Node.getArgs().size());
  std::vector<std::string> AllSignatures;

  for (const auto *Sym : CurrentFileMatches)
    AllSignatures.push_back(Sym->signature());
  for (const auto &Match : ModuleMatches)
    AllSignatures.push_back(Match.Symbol->signature());

  bool AnyArityMatch = false;
  for (const auto *Sym : CurrentFileMatches) {
    // Vararg functions accept any number of args >= their declared param count
    if (Sym->arity() == ArgCount || (Sym->isVarArg() && ArgCount >= Sym->arity()))
    { AnyArityMatch = true; break; }
  }
  if (!AnyArityMatch) {
    for (const auto &Match : ModuleMatches) {
      if (Match.Symbol->arity() == ArgCount ||
          (Match.Symbol->isVarArg() && ArgCount >= Match.Symbol->arity()))
      { AnyArityMatch = true; break; }
    }
  }

  if (!AnyArityMatch) {
    auto Err = WrongArityError(Node.getLoc(), CalleeName, ArgCount, AllSignatures);
    for (const auto *Sym : CurrentFileMatches)
      Err.withRelated(toSourceLocation(Sym->DeclLoc), "candidate");
    for (const auto &Match : ModuleMatches)
      Err.withRelated(candidateLocation(*Match.Symbol), "candidate");
    // SL-7: a call one argument away from an overload gets the edit that
    // makes it fit, when exactly one such edit compiles.
    std::vector<std::vector<std::string>> Overloads;
    auto addOverload = [&](const ResolverFunctionSymbol &Sym) {
      if (Sym.isVarArg())
        return;
      std::vector<std::string> Names;
      for (const auto &P : Sym.Params)
        Names.push_back(P.Name);
      Overloads.push_back(std::move(Names));
    };
    for (const auto *Sym : CurrentFileMatches)
      addOverload(*Sym);
    for (const auto &Match : ModuleMatches)
      addOverload(*Match.Symbol);
    for (const auto &Alt : CompilerFixes::arityAlternatives(
             CalleeName, Node.ArgSpans, Overloads,
             [&](const std::string &Name) {
               return SymTable_.lookupVariable(Name) != nullptr;
             }))
      Err.withFixAlternative(Alt);
    Err.raise();
    return;
  }

  // Populate callCandidates() with only the arity-matching overloads.
  // TypeChecker::visitFuncCall then narrows further by type compatibility.
  for (const auto *Sym : CurrentFileMatches) {
    if (Sym->arity() == ArgCount || (Sym->isVarArg() && ArgCount >= Sym->arity()))
      sem::mutCallCandidates(Node).push_back(
          std::make_shared<ResolverFunctionSymbol>(*Sym));
  }
  for (const auto &Match : ModuleMatches) {
    if (Match.Symbol->arity() == ArgCount ||
        (Match.Symbol->isVarArg() && ArgCount >= Match.Symbol->arity()))
      sem::mutCallCandidates(Node).push_back(
          std::make_shared<ResolverFunctionSymbol>(*Match.Symbol));
  }

  // ── Set ResolvedCallTarget when unambiguous ───────────────────────────────
  // If exactly one overload matches the arity, the Resolver can commit to it
  // immediately.  Codegen reads ResolvedCallTarget blindly (Issue #9) — this
  // ensures it's always set for the common single-overload case, even when
  // the TypeChecker hasn't run.
  //
  // Multiple arity-matching candidates means the function has type-overloads
  // (e.g. add(int,int) and add(double,double)).  In that case TypeChecker
  // narrows to one via type compatibility and sets ResolvedCallTarget itself.
  if (sem::callCandidates(Node).size() == 1) {
    sem::setResolvedCallTarget(Node, sem::callCandidates(Node)[0]);
  }
  rejectTestCall(Node);
}


void Resolver::visitMethodCall(MethodCallExprAST &Node) {
  resolveWrittenTypeArgs(&Node);
  // Resolve argument expressions FIRST (mirrors visitFuncCall's own
  // ordering) so a genuinely broken argument (e.g. an undeclared variable)
  // is still reported even when the base itself turns out to be rejected
  // below -- errors accumulate across the whole Resolver pass rather than
  // stopping at the first one, so there's no reason to skip resolving the
  // arguments just because the call as a whole won't be allowed to proceed.
  for (const auto &Arg : Node.getArgs())
    visitChild(Arg.get());

  // `self.m(...)` inside an instance method: an edge in the call graph the
  // transitive "mutates self" closure is built from. Only a call on `self`
  // itself -- `self.field.m()` mutates the FIELD's value, which is a different
  // question this does not answer. The callee is the same struct's method, so
  // its full name shares the caller's "Struct." prefix.
  if (CurrentFuncDef_) {
    const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase());
    const std::string &CallerName = sem::functionName(*CurrentFuncDef_);
    const size_t Dot = CallerName.find('.');
    if (BaseVar && BaseVar->getName() == "self" && Dot != std::string::npos)
      SymTable_.noteSelfCall(CurrentFuncDef_, currentModuleName(),
                             CallerName.substr(0, Dot + 1) + Node.getMethod(),
                             static_cast<int>(Node.getArgs().size()) + 1);
  }

  // 'new'/'default' are reserved for construction (StructName::new(...)/
  // StructName::default()) and can never be invoked via '.', on ANY base --
  // checked unconditionally, up front, so a real instance is rejected here
  // too (a bare struct TYPE NAME base is separately, already caught by the
  // isKnownStruct() branch below via DotOperatorOnNonInstanceError, for
  // every method name, not just these two -- this check exists specifically
  // for the gap that WOULD otherwise remain: a real instance calling
  // `.new(...)` would otherwise resolve completely normally, since `new` is
  // registered as an ordinary '.'-declared instance method internally).
  if (Node.getMethod() == "new" || Node.getMethod() == "default") {
    ConstructorCalledOnInstanceError(Node.getLoc(), Node.getMethod()).raise();
    return;
  }

  // IMPORTANT — variable shadowing: a locally-declared variable of the same
  // spelling as a module or struct type ALWAYS takes priority, exactly like
  // ordinary lexical scoping everywhere else in the language. This is not a
  // hypothetical: `io` used to be auto-imported into EVERY Turf program via
  // lib/std/prelude.tr, so a variable literally named `io` used to always be
  // misread as the io module — `mut io: Thing = ...; io.show();` raised
  // "Unknown function 'io.show'" instead of calling Thing's struct method,
  // because the module check ran before any check for an actual declared
  // variable of that name.
  auto *BaseVar = dynamic_cast<VariableExprAST *>(
      const_cast<ExprAST *>(Node.getBase()));
  if (BaseVar) {
    auto ExistingVar = SymTable_.lookupVariable(BaseVar->getName());
    if (!ExistingVar)
      ExistingVar = captureOuterLocal(BaseVar->getName());
    if (ExistingVar) {
      // Base is a declared variable — resolve it directly (equivalent to
      // what visitVariable() would do, without re-running its lookup).
      sem::setResolvedSymbol(*BaseVar, ExistingVar);
      return;
    }
    if (SymTable_.hasModule(BaseVar->getName())) {
      // Base is a module qualifier used with '.' -- not allowed. '.' is
      // instance-member-access only; a module-qualified call must use
      // '::' (io::printline(...), not io.printline(...)). This used to
      // silently succeed via VariableExprAST::ResolvedModuleName, a legacy
      // resolution path threaded all the way through TypeChecker/Codegen
      // that made '.' a working, undocumented alias for '::' here --
      // confirmed live before this check existed. That field (and its
      // downstream TypeChecker.cpp/Codegen.cpp readers) are left in place
      // purely as defense-in-depth; they can no longer be reached in a
      // real compile now that this branch always raises and returns
      // instead of ever setting it.
      DotOperatorOnNonInstanceError(BaseVar->getLoc(), BaseVar->getName(),
                                    "module", Node.getMethod())
          .raise();
      return;
    }
    // FDN-003: BaseVar is a spelling; "is it a struct type name" means "is
    // any struct, in any module, spelled this way".
    const auto SpelledTypes = SymTable_.identitiesWithBareName(BaseVar->getName());
    if (std::any_of(SpelledTypes.begin(), SpelledTypes.end(),
                    [&](const std::string &Id) { return SymTable_.isKnownStruct(Id); })) {
      // Base is a bare struct TYPE name used with '.' -- same rule as the
      // module case just above: only '::' can invoke a static method
      // (StructName::method(...)), never '.'. This used to silently
      // succeed for any method whose arity happened to match with no
      // `self` (i.e. any `::`-declared static method, or coincidentally
      // any '.'-declared instance method called with one fewer argument
      // than it actually needs) via VariableExprAST::IsStructName, a
      // legacy path originally added only to turn a compiler CRASH into a
      // clean arity error -- never intended to make '.' a real, working
      // way to call a static method, but it accidentally became exactly
      // that once true static methods (fn StructName::method(...), no
      // self at all) were introduced. Confirmed live before this check
      // existed. IsStructName is left in place (TypeChecker.cpp/
      // Codegen.cpp still read it) as defense-in-depth only, same
      // rationale as ResolvedModuleName above.
      DotOperatorOnNonInstanceError(BaseVar->getLoc(), BaseVar->getName(),
                                    "struct type", Node.getMethod())
          .raise();
      return;
    }
    // Base is neither a declared variable, a module, nor a struct name —
    // resolve normally so visitVariable() raises the proper ReferenceError.
    visitChild(Node.getBase());
    return;
  }
  // Base is a complex expression — resolve normally.
  visitChild(Node.getBase());
}


void Resolver::visitFieldAccess(FieldAccessExprAST &Node) {
  visitChild(Node.getBase());
}


// `<expr> recover ...` (docs/architecture/errors_and_recover.md). Resolves the
// wrapped `!T` expression first (populating its callee's callCandidates()/
// ResolvedCallTarget, needed below), then dispatches on which of the three
// forms this is.
void Resolver::visitRecoverExpr(RecoverExprAST &Node) {
  visitChild(const_cast<ExprAST *>(Node.getWrapped()));

  if (Node.getKind() == RecoverKind::Produce) {
    visitChild(const_cast<ExprAST *>(Node.getProduceExpr()));
    return;
  }

  // Run / AsRun: the block gets its own scope, mirroring if/while/function
  // bodies -- needed so AsRun's bound name doesn't leak past the block.
  SymTable_.enterScope();

  if (Node.getKind() == RecoverKind::AsRun) {
    // Bare-error restriction (docs/architecture/errors_and_recover.md):
    // `recover as err run` is rejected when every error type this call can
    // actually fail with (per the callee's PossibleErrorTypeNames, computed by
    // CollectReturnedErrorTypeNames -- see its own doc comment on why it's
    // unfiltered) is bare-form (`error Name;`, sugar for one informationless
    // DEFAULT variant, nothing to discriminate on). If the callee is
    // ambiguous (overloaded, no unique ResolvedCallTarget) or has no
    // apparent error-shaped return at all, conservatively allow it --
    // erring toward under-flagging, same rationale as MutatesSelfField's
    // doc comment for hard-error-gating checks.
    //
    // LEC-004: a callee that passes another call's error on (a `try`, or the
    // older `recover as err run { return err; }`) can fail with an error type
    // none of its own `return`s names, so what its PossibleErrorTypeNames
    // lists is not everything it can fail with -- the check would be guessing
    // from half the set. Skipped for it, the same conservative side as above.
    if (const auto *Call = dynamic_cast<const FuncCallExprAST *>(Node.getWrapped())) {
      if (const auto *Target = sem::getResolvedCallTarget(*Call);
          Target && !Target->ReturnsReboundError) {
        std::vector<std::string> RealErrorTypes;
        for (const auto &Name : Target->PossibleErrorTypeNames)
          if (SymTable_.isErrorTypeName(Name))
            RealErrorTypes.push_back(Name);

        if (!RealErrorTypes.empty()) {
          bool AllBare = true;
          for (const auto &Name : RealErrorTypes) {
            auto ET = SymTable_.lookupErrorType(Name);
            if (ET && !ET->isBareForm()) {
              AllBare = false;
              break;
            }
          }
          if (AllBare) {
            BareErrorAsBindingError(Node.getLoc(), Node.getBoundName()).raise();
          }
        }
      }
    }

    SourceLocation Loc = Node.getLoc();
    sem::setResolvedSymbol(Node, SymTable_.declareVariable(Node.getBoundName(), TurfAnyError(),
                                                           {Loc.Line, Loc.Col}));
  }

  visitChild(const_cast<ExprAST *>(Node.getBlock()));
  SymTable_.exitScope();
}


// `try <expr>` (LEC-004, FREEZE.md §6.18). The operand is an ordinary
// expression. The one rule the Resolver owns is that a `try` may not sit inside
// a `defer`: it returns out of the enclosing function, which a statement that
// is already running on the way out of that function may not do (INV-DEFER-2).
// `FindEscapingControlFlow()` (ResolverStmt.cpp) cannot catch it -- a `try` is
// an EXPRESSION, buried wherever an expression can be, where that finder only
// walks statements -- so this counts the `defer`s around the node instead.
// Whether the enclosing function can be returned from at all, and whether the
// operand can fail, are typing questions (TypeChecker::visitTry()).
void Resolver::visitTry(TryExprAST &Node) {
  if (DeferDepth_ > 0)
    TryMisuseError(
        Node.getLoc(), "I cannot use `try` in a deferred statement, because there is nowhere to pass the error on to.",
        "Handle the error inside the deferred statement with "
        "`defer f() recover run { ... };`.")
        .raise();
  visitChild(Node.getOperand());
}


// Handles a `Left::Right` node reached as an ordinary expression -- i.e.
// NOT as the direct callee of a FuncCallExprAST (that case is handled
// specially and more narrowly by visitFuncCall itself, mirroring how a bare
// VariableExprAST callee is special-cased there too, so this function never
// even sees it). What's left for this function to disambiguate:
//   - EnumName::Variant used as a value (e.g. `mut c: Color = Color::Red;`)
//     -- the original, only-ever-supported meaning of this node.
//   - Module::something referenced but NOT called -- this language has no
//     first-class functions, so there is no valid non-call meaning of a
//     module-qualified name; reported as a clean error instead of reaching
//     Codegen and crashing (FuncCallExprAST::codegen() already has a
//     "First-class functions are not supported yet" internal error for
//     exactly this shape once it gets that far un-rejected).
void Resolver::visitScopeAccess(ScopeAccessExprAST &Node) {
  resolveWrittenTypeArgs(&Node);
  // FDN-003: see the identical call in visitFuncCall().
  resolveScopeLeftType(Node, Node.getLeftLoc());
  const std::string &LeftName = sem::leftName(Node);
  const std::string &RightName = Node.getRightName();

  if (SymTable_.isEnumName(LeftName)) {
    sem::setResolvedKind(Node, ScopeAccessKind::EnumVariant);
    // Module::EnumName::Variant -- the parser already reinterpreted the
    // module-qualified enum name into ModuleQualifier/LeftName by the time
    // this runs; validate it the same way a qualified type/struct-literal
    // is (Resolver::validateModuleQualifier()).
    if (!validateModuleQualifier(Node.getModuleQualifier(), LeftName, qualifierLoc(Node.getLeftLoc(), Node.getModuleQualifier())))
      return;
    if (RightName != "COUNT" && RightName != "VALUES" && RightName != "NAMES") {
      auto ET = SymTable_.lookupEnumType(LeftName);
      if (ET && !ET->hasVariant(RightName)) {
        RankedSuggestions Suggestions;
        Suggestions.Local = SuggestionIndex::suggestVisible(RightName, ET->getVariants());
        NoSuchVariantError(Node.getRightLoc(), "enum", LeftName, RightName, Suggestions)
            .raise();
      }
    }
    return;
  }

  if (auto ET = SymTable_.lookupPayloadEnum(LeftName)) {
    sem::setResolvedKind(Node, ScopeAccessKind::PayloadEnumVariant);
    if (!validateModuleQualifier(Node.getModuleQualifier(), LeftName, qualifierLoc(Node.getLeftLoc(), Node.getModuleQualifier())))
      return;
    const ErrorVariantInfo *Info = ET->getVariantInfo(RightName);
    const std::string Full = TypeIdentity::bareName(LeftName) + "::" + RightName;
    if (!Info) {
      RankedSuggestions Suggestions;
      Suggestions.Local = SuggestionIndex::suggestVisible(RightName, ET->getVariantNames());
      NoSuchVariantError(Node.getRightLoc(), "enum", LeftName, RightName, Suggestions).raise();
    } else if (!Info->Fields.empty() && !sem::isTagOperand(Node)) {
      ErrorPayloadError(Node.getPathSpan(),
                        "I cannot use `" + Full + "` on its own, because it declares payload "
                            "fields (" + payloadSignature(*Info) + ").",
                        "Construct it with its payload as `" + Full + "(...)`, or test for it "
                            "in a `compare` with `matches " + Full + "(..):`.")
          .raise();
    }
    return;
  }

  if (SymTable_.isErrorTypeName(LeftName)) {
    // Bare `ErrorType::Variant` reference
    // (docs/architecture/errors_and_recover.md) -- e.g. `return
    // MathError::DivisionByZero;` or `err == MathError:: DivisionByZero`.
    // Mirrors the EnumVariant branch above: a bare variant is a complete
    // value -- unless it declares payload fields (LEC-004), in which case it
    // has no value of its own, only an identity.
    sem::setResolvedKind(Node, ScopeAccessKind::ErrorVariantRef);
    auto ET = SymTable_.lookupErrorType(LeftName);
    if (!ET)
      return; // Should not happen -- isErrorTypeName() just confirmed it.

    if (!ET->hasVariant(RightName)) {
      RankedSuggestions Suggestions;
      Suggestions.Local = SuggestionIndex::suggestVisible(RightName, ET->getVariantNames());
      NoSuchVariantError(Node.getRightLoc(), "error", LeftName, RightName, Suggestions)
          .raise();
      return;
    }

    // A variant with fields can't be a value without its payload. It stays
    // legal where only its identity is read -- `err == E::V`, never looking at
    // a payload -- which Resolver::visitBinary() marks, and as a pattern head.
    const ErrorVariantInfo *Info = ET->getVariantInfo(RightName);
    if (Info && !Info->Fields.empty() && !sem::isTagOperand(Node)) {
      const std::string Full = TypeIdentity::bareName(LeftName) + "::" + RightName;
      std::string Sig;
      for (size_t I = 0; I < Info->Fields.size(); ++I)
        Sig += (I ? ", " : "") + Info->Fields[I].Name + ": " +
               Info->Fields[I].Type->getName();
      ErrorPayloadError(
          Node.getPathSpan(),
          "I cannot use `" + Full + "` on its own, because it declares payload fields (" + Sig + ").",
          "Construct it with its payload as `" + Full + "(...)`, or test for it "
          "in a `compare` with `matches " + Full + "(..):`.")
          .raise();
    }
    return;
  }

  if (SymTable_.hasModule(LeftName)) {
    if (!requireModuleImported(LeftName, currentModuleName(), Node.getLeftLoc(), RightName))
      return;
    // `module::CONST` -- a qualified reference to an `export immut`
    // constant. Checked BEFORE the "functions aren't first-class" fallback
    // just below, since a constant genuinely IS usable as a value (unlike a
    // bare `module::function`).
    if (const auto *Const = SymTable_.findModuleConstant(LeftName, RightName)) {
      if (!Const->IsPublic && LeftName != currentModuleName()) {
        raisePrivateConstant(Node.getLoc(), LeftName, *Const);
        return;
      }
      sem::setResolvedKind(Node, ScopeAccessKind::ModuleConstantRef);
      sem::setResolvedConstant(Node, Const);
      return;
    }
    // A module name IS real, but a function value is spelled by its bare
    // name (`twice` after `import m::twice;`); the qualified form is only
    // ever called.
    TypeError(Node.getLoc(), ErrCode::NotAValue, "I cannot use `" + LeftName + "::" + RightName +
                                 "` as a value, because a qualified function name can only be called.",
              "Import it by name with `import " +
                  LeftName + "::" + RightName + ";` and write `" + RightName +
                  "`, or call it as `" + LeftName + "::" + RightName + "(...)`.")
        .raise();
    return;
  }

  if (SymTable_.isKnownStruct(LeftName)) {
    // A struct name IS real, but a static method is only ever called; it
    // has no value form.
    sem::setResolvedKind(Node, ScopeAccessKind::StaticMethodRef);
    TypeError(Node.getLoc(), ErrCode::NotAValue, "I cannot use `" + LeftName + "::" + RightName +
                                 "` as a value, because a static method can only be called.",
              "Wrap the call in a plain function and use that function's name "
              "as the value.")
        .raise();
    return;
  }

  // Same "you meant '.'" specific-error upgrade as visitFuncCall's
  // equivalent fallback -- see its comment for why this is worth
  // distinguishing from the generic "unknown qualifier" case below.
  if (SymTable_.lookupVariable(LeftName)) {
    ScopeOperatorOnInstanceError(Node.getLeftLoc(), LeftName, RightName).raise();
    return;
  }

  RankedSuggestions Suggestions;
  auto QualifierSugg = SuggestionIndex::suggestVisible(
      LeftName, unknownQualifierSuggestionCandidates());
  for (const auto &S : QualifierSugg)
    Suggestions.Local.push_back(S + "::" + RightName);
  abandonIfModuleMissing(LeftName);
  UnknownScopeQualifierError(Node.getLoc(), LeftName, Suggestions).raise();
}
