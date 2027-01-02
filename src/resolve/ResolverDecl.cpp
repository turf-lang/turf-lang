/**
 * @file ResolverDecl.cpp
 * @brief Declaration resolution: fn/struct/enum/error/extern/array/module-import, type-name validation.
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
#include "sema/TypeWalk.h"
#include "resolve/SymbolTable.h"

#include <algorithm> // std::find

#include "frontend/AST.h"
#include "sema/Builtins.h"        // LookupBuiltin — for skipping bare intrinsics in visitFuncCall
#include "diagnostics/Errors.h"          // ReferenceError, DuplicateDeclarationError
#include "diagnostics/ErrorsFlow.h"      // SemanticError
#include "resolve/ResolverSymbolTable.h"
#include "resolve/ResolverInternal.h"
#include "frontend/AnnotationRegistry.h" // KnownAnnotations
#include "frontend/TestRegistry.h"
#include "diagnostics/SuggestionIndex.h" // SuggestionIndex::suggestVisible
#include "sema/Types.h"           // RankedSuggestions

#include <memory>
#include <unordered_set>


// Functions already given NeverReturnsErrorWarning in this compile, by
// "file:line:col". Per compile, not per Resolver: main.cpp resolves every
// function with two Resolvers (see visitFuncDef()). It used to be a
// function-local static keyed by line and column alone, so it never reset
// -- a second analysis in one process (an editor re-checking the same file
// on every keystroke) silently lost the warning -- and one file's function
// at 10:1 hid the warning for another file's at 10:1.
//
// LEC-003: also holds the keys FirstWarningAt() hands out -- the TypeChecker's
// own warnings hit the same two-ASTs-per-function duplication (it runs over
// both the pre-pass and the main-pass tree), and need the same per-compile
// reset the facade's Push/PopResolverCompileState() already gives this set.
static std::unordered_set<std::string> NeverReturnsErrorWarned;
static std::vector<std::unordered_set<std::string>> SavedResolverCompileStates;

bool FirstWarningAt(const std::string &Kind, const SourceLocation &Loc) {
  return NeverReturnsErrorWarned
      .insert(Kind + "@" + Loc.Filename + ":" + std::to_string(Loc.Line) + ":" +
              std::to_string(Loc.Col))
      .second;
}

void PushResolverCompileState() {
  SavedResolverCompileStates.push_back(std::move(NeverReturnsErrorWarned));
  NeverReturnsErrorWarned.clear();
}

void PopResolverCompileState() {
  NeverReturnsErrorWarned = std::move(SavedResolverCompileStates.back());
  SavedResolverCompileStates.pop_back();
}

/// LEC-002: a declaration inside a function body is local to it -- no other
/// module can ever name it -- so `pub` there means nothing and is an error
/// (FREEZE.md §6.15), not a silently ignored bit. Done here rather than in the
/// Parser for the same reason `export` is (ExportOutsideTopLevelError): the
/// Parser cannot cheaply tell "inside a function body" from "inside a
/// top-level `unsafe { }` block that is about to be flattened", and the
/// Resolver's FunctionNestingDepth_ already can.
static void rejectLocalVisibility(const VisibleDecl &D, int FunctionNestingDepth) {
  if (FunctionNestingDepth > 0 && D.isPublic())
    MisplacedVisibilityError(D.getVisibility().Loc,
                             MisplacedVisibilityError::Where::InsideFunction)
        .raise();
}

/// Checks every annotation on a declaration. The Parser accepts any `@name`,
/// so this is what stops a misspelt `@ownrship(acquires)` -- or a misspelt
/// argument, `@ownership(aquires)` -- from silently turning a check off: an
/// annotation no pass has claimed is an error with a "did you mean", and a
/// claimed one is checked by the pass that owns it (AnnotationRegistry.h)
/// against the parameters and return type it sits on.
static void checkAnnotations(const AnnotatedDecl &Decl,
                             const std::vector<std::pair<std::string, TurfTypePtr>> &Params,
                             const TurfTypePtr &ReturnType, bool IsExtern) {
  for (const Annotation &Ann : Decl.getAnnotations()) {
    const auto &Known = KnownAnnotations();
    const AnnotationSpec *Spec = nullptr;
    std::vector<std::string> Names;
    for (const auto &S : Known) {
      Names.push_back(S.Name);
      if (Ann.Name == S.Name)
        Spec = &S;
    }
    if (!Spec) {
      std::string List;
      for (size_t I = 0; I < Names.size(); ++I)
        List += (I ? ", `@" : "`@") + Names[I] + "`";
      auto Near = SuggestionIndex::suggestVisible(Ann.Name, Names);
      std::string Hint = Near.empty()
                             ? "Use one of the known annotations: " + List + "."
                             : "Write `@" + Near.front() +
                                   "` instead, or use one of the known annotations: " +
                                   List + ".";
      InvalidAnnotationError(Ann.Loc, "I do not know an annotation named `@" + Ann.Name + "`.",
                             Hint)
          .raise();
      continue;
    }
    annotationProblemAt() = {};
    annotationProblemHint().clear();
    std::string Problem =
        Spec->Validate(Ann, Params, ReturnType, IsExtern, Decl.getAnnotations());
    // The argument the problem is about, when the validator named one.
    const SourceLocation ProblemAt =
        annotationProblemAt().Line > 0 ? annotationProblemAt() : Ann.Loc;
    if (!Problem.empty())
      InvalidAnnotationError(
          ProblemAt, Problem,
          !annotationProblemHint().empty() ? annotationProblemHint()
          : Ann.Name == TestAnnotation::Name
              ? std::string("Put `@test`, or `@test(<outcome>, <options>)`, on a function that "
                            "takes nothing and returns `void` or `!void`. The outcomes are ") +
                    TestAnnotation::OutcomeList + "; the options are " +
                    TestAnnotation::OptionList + "."
              : Ann.Name == "ownership"
                  ? std::string("Write `@ownership(acquires)` on a function that returns a "
                                "fresh allocation, or `@ownership(releases: p)` on one that "
                                "frees its parameter `p`.")
                  : std::string("Put the annotation on a declaration it describes, as in "
                                "`@ownership(acquires)` on a function that returns a "
                                "fresh allocation."))
          .raise();
  }
}

static void checkAnnotations(const FuncDefExprAST &Node) {
  std::vector<std::pair<std::string, TurfTypePtr>> Params;
  for (const auto &P : sem::params(Node))
    Params.emplace_back(P.Name, P.Type);
  checkAnnotations(Node, Params, sem::returnTypePtr(Node), /*IsExtern=*/false);
}

static void checkAnnotations(const ExternFuncDeclExprAST &Node) {
  checkAnnotations(Node, sem::externParams(Node), sem::externReturnType(Node),
                   /*IsExtern=*/true);
}

// TDP-2-006: a compile_error test's body is expected to be rejected. Its own
// recovery point lets the error that rejects it end only this declaration:
// the error is the test's (TestRegistry.h), the rest of the program goes on
// being resolved, and every later pass skips the declaration
// (TestBodyFailed). An error the registry did not take is an ordinary one
// and unwinds as before.
void Resolver::visitFuncDef(FuncDefExprAST &Node) {
  if (!TestRegistry::isExpectedToFail(Node)) {
    resolveFuncDef(Node);
    return;
  }
  const int SavedNesting = FunctionNestingDepth_, SavedDefer = DeferDepth_;
  const size_t SavedDepth = SymTable_.currentDepth();
  const auto SavedModules = ModuleStack_;
  const auto SavedTypeParams = CurrentFuncTypeParams_;
  const auto SavedSizeParams = CurrentSizeParams_;
  const FuncDefExprAST *SavedFunc = CurrentFuncDef_, *SavedEnclosing = EnclosingFuncDef_;
  const bool SavedRecover = g_recoverActive;
  // A compile_error test's first error ends its body here, where the test
  // registry sees it: its statements do not recover on their own (DX-8).
  const bool SavedRecoverStatements = RecoverStatements_;
  RecoverStatements_ = false;
  g_recoverActive = true;
  try {
    resolveFuncDef(Node);
  } catch (const RecoverUnwind &) {
    g_recoverActive = SavedRecover;
    RecoverStatements_ = SavedRecoverStatements;
    if (!TestRegistry::lastErrorCaptured())
      throw;
    FunctionNestingDepth_ = SavedNesting;
    DeferDepth_ = SavedDefer;
    SymTable_.resetToDepth(SavedDepth);
    ModuleStack_ = SavedModules;
    CurrentFuncTypeParams_ = SavedTypeParams;
    CurrentSizeParams_ = SavedSizeParams;
    CurrentFuncDef_ = SavedFunc;
    EnclosingFuncDef_ = SavedEnclosing;
    sem::setFact(Node, SemanticModel::Fact::TestBodyFailed);
    return;
  }
  g_recoverActive = SavedRecover;
  RecoverStatements_ = SavedRecoverStatements;
}

void Resolver::checkTestFunction(const FuncDefExprAST &Node) {
  const Annotation *Ann = TestAnnotation::find(Node);
  TestAnnotation::Spec Spec;
  if (!Ann || !TestAnnotation::parse(*Ann, Spec).empty())
    return;
  const char *Hint = "Write the test as a plain top-level function with `@test` on the line "
                     "above it, as in `fn parses_a_port(): void { ... }`.";
  if (!Node.getTypeParams().empty() || !Node.SizeParams.empty())
    InvalidAnnotationError(Ann->Loc, "I cannot run a generic function as a test, because `turf test` has no type to run it with.",
                           Hint)
        .raise();
  if (sem::functionName(Node).find('.') != std::string::npos)
    InvalidAnnotationError(Ann->Loc, "I cannot use a method as a test, because `@test` marks a top-level function.",
                           Hint)
        .raise();
  if (sem::functionName(Node) == "main")
    InvalidAnnotationError(Ann->Loc, "I cannot use `main` as a test, because it is the program's entry point.",
                           Hint)
        .raise();
  if (Node.hasCallerLocation())
    InvalidAnnotationError(Ann->Loc, "I cannot use `@caller_location` on a test, because a test has no caller.",
                           Hint)
        .raise();
  if (Spec.Kind == TestAnnotation::Outcome::Error) {
    // Resolved the way a written `Type::Variant` is: `ParseError`, an
    // imported `FsError`, or `fs::FsError`.
    const char *ErrorHint = "Name a variant of an error type the program declares or imports, "
                            "as in `@test(error, ParseError::Empty)`.";
    const size_t Sep = Spec.ErrorType.rfind("::");
    const std::string Qualifier = Sep == std::string::npos ? "" : Spec.ErrorType.substr(0, Sep);
    const std::string TypeName =
        Sep == std::string::npos ? Spec.ErrorType : Spec.ErrorType.substr(Sep + 2);
    auto Identity = tryResolveTypeSpelling(Qualifier, TypeName, currentModuleName());
    auto ET = Identity && SymTable_.isErrorTypeName(*Identity)
                  ? SymTable_.lookupErrorType(*Identity)
                  : nullptr;
    // The `Type::Variant` argument, written as the error outcome's second one.
    SourceLocation ErrorArgAt = Ann->Loc;
    for (const auto &A : Ann->Args)
      if (A.Key.empty() && A.Value == Spec.ErrorType + "::" + Spec.ErrorVariant)
        ErrorArgAt = A.Loc;
    if (!ET)
      InvalidAnnotationError(ErrorArgAt, "I cannot use `" + Spec.ErrorType + "` in `@test`, because it is not an error type.", ErrorHint)
          .raise();
    else if (!ET->hasVariant(Spec.ErrorVariant))
      InvalidAnnotationError(ErrorArgAt,
                             "The error type `" + Spec.ErrorType + "` has no variant `" +
                                 Spec.ErrorVariant + "`.",
                             ErrorHint)
          .raise();
    else
      TestRegistry::noteErrorTag(Node, *Identity + "::" + Spec.ErrorVariant);
  }
}

void Resolver::resolveFuncDef(FuncDefExprAST &Node) {
  if (FunctionNestingDepth_ > 0) {
    NestedFunctionError(Node.getNameLoc(), sem::functionName(Node)).raise();
    return;
  }
  checkAnnotations(Node);
  checkTestFunction(Node);

  // LEC-002 stage 5: a `pub` signature may not mention this module's private
  // types. The receiver (`self`) is skipped: a `pub` method of a private type
  // is not a leak, since no importer can obtain that type's value except
  // through some other public item, which is checked in its own right.
  if (Node.isPublic()) {
    // One type at a time, each at its own place in the signature: the
    // diagnostic underlines the private type, not the function's name.
    const std::string Shown = TypeIdentity::bareName(sem::functionName(Node));
    const char *Kind = Shown.find('.') != std::string::npos ? "method" : "function";
    for (const auto &P : sem::params(Node))
      if (P.Name != "self")
        checkNoPrivateInPublic(P.TypeLoc.Line > 0 ? P.TypeLoc : Node.getNameLoc(), Kind, Shown,
                               {P.Type.get()});
    checkNoPrivateInPublic(Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : Node.getNameLoc(), Kind,
                           Shown, {sem::returnType(Node)});
  }

  // `new`/`default`/`static` reservation checks. These are all syntactically
  // valid (ParseFuncDef() parses them fine -- see its own comment on why:
  // this mirrors how `export mut` parses fine and is rejected here, in the
  // Resolver, rather than in the parser). Internal method names are always
  // "StructName.method" (ParseFuncDef()'s '.'-declaration branch); an
  // ordinary free function's name never contains '.', so this split is
  // unambiguous and correctly a no-op for anything not struct-bound.
  {
    const std::string &FullName = sem::functionName(Node);
    size_t Dot = FullName.find('.');
    bool IsStructBound = Dot != std::string::npos;
    std::string MethodPart = IsStructBound ? FullName.substr(Dot + 1) : FullName;

    if (IsStructBound && MethodPart == "default") {
      // `default()` is compiler-synthesized (recursively default-inits
      // every field, reusing GetDefaultValue()) and can never be
      // hand-written -- there is no user code to run, so a body here would
      // just be silently unreachable in practice (StructName::default()
      // never calls it, see Resolver::visitFuncCall's DefaultConstruct
      // dispatch).
      ReservedConstructorNameError(Node.getNameLoc(), FullName.substr(0, Dot)).raise();
      return;
    }
    // `fn<Holder> Holder.count()`: the receiver names one of the method's
    // own type parameters, which shadows any struct of that name, so `self`
    // would be a pointer to "some type" with no fields or methods. The
    // body's first `self.x` was an internal compiler error (turf-fuzz #20).
    if (IsStructBound) {
      const std::string Receiver = FullName.substr(0, Dot);
      const auto OwnParams = Node.getTypeOnlyParams();
      if (std::find(OwnParams.begin(), OwnParams.end(), Receiver) != OwnParams.end()) {
        TypeError(Node.getNameLoc(), ErrCode::MethodOnNonStruct,
                  "I cannot declare methods on `" + Receiver + "`, because it is a type parameter of `" +
                      FullName + "` and not a struct.",
                  "Name the struct after the `<...>` list and give the type "
                  "parameters other names, as in `fn<T> Box.get(): T` for "
                  "`struct Box<T>`.")
            .raise();
        return;
      }
    }
    if (Node.isStaticDecl() && !IsStructBound) {
      // `static` only makes sense as "no self" on a struct-bound method --
      // on a free function it's meaningless (a free function never had
      // self to begin with).
      StaticOutsideStructError(Node.getNameLoc(), FullName).raise();
      return;
    }
    if (Node.isStaticDecl() && IsStructBound && MethodPart == "new") {
      // `new` always constructs via `self` (StructName::new(...) allocates
      // a fresh instance and calls this with that as self) -- 'static'
      // would mean no self at all, contradicting its entire purpose.
      ConstructorCannotBeStaticError(Node.getNameLoc(), FullName.substr(0, Dot)).raise();
      return;
    }

    // An instance method (anything with `self`, `new` included) on a
    // GENERIC struct must be generic itself: `self`'s layout depends on the
    // struct's type arguments, so the method needs one monomorphized copy
    // per instantiation, and only a declaration with type parameters is a
    // template the monomorphizer can clone. `fn Box.count()` on `struct
    // Box<T>` used to parse, resolve and typecheck, then die at its first
    // call as "Internal error: no generic method declaration found for
    // 'Box.count' during monomorphization" -- in the struct's own file or
    // on an imported struct alike. Rejected here with the exact fix rather
    // than inferred: silently giving the method the struct's parameter
    // names would re-bind any `T` its body already uses to mean a real
    // type. Static methods have no `self` and work as ordinary functions.
    // Skipped while resolving a monomorphized clone
    // (SuppressUnqualifiedVisibilityCheck_ is set only then --
    // resolveMonomorphizedClone(), Resolver.h): a clone is a concrete copy
    // of a generic method whose TypeParams were cleared on purpose.
    if (IsStructBound && !Node.isStaticDecl() && Node.getTypeParams().empty() &&
        !SuppressUnqualifiedVisibilityCheck_) {
      auto Generic = GenericStructIdentities_.find(FullName.substr(0, Dot));
      if (Generic != GenericStructIdentities_.end()) {
        const std::string Bare = TypeIdentity::bareName(Generic->first);
        std::string Params;
        for (size_t i = 0; i < Generic->second.size(); ++i)
          Params += (i ? ", " : "") + Generic->second[i];
        TypeError(Node.getNameLoc(), ErrCode::MissingTypeArguments,
                  "`" + Bare + "` is generic, so its method `" + MethodPart +
                      "` must declare the type parameters too.",
                  "Declare it as `fn<" + Params + "> " + Bare + "." +
                      MethodPart + "(...)`, with the same parameters as `struct " +
                      Bare + "<" + Params + ">`.")
            // The hint above already IS the fix, so the compiler prints it
            // as the `Fix:` (issue #267: given this exact hint, a model
            // still answered `-> int` and `fn<Box<T>>`): insert the
            // parameters right after the declaration's own `fn` keyword, which
            // is where Node.getLoc() points (the builder checks the text).
            .withInsertAfterTokenFixIt(Node.getLoc(), "fn", "<" + Params + ">")
            .withFixReason(
                "'" + Bare + "' is generic, so each of its methods declares "
                "the same type parameters as 'struct " + Bare + "<" + Params +
                    ">' -- this adds them.")
            .raise();
        return;
      }
    }
  }

  // `main` is always compiled as the real C-ABI entry point with a fixed
  // (argc: i32, argv: ptr) LLVM signature (see CodegenFunc.cpp's argv/argc
  // plumbing) -- there is no language syntax to declare argc/argv as Turf
  // params, and Codegen's alloca loop for "main" never looks at Params at
  // all. A declared `fn main(x: int): int` used to parse and typecheck
  // fine, then silently drop `x` (never alloca'd, never in NamedValues),
  // turning any reference to it in main's body into a confusing "undefined
  // variable" codegen error. Reject the declaration itself, up front, with
  // a diagnostic that names the actual constraint.
  if (sem::functionName(Node) == "main" && !sem::params(Node).empty()) {
    SemanticError(Node.getLoc(),
                   "I cannot give `main` parameters, because it is the program's "
                   "entry point.",
                   "Remove the parameters from `main`.")
        .raise();
    return;
  }

  // Every parameter type and the return type are checked and resolved
  // (resolveWritten()): each names a real primitive or a struct/enum
  // registered in Pass 1, and each of this function's own TypeParams is an
  // open TurfGenericParamType -- the syntax cannot tell `T` from a struct
  // named `T`. Recorded in the SemanticModel BEFORE the TypeChecker or
  // Codegen look at the signature: Codegen erases TurfGenericParamType to
  // void* (getLLVMType()), and a `T` left a name built a bogus empty opaque
  // LLVM struct named "T" (`fn<T> identity(x: T): T` crashed the backend).
  // The implicit `self` parameter of a struct method is checked too
  // (ParseFuncDef builds it as `StructName*`), so a misspelled struct name
  // in a method declaration (`fn Usre.grow()`) is caught here -- lazily, so
  // a method may be declared before its struct. A diagnostic about a type
  // in the signature points at that type.
  const auto TypeParams = Node.getTypeOnlyParams();
  CurrentSizeParams_ = Node.SizeParams;

  // F-S3b: what is validated and recorded is resolved from the signature's
  // syntax, with what Pass 1b resolved taken as resolved; a monomorphized
  // clone's signature is the Monomorphizer's, already resolved, and only
  // checked. The declaration keeps its syntax.
  const SourceLocation &FnNameAt = Node.getNameLoc().Line > 0 ? Node.getNameLoc() : Node.getLoc();
  if (const auto *CloneSig = cloneSignature(Node)) {
    for (const auto &Param : *CloneSig)
      checkResolvedType(Param.Type, Param.TypeLoc.Line > 0 ? Param.TypeLoc : FnNameAt,
                        TypeParams, /*AllowBareGeneric=*/Param.Name == "self");
    checkResolvedType(sem::returnTypePtr(Node),
                      Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : FnNameAt, TypeParams);
  } else {
    std::vector<ParamDecl> Params;
    for (const auto &Param : Node.getWrittenParams())
      Params.push_back({resolveWritten(Param.Type.get(),
                                       Param.TypeLoc.Line > 0 ? Param.TypeLoc : FnNameAt,
                                       TypeParams, /*AllowBareGeneric=*/Param.Name == "self",
                                       &Pass1bResolved_),
                        Param.Name, Param.Loc, Param.TypeLoc});
    TurfTypePtr Ret = resolveWritten(Node.getWrittenReturnTypePtr().get(),
                                     Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : FnNameAt,
                                     TypeParams, false, &Pass1bResolved_);
    sem::setResolvedSignature(Node, std::move(Params), std::move(Ret));
    sem::setErrorSet(Node, resolveErrorSet(Node, currentModuleName(), /*Report=*/true));
  }

  ++FunctionNestingDepth_;

  // Each function body gets its own scope; parameters are visible inside it.
  SymTable_.enterScope();

  if (Node.IsLambda)
    sem::lambdaParams(Node).clear();
  for (const auto &Param : sem::params(Node)) {
    try {
      // ParamDecl::Loc is now populated with the parameter name's real
      // source location (see its doc comment in AST.h) -- previously
      // hardcoded {0,0} here, which made a duplicate-parameter error's
      // "declared here" note always say "line 0, column 0" for the FIRST
      // occurrence, regardless of where it actually was.
      ResolverSourceLocation ParamLoc{Param.Loc.Line, Param.Loc.Col};
      auto Sym = SymTable_.declareVariable(Param.Name, Param.Type, ParamLoc,
                                           /*IsImmutable=*/false, /*IsParameter=*/true);
      if (Node.IsLambda)
        sem::lambdaParams(Node).push_back(Sym);
      if (Sym && Param.TypeLoc.EndCol > Param.TypeLoc.Col &&
          Param.TypeLoc.EndLine == Param.TypeLoc.Line) {
        Sym->TypeLoc = {Param.TypeLoc.Line, Param.TypeLoc.Col};
        Sym->TypeEndCol = Param.TypeLoc.EndCol;
      }
    } catch (const std::runtime_error &) {
      auto Prev = SymTable_.lookupVariable(Param.Name);
      // Point the error itself at the DUPLICATE parameter's own occurrence
      // rather than the function's declaration -- was Node.getLoc() (the
      // 'fn' keyword), which put the caret nowhere near either 'x' in
      // `fn add(x: int, x: int)`.
      SourceLocation ErrLoc = Param.Loc;
      if (Prev) {
        SourceLocation PrevLoc{Prev->DeclLoc.Line, Prev->DeclLoc.Col};
        DuplicateDeclarationError(ErrLoc, Param.Name, PrevLoc)
            .withHint("Rename one of the two parameters: each parameter of a "
                      "function needs a name of its own.")
            .raise();
      } else {
        SyntaxError(ErrLoc, ErrCode::DuplicateDeclaration, "I found `" + Param.Name + "` declared twice.").raise();
      }
    }
  }

  // A size parameter reads as an immutable `int` in the template's body
  // (`for i in 0..N`); each instantiation replaces the read with its value.
  for (const auto &SP : Node.SizeParams) {
    if (SymTable_.lookupVariable(SP))
      continue; // a parameter of the same name: reported as E150 below
    auto SizeSym = SymTable_.declareVariable(
        SP, TurfInt(), ResolverSourceLocation{Node.getLoc().Line, Node.getLoc().Col},
        /*IsImmutable=*/true, /*IsParameter=*/false);
    if (SizeSym)
      SizeSym->IsSizeParam = true;
  }

  auto Sym = std::make_shared<ResolverFunctionSymbol>(
      buildFunctionSymbol(Node, currentModuleName()));
  sem::setResolvedDef(Node, Sym);

  registerFunctionSignature(Node, currentModuleName());

  // Transitive "mutates self": remember every instance method and whether it
  // mutates directly, and (in visitMethodCall) every `self.m()` it makes. See
  // ResolverSymbolTable::mutatesSelfTransitively().
  const bool IsInstanceMethod =
      !sem::params(Node).empty() && sem::params(Node)[0].Name == "self" &&
      sem::functionName(Node).find('.') != std::string::npos;
  if (IsInstanceMethod)
    SymTable_.noteInstanceMethod(&Node, currentModuleName(), Sym->MutatesSelf);
  const FuncDefExprAST *SavedFuncDef = CurrentFuncDef_;
  CurrentFuncDef_ = IsInstanceMethod ? &Node : nullptr;
  const FuncDefExprAST *SavedEnclosing = EnclosingFuncDef_;
  EnclosingFuncDef_ = &Node;

  // F-1 phase 2 (#368): a lambda's captures are found as its body names them
  // (captureIn()); a monomorphized clone has its template's, complete, and
  // gets its own copies of them, typed by the substitution.
  if (Node.IsLambda) {
    if (InMonomorphizedClone_) {
      for (auto &C : sem::mutCaptures(Node)) {
        C.Inner = std::make_shared<VariableSymbol>(
            C.Name, C.Type, ResolverSourceLocation{Node.getLoc().Line, Node.getLoc().Col},
            /*ScopeDepth=*/1, /*IsImmutable=*/true);
        C.Inner->IsCapture = true;
      }
    } else {
      sem::mutCaptures(Node).clear();
    }
  }

  // See CurrentFuncTypeParams_'s doc comment in Resolver.h.
  CurrentFuncTypeParams_ = TypeParams;
  ReturnPassesFallible_ = false;
  visitChild(Node.getBody());
  CurrentFuncTypeParams_.clear();
  CurrentSizeParams_.clear();
  CurrentFuncDef_ = SavedFuncDef;
  EnclosingFuncDef_ = SavedEnclosing;

  // "Never returns an error" warning (docs/architecture/errors_and_recover.md):
  // a `!T`- declared function is PERMITTED, not obliged, to fail -- so this is
  // a warning, not a hard error. Checked here (once per function, after the
  // body is fully resolved) rather than inside buildFunctionSymbol() itself,
  // which runs multiple times per function (Pass 1 hoisting, then again
  // here) and would otherwise emit this warning 2-3x for the same function.
  // Filters Sym->PossibleErrorTypeNames through isErrorTypeName() since that
  // list is collected unfiltered (see its own doc comment) -- by now (Pass
  // 2, body fully walked) every error type in the program is registered, so
  // this filtering is finally safe to do.
  //
  // Deduped by source location across Resolver instances (see
  // NeverReturnsErrorWarned below): this compiler parses and resolves
  // every function TWICE on two entirely separate AST instances -- once in
  // main.cpp's pre-pass (hoisting/self-reference/codegen), once again in
  // its main pass (a fresh re-parse, used only for linting) -- confirmed
  // live via this exact warning firing twice for one function. Every OTHER
  // existing warning happens to dodge this by living in Codegen (which
  // only runs once), which only runs once per function; this is the first
  // Resolver-level warning, so it's the first to hit it.
  if (sem::returnType(Node) && sem::returnType(Node)->isErrorUnion()) {
    // OVH-012: Sym->ReturnsReboundError (`json::parse`'s `recover as err
    // run { return err; };` shape -- see its own doc comment,
    // ResolverSymbolBase.h) is just as real a "this function can fail" as
    // any name in PossibleErrorTypeNames -- it names no specific error type
    // (there is none to name, `err` is type-erased AnyErrorType), so it
    // can't go through the isErrorTypeName() filter below at all.
    bool ReturnsRealError = Sym->ReturnsReboundError || ReturnPassesFallible_;
    for (const auto &Name : Sym->PossibleErrorTypeNames) {
      if (SymTable_.isErrorTypeName(Name)) {
        ReturnsRealError = true;
        break;
      }
    }
    SourceLocation WarnLoc = Node.getLoc();
    std::string LocKey = WarnLoc.Filename + ":" + std::to_string(WarnLoc.Line) +
                         ":" + std::to_string(WarnLoc.Col);
    if (!ReturnsRealError && NeverReturnsErrorWarned.insert(LocKey).second)
    {
      const auto *EU = dynamic_cast<const TurfErrorUnionType *>(sem::returnType(Node));
      const TurfType *Success = EU ? EU->getSuccessType() : nullptr;
      NeverReturnsErrorWarning(WarnLoc, sem::functionName(Node), Success ? Success->getName() : "T").emit();
    }
  }

  SymTable_.exitScope();
  --FunctionNestingDepth_;
}


// Pass 1 hoists only TOP-LEVEL declarations (hoistTypes(), which never
// enters a function body), so a type declared inside a function body is
// first seen here -- registered now, exactly like a local struct
// (visitStructDecl()). Before, these three visitors were no-ops on the
// premise "Pass 1 already hoisted it", true only at the top level: a local
// `enum E { A, B }` parsed fine and then its own `E::B` failed as "'E'
// isn't a known enum, struct, or module". A top-level declaration reaching
// here is already registered at this same location, which
// registerLocalTypeDecl() recognizes (see there).
void Resolver::visitEnumDecl(EnumDeclExprAST &Node) {
  rejectLocalVisibility(Node, FunctionNestingDepth_);
  registerLocalTypeDecl(Node, Node.getLoc());
  if (Node.hasPayloads())
    registerResolvedPayloads(
        Node, checkPayloads(Node.getName(), Node.Payloads,
                            SymTable_.isEnumDeclaredAt(Node.getName(),
                                                       {Node.getLoc().Line, Node.getLoc().Col}),
                            Node.isPublic(), /*IsError=*/false));
}


void Resolver::visitMachineDecl(MachineDeclExprAST &Node) {
  rejectLocalVisibility(Node, FunctionNestingDepth_);
  registerLocalTypeDecl(Node, Node.getLoc());
}


void Resolver::visitErrorDecl(ErrorDeclExprAST &Node) {
  rejectLocalVisibility(Node, FunctionNestingDepth_);
  registerLocalTypeDecl(Node, Node.getLoc());

  // LEC-004 (FREEZE.md §6.18): a payload field's type is validated like a
  // struct field's -- an unknown name gets the same suggestions and the
  // spelling is resolved to its TypeIdentity -- and is then held to the two
  // rules only an error payload has. An error value doesn't contain another
  // error, so a field can't be an error type or a `!T`; `void` holds nothing.
  // Checked here rather than in the Parser because only the Resolver can tell
  // an error type's NAME from any other type's.
  // F-S3b: the payloads are resolved from their syntax, with what Pass 1b
  // resolved taken as resolved, and registered (registerResolvedPayloads(),
  // below); the declaration keeps its syntax. A second declaration of the
  // name (E034) is checked against the registered one, which it never
  // replaces.
  registerResolvedPayloads(
      Node, checkPayloads(Node.getName(), Node.getVariantInfos(),
                          SymTable_.isErrorTypeDeclaredAt(
                              Node.getName(), {Node.getLoc().Line, Node.getLoc().Col}),
                          Node.isPublic(), /*IsError=*/true));
}


std::vector<ErrorVariantInfo>
Resolver::checkPayloads(const std::string &TypeName,
                        const std::vector<WrittenErrorVariant> &AsWritten, bool Registered,
                        bool IsPublic, bool IsError) {
  std::vector<ErrorVariantInfo> Variants;
  if (Registered) {
    for (const auto &Written : AsWritten) {
      ErrorVariantInfo Info{Written.Name, {}, Written.Loc};
      for (const auto &Field : Written.Fields)
        Info.Fields.push_back(
            {Field.Name,
             resolveWritten(Field.Type.get(), Field.TypeLoc.Line > 0 ? Field.TypeLoc : Field.Loc,
                            {}, false, &Pass1bResolved_),
             Field.Loc, Field.TypeLoc});
      Variants.push_back(std::move(Info));
    }
  } else {
    Variants = resolvedVariantsOf(TypeName, AsWritten);
    for (const auto &Variant : Variants)
      for (const auto &Field : Variant.Fields)
        checkResolvedType(Field.Type, Field.TypeLoc.Line > 0 ? Field.TypeLoc : Field.Loc);
  }
  for (auto &Variant : Variants) {
    const std::string Where =
        TypeIdentity::bareName(TypeName) + "::" + Variant.Name;
    for (auto &Field : Variant.Fields) {
      if (IsPublic)
        checkNoPrivateInPublic(Field.Loc, "payload field", Where + "." + Field.Name,
                               {Field.Type.get()});

      const TurfType *T = Field.Type.get();
      std::string Why;
      if (T->isErrorUnion())
        Why = "a fallible type, `" + T->getName() + "`";
      else if (T->isVoid())
        Why = "`void`";
      else if (const auto *NT = dynamic_cast<const NamedType *>(T);
               NT && SymTable_.isErrorTypeName(NT->getName()))
        Why = "the error type `" + TypeIdentity::bareName(NT->getName()) + "`";
      if (!Why.empty())
        ErrorPayloadError(
            Field.Loc,
            "I cannot give the field `" + Field.Name + "` of `" + Where + "` " + Why + ".",
            T->isVoid()
                ? "Give the field a type that holds a value, such as `string` or `int`, "
                  "or remove it."
            : IsError
                ? "Give the field the information itself, such as a `string`, an `int` "
                  "or a struct: an error value describes what went wrong, and does not "
                  "hold another failure."
                : "Give the field a value, such as a `string`, an `int`, a struct or "
                  "another enum: a failure travels as an error, through `try` or `recover`.")
            .raise();
    }
  }
  return Variants;
}


// ─── Written types: syntax -> TypeIdentity (FDN-003, F-S3b) ─────────────────

namespace {
// The names valid in a type position without being a declared type.
const std::unordered_set<std::string> &knownPrimitiveTypeNames() {
  static const std::unordered_set<std::string> Names = {
      "int", "double", "bool", "string", "void", "null", "ptr", "void*"};
  return Names;
}

bool namesTypeParam(const std::vector<std::string> &TypeParams, const std::string &Name) {
  return std::find(TypeParams.begin(), TypeParams.end(), Name) != TypeParams.end();
}

// The same kind of pointer as @p P (`T*`, `&T`, `&?T`) to @p Pointee.
TurfTypePtr pointerLike(const PointerTypeRepr &P, TurfTypePtr Pointee) {
  switch (P.which()) {
  case PointerTypeRepr::Which::Reference:
    return TypeTable::reference(std::move(Pointee));
  case PointerTypeRepr::Which::NullableReference:
    return TypeTable::nullableReference(std::move(Pointee));
  case PointerTypeRepr::Which::Raw:
    break;
  }
  return TypeTable::pointer(std::move(Pointee));
}

// The same array as @p A (its size, or its size parameter) of @p Element.
TurfTypePtr arrayLike(const ArrayTypeRepr &A, TurfTypePtr Element) {
  if (!A.sizeParam().empty())
    return TypeTable::arrayOfSizeParam(std::move(Element), A.sizeParam());
  return makeArrayType(std::move(Element), A.size());
}
// `Slice<T>` is built in, and gives way to a type of that name in scope.
bool namesBuiltinSlice(const NamedTypeRepr &N) {
  return N.module().empty() && N.name() == "Slice" && N.args().size() == 1;
}
} // namespace

TurfTypePtr Resolver::resolveSilently(const TypeRepr *R, const std::string &Context,
                                      const std::vector<std::string> &Skip,
                                      const std::vector<std::string> &Open,
                                      SilentResolutions *Record,
                                      const SilentResolutions *Already) const {
  if (!R)
    return nullptr;
  auto Again = [&](const TypeReprPtr &X) {
    return resolveSilently(X.get(), Context, Skip, Open, Record, Already);
  };
  switch (R->kind()) {
  case TypeRepr::Kind::Builtin:
    return lowerSyntax(R);
  case TypeRepr::Kind::Param:
    return TypeTable::param(reprAs<ParamTypeRepr>(R)->name());
  case TypeRepr::Kind::Named: {
    const auto *N = reprAs<NamedTypeRepr>(R);
    std::vector<TurfTypePtr> Args;
    for (const auto &A : N->args())
      Args.push_back(Again(A));
    auto Build = [&](const std::string &Name) -> TurfTypePtr {
      if (N->isGeneric())
        return TypeTable::generic(Name, std::move(Args));
      return TypeTable::named(Name);
    };
    if (Already)
      if (auto It = Already->find(R); It != Already->end())
        return Build(It->second);
    if (N->module().empty() && namesTypeParam(Skip, N->name())) {
      if (!N->isGeneric() && namesTypeParam(Open, N->name()))
        return TypeTable::param(N->name());
      return Build(N->name());
    }
    // Spellings that are never a user type, whatever module they appear in.
    static const std::unordered_set<std::string> Primitives = {
        "int", "int32", "double", "bool", "char", "string", "void", "null", "ptr", "void*"};
    if (N->isGeneric() || !Primitives.count(N->name()))
      if (auto Id = tryResolveTypeSpelling(N->module(), N->name(), Context)) {
        if (Record)
          (*Record)[R] = *Id;
        return Build(*Id);
      }
    if (namesBuiltinSlice(*N))
      return makeArrayType(std::move(Args[0]), ArrayType::kStoredView);
    // A spelling that does not resolve here keeps its name; Pass 2 reports
    // it (resolveWritten()), or a later silent resolution resolves it.
    return Build(N->name());
  }
  case TypeRepr::Kind::Pointer: {
    const auto *P = reprAs<PointerTypeRepr>(R);
    return pointerLike(*P, Again(P->pointee()));
  }
  case TypeRepr::Kind::Array: {
    const auto *A = reprAs<ArrayTypeRepr>(R);
    return arrayLike(*A, Again(A->element()));
  }
  case TypeRepr::Kind::Function: {
    const auto *F = reprAs<FunctionTypeRepr>(R);
    std::vector<TurfTypePtr> Params;
    for (const auto &P : F->params())
      Params.push_back(Again(P));
    return TypeTable::function(Again(F->returnType()), std::move(Params));
  }
  case TypeRepr::Kind::ErrorUnion:
    return TypeTable::errorUnion(Again(reprAs<ErrorUnionTypeRepr>(R)->success()));
  }
  return nullptr;
}

std::optional<std::string>
Resolver::resolveSpellingOrReport(const std::string &Qualifier, const std::string &Spelling,
                                  const std::vector<std::string> &Candidates,
                                  SourceLocation Loc) const {
  const std::vector<std::string> Everywhere = SymTable_.identitiesWithBareName(Spelling);
  if (Qualifier.empty() &&
      std::find(CurrentSizeParams_.begin(), CurrentSizeParams_.end(), Spelling) !=
          CurrentSizeParams_.end()) {
    TypeError(Loc, ErrCode::SizeParameter,
              "`" + Spelling + "` is a size parameter, so it can only "
              "be an array's size, as in `T[" + Spelling + "]`.",
              "Declare a type parameter too, as in `fn<T, " + Spelling +
              ": size>`, and use `T` for the element type.")
        .raise();
    return std::nullopt;
  }
  if (!Qualifier.empty()) {
    std::string Id = TypeIdentity::make(Qualifier, Spelling);
    if (SymTable_.hasModule(Qualifier) && SymTable_.isKnownTypeIdentity(Id)) {
      // LEC-008: tryResolveTypeSpelling() leaves a spelling whose module
      // this file did not import UNRESOLVED, silently, so it ends up here.
      if (!requireModuleImported(Qualifier, currentModuleName(), Loc, Spelling))
        return std::nullopt;
      // LEC-002: a qualified spelling of another module's private type.
      if (!SymTable_.isTypeVisibleFrom(Id, currentModuleName())) {
        raisePrivateType(Loc, Id);
        return std::nullopt;
      }
      return Id;
    }
    abandonIfModuleMissing(Qualifier);
    if (Everywhere.empty()) {
      RankedSuggestions Suggestions;
      Suggestions.Local = SuggestionIndex::suggestVisible(Spelling, Candidates);
      UnknownTypeError(Loc, Spelling, Suggestions).raise();
    } else {
      validateModuleQualifier(Qualifier, Spelling, Loc);
    }
    return std::nullopt;
  }
  // A monomorphized clone (resolveMonomorphizedClone()): every spelling its
  // TEMPLATE wrote was resolved when the template itself was resolved; an
  // unresolved bare name here can only be a SUBSTITUTED type argument from
  // the call site's module (e.g. main's `Node` inside `list`'s clone), and
  // re-reading it in the template's module could silently turn it into
  // that module's own, unrelated `Node`. Leave it exactly as it is.
  if (SuppressUnqualifiedVisibilityCheck_ && !Everywhere.empty())
    return std::nullopt;
  auto Visible = SymTable_.unqualifiedTypeCandidates(currentModuleName(), Spelling);
  if (Visible.size() == 1)
    return Visible.front();
  if (Visible.size() > 1) {
    AmbiguousTypeReferenceError(Loc, Spelling, Visible).raise();
    return std::nullopt;
  }
  if (Everywhere.empty()) {
    RankedSuggestions Suggestions;
    Suggestions.Local = SuggestionIndex::suggestVisible(Spelling, Candidates);
    UnknownTypeError(Loc, Spelling, Suggestions).raise();
    return std::nullopt;
  }
  UnqualifiedTypeNotVisibleError(Loc, Spelling, TypeIdentity::owningModule(Everywhere.front()))
      .raise();
  return std::nullopt;
}

// See GenericStructIdentities_'s doc comment (Resolver.h). `self` is the
// one legitimate bare spelling (AllowBareGeneric): ParseFuncDef() builds it
// from the receiver name alone, and the monomorphizer gives every clone the
// instantiation.
void Resolver::rejectBareGeneric(const std::string &Id, SourceLocation Loc,
                                 bool AllowBareGeneric) const {
  if (AllowBareGeneric || !GenericStructIdentities_.count(Id))
    return;
  const std::string Bare = TypeIdentity::bareName(Id);
  TypeError(Loc, ErrCode::MissingTypeArguments,
            "`" + Bare + "` is generic, so I need type arguments here.",
            "Write the instantiation you mean, as in `" + Bare + "<int>`.")
      .raise();
}

// The arguments must match the declaration's parameters one for one: a
// struct with none, or an enum, has no template for the monomorphizer to
// instantiate, and an extra argument would be silently dropped.
bool Resolver::checkTypeArgumentCount(const std::string &BaseId, size_t Given,
                                      SourceLocation Loc) const {
  auto Generic = GenericStructIdentities_.find(BaseId);
  size_t Expected = Generic == GenericStructIdentities_.end() ? 0 : Generic->second.size();
  if (Given == Expected)
    return true;
  const std::string Bare = TypeIdentity::bareName(BaseId);
  std::string Message, Hint;
  if (Expected == 0) {
    Message = "`" + Bare + "` is not generic, so it takes no type arguments.";
    Hint = "Write it as plain `" + Bare + "`.";
  } else {
    std::string Params;
    for (size_t I = 0; I < Expected; ++I)
      Params += (I ? ", " : "") + Generic->second[I];
    Message = "`" + Bare + "` takes " + std::to_string(Expected) + " type argument" +
              (Expected == 1 ? "" : "s") + " (" + Params + "), but I found " +
              std::to_string(Given) + ".";
    Hint = "Give one type for each of `" + Bare + "<" + Params + ">`.";
  }
  TypeError(Loc, ErrCode::WrongTypeArgumentCount, Message, Hint).raise();
  return false;
}

/**
 * @brief The type the syntax @p R names, every type name in it checked and
 *        resolved to its TypeIdentity.
 *
 * Before this check existed, an unknown/misspelled struct name in a function
 * parameter or return type compiled with ZERO diagnostics anywhere in the
 * compiler -- `fn f(x: NoSuchStruct): void {}` produced a bogus empty opaque
 * LLVM struct type for "NoSuchStruct". Every type-reference position gets
 * the same validation and the same Damerau-Levenshtein "did you mean?"
 * suggestions.
 *
 * Checked, with a diagnostic for each way a name can fail: the type after
 * one level of pointer (`Node*` checks `Node`, as `self` is spelled) and any
 * number of array dimensions (`User[5]` checks `User`); inside a function
 * type, each parameter and the return type; a generic type's base (`List`
 * in `List<int>`), its argument count, and each argument. Every other
 * position (a second pointer level, an error union's success type) is
 * resolved silently, so no spelling stays unresolved just because its
 * position is not checked.
 *
 * A name in @p Already (Pass 1b's resolution of a declaration's types) is
 * resolved already and only held to what a resolved name is (a generic
 * struct needs its arguments). A name in @p TypeParams, unqualified, is the
 * enclosing `fn<...>`/`struct<...>`'s own parameter: an open
 * TurfGenericParamType. Type-level validation beyond "does this name exist"
 * remains the TypeChecker's.
 *
 * F-S3b: the result is a new semantic type; the syntax is never touched, and
 * the caller records the result (the SemanticModel for a type written at a
 * node, the registries for a declaration's).
 */
TurfTypePtr Resolver::resolveWritten(const TypeRepr *R, SourceLocation Loc,
                                     const std::vector<std::string> &TypeParams,
                                     bool AllowBareGeneric,
                                     const SilentResolutions *Already) const {
  if (!R)
    return nullptr;

  const TypeRepr *Base = R;
  const PointerTypeRepr *Pointer = reprAs<PointerTypeRepr>(R);
  if (Pointer)
    Base = Pointer->pointee().get();
  std::vector<const ArrayTypeRepr *> Arrays; // outermost first
  while (const auto *A = reprAs<ArrayTypeRepr>(Base)) {
    Arrays.push_back(A);
    Base = A->element().get();
  }
  auto Rewrap = [&](TurfTypePtr Checked) {
    for (auto It = Arrays.rbegin(); It != Arrays.rend(); ++It)
      Checked = arrayLike(**It, std::move(Checked));
    return Pointer ? pointerLike(*Pointer, std::move(Checked)) : Checked;
  };
  auto Silent = [&](const TypeRepr *X) {
    return resolveSilently(X, currentModuleName(), TypeParams, TypeParams, nullptr, Already);
  };
  auto ResolvedBefore = [&](const TypeRepr *X) -> std::optional<std::string> {
    if (Already)
      if (auto It = Already->find(X); It != Already->end())
        return It->second;
    return std::nullopt;
  };

  // Inside a function type (`fn(NoSuchStruct): int`) -- without this, a
  // misspelled type buried in a `fn(...): ...` annotation compiled with zero
  // diagnostics and surfaced later as a misattributed Codegen issue.
  if (const auto *F = reprAs<FunctionTypeRepr>(Base)) {
    std::vector<TurfTypePtr> Params;
    for (const auto &P : F->params())
      Params.push_back(resolveWritten(P.get(), Loc, TypeParams, false, Already));
    TurfTypePtr Ret = resolveWritten(F->returnType().get(), Loc, TypeParams, false, Already);
    return Rewrap(TypeTable::function(std::move(Ret), std::move(Params)));
  }

  const auto *N = reprAs<NamedTypeRepr>(Base);
  if (!N)
    return Rewrap(Silent(Base));
  const bool OwnTypeParam = N->module().empty() && namesTypeParam(TypeParams, N->name());

  // A generic type: its base (`NonExistentGeneric<int>` was a type mismatch
  // before, never "unknown type"), its argument count, and each argument
  // (`List<NoSuchType>` slipped through validation and surfaced as a
  // misattributed overload error).
  // `Slice` is built in: a wrong number of arguments is that, not an unknown
  // name.
  if (N->name() == "Slice" && N->module().empty() && !OwnTypeParam && !ResolvedBefore(N) &&
      N->args().size() != 1 && SymTable_.identitiesWithBareName("Slice").empty()) {
    const size_t Given = N->args().size();
    TypeError(Loc, Given ? ErrCode::WrongTypeArgumentCount : ErrCode::MissingTypeArguments,
              Given ? "`Slice` takes 1 type argument (T), but I found " +
                          std::to_string(Given) + "."
                    : "`Slice` is generic, so I need type arguments here.",
              "Write its element type, as in `Slice<int>`.")
        .raise();
    return Rewrap(Silent(N));
  }
  if (N->isGeneric()) {
    std::optional<std::string> Id = ResolvedBefore(N);
    if (!Id && !OwnTypeParam && namesBuiltinSlice(*N) &&
        !tryResolveTypeSpelling("", N->name(), currentModuleName()))
      return Rewrap(makeArrayType(resolveWritten(N->args()[0].get(), Loc, TypeParams, false, Already),
                                  ArrayType::kStoredView));
    if (!Id && !OwnTypeParam) {
      // Candidates are exactly what can be a generic base: a struct or enum.
      std::vector<std::string> Candidates;
      for (const auto &S : SymTable_.getAllStructNames())
        Candidates.push_back(TypeIdentity::bareName(S));
      for (const auto &E : SymTable_.getAllEnumNames())
        Candidates.push_back(TypeIdentity::bareName(E));
      Id = resolveSpellingOrReport(N->module(), N->name(), Candidates, Loc);
    }
    const std::string BaseName = Id ? *Id : N->name();
    std::vector<TurfTypePtr> Args;
    if (!OwnTypeParam && Id && !checkTypeArgumentCount(*Id, N->args().size(), Loc)) {
      for (const auto &A : N->args())
        Args.push_back(Silent(A.get()));
      return Rewrap(TypeTable::generic(BaseName, std::move(Args)));
    }
    for (const auto &A : N->args())
      Args.push_back(resolveWritten(A.get(), Loc, TypeParams, false, Already));
    return Rewrap(TypeTable::generic(BaseName, std::move(Args)));
  }

  // A plain name. Visibility (FDN-003 wording of the pre-existing rule): a
  // bare spelling means the current file's/module's own type of that name,
  // or one it on-demand-imported (`import Module::Type;` /
  // `Module::[Type,...]` / `Module::[*]`). A plain `import Module;` alone
  // grants qualified access (`Module::Type`) but not bare access, exactly
  // mirroring bare function-call visibility.
  if (OwnTypeParam)
    return Rewrap(TypeTable::param(N->name()));
  if (knownPrimitiveTypeNames().count(N->name()))
    return Rewrap(TypeTable::named(N->name()));
  if (auto Id = ResolvedBefore(N)) {
    rejectBareGeneric(*Id, Loc, AllowBareGeneric);
    return Rewrap(TypeTable::named(*Id));
  }
  // Candidates cover every name accepted here, not just struct names -- a
  // primitive typo ("itn") gets a suggestion too -- and the enclosing
  // declaration's own type parameters.
  std::vector<std::string> Candidates;
  for (const auto &S : SymTable_.getAllStructNames())
    Candidates.push_back(TypeIdentity::bareName(S));
  for (const auto &E : SymTable_.getAllEnumNames())
    Candidates.push_back(TypeIdentity::bareName(E));
  for (const auto &E : SymTable_.getAllErrorTypeNames())
    Candidates.push_back(TypeIdentity::bareName(E));
  Candidates.insert(Candidates.end(), knownPrimitiveTypeNames().begin(),
                    knownPrimitiveTypeNames().end());
  Candidates.insert(Candidates.end(), TypeParams.begin(), TypeParams.end());
  if (auto Id = resolveSpellingOrReport(N->module(), N->name(), Candidates, Loc)) {
    rejectBareGeneric(*Id, Loc, AllowBareGeneric);
    return Rewrap(TypeTable::named(*Id));
  }
  return Rewrap(TypeTable::named(N->name()));
}

// A resolved type (a monomorphized clone's, or a duplicate declaration's
// registered one) is held to what resolveWritten() holds a resolved name to,
// in the same positions.
void Resolver::checkResolvedType(const TurfTypePtr &Ty, SourceLocation Loc,
                                 const std::vector<std::string> &TypeParams,
                                 bool AllowBareGeneric) const {
  const TurfType *Base = Ty.get();
  if (const auto *PT = dynamic_cast<const TurfPointerType *>(Base))
    Base = PT->getPointee().get();
  while (const auto *AT = dynamic_cast<const ArrayType *>(Base))
    Base = AT->getElementType();
  if (!Base)
    return;
  if (const auto *FT = dynamic_cast<const FuncType *>(Base)) {
    for (const auto &P : FT->getParamTypes())
      checkResolvedType(P, Loc, TypeParams);
    checkResolvedType(FT->getReturnType(), Loc, TypeParams);
    return;
  }
  if (const auto *GT = dynamic_cast<const GenericType *>(Base)) {
    if (!namesTypeParam(TypeParams, GT->getBaseName()) &&
        !checkTypeArgumentCount(GT->getBaseName(), GT->getTypeArgs().size(), Loc))
      return;
    for (const auto &A : GT->getTypeArgs())
      checkResolvedType(A, Loc, TypeParams);
    return;
  }
  if (const auto *NT = dynamic_cast<const NamedType *>(Base))
    if (!namesTypeParam(TypeParams, NT->getName()) &&
        !knownPrimitiveTypeNames().count(NT->getName()))
      rejectBareGeneric(NT->getName(), Loc, AllowBareGeneric);
}


// See the doc comment on the declaration in Resolver.h.
std::vector<std::string> Resolver::unknownQualifierSuggestionCandidates() const {
  std::vector<std::string> Candidates = SymTable_.getAllEnumNames();
  std::vector<std::string> Structs = SymTable_.getAllStructNames();
  Candidates.insert(Candidates.end(), Structs.begin(), Structs.end());
  std::vector<std::string> Errors = SymTable_.getAllErrorTypeNames();
  Candidates.insert(Candidates.end(), Errors.begin(), Errors.end());
  std::vector<std::string> Modules = SymTable_.getAllModuleNames();
  Candidates.insert(Candidates.end(), Modules.begin(), Modules.end());
  return Candidates;
}


// See the doc comment on the declaration in Resolver.h.
bool Resolver::validateModuleQualifier(const std::string &Qualifier,
                                       const std::string &TypeName,
                                       SourceLocation Loc) const {
  if (Qualifier.empty())
    return true;

  if (!SymTable_.hasModule(Qualifier)) {
    abandonIfModuleMissing(Qualifier);
    // Unlike the general `Left::Right` fallback (unknownQualifierSuggestion
    // Candidates(), Resolver.h), Qualifier here is syntactically ALWAYS a
    // module position (`Module::TypeName`) -- modules are never nested and
    // a struct/enum/error-type can never legally appear here (see
    // ResolverCall.cpp's "modules aren't nested inside each other" check),
    // so the only name-kind worth suggesting is another module. This used
    // to search enum names instead, which could never actually match what
    // was being typed here.
    RankedSuggestions Suggestions;
    auto ModuleSugg = SuggestionIndex::suggestVisible(Qualifier, SymTable_.getAllModuleNames());
    for (const auto &S : ModuleSugg)
      Suggestions.Local.push_back(S + "::" + TypeName);
    UnknownScopeQualifierError(Loc, Qualifier, Suggestions).raise();
    return false;
  }
  // LEC-008: after the existence check (a typo is a different error), before
  // anything else about the type is looked at.
  // `TypeName` may already be an identity (`m::T`); the hint wants just `T`.
  if (!requireModuleImported(Qualifier, currentModuleName(), Loc,
                             TypeIdentity::bareName(TypeName)))
    return false;

  // FDN-003: @p TypeName may be a spelling (`List` in `list::List`) or an
  // identity the caller already resolved (`list::List`); either way the
  // question is "is Qualifier::<bare name> a registered type".
  const std::string Bare = TypeIdentity::bareName(TypeName);
  if (!SymTable_.isKnownTypeIdentity(TypeIdentity::make(Qualifier, Bare))) {
    RankedSuggestions Suggestions;
    for (const auto &Id : SymTable_.identitiesWithBareName(Bare)) {
      const std::string Owner = TypeIdentity::owningModule(Id);
      if (!Owner.empty())
        Suggestions.Module[Owner].push_back(Bare);
    }
    UnknownModuleSymbolError(Loc, Qualifier, Bare, Suggestions).raise();
    return false;
  }

  // LEC-002: the qualifier is right and the type exists -- but it may still
  // be another module's private type.
  const std::string Id = TypeIdentity::make(Qualifier, Bare);
  if (!SymTable_.isTypeVisibleFrom(Id, currentModuleName())) {
    raisePrivateType(Loc, Id);
    return false;
  }

  return true;
}


void Resolver::visitStructDecl(StructDeclExprAST &Node) {
  rejectLocalVisibility(Node, FunctionNestingDepth_);
  // A local struct is registered here, in Pass 2, after the top-level
  // generic structs are known (GenericStructIdentities_) and outside the
  // monomorphizer's registry of templates, so a local generic was neither
  // instantiable (`Box<int>` was E148, "not generic") nor rejected when
  // written bare (`mut b: Box` reached Codegen as an unsized template: an
  // internal compiler error). A local type has no methods, so a type
  // parameter would have nothing to be used by.
  if (FunctionNestingDepth_ > 0 && !Node.getTypeParams().empty()) {
    const std::string Bare = TypeIdentity::bareName(Node.getName());
    TypeError(Node.getNameLoc().Line > 0 ? Node.getNameLoc() : Node.getLoc(),
              ErrCode::LocalGenericStruct,
              "I cannot give `" + Bare + "` type parameters, because it is declared inside a function.",
              "Move `struct " + Bare + "<...>` to the top level of the file, or "
              "remove its type parameters and give its fields concrete types.")
        .raise();
  }
  if (FunctionNestingDepth_ > 0)
    for (const auto &F : Node.getFields())
      if (F.Vis.IsPublic)
        MisplacedVisibilityError(F.Vis.Loc,
                                 MisplacedVisibilityError::Where::InsideFunction)
            .raise();
  // LEC-002 stage 5: a `pub` field may not have a type this module keeps
  // private (checkNoPrivateInPublic() explains the scope).
  for (const auto &F : resolvedFieldsOf(Node))
    if (F.Vis.IsPublic)
      checkNoPrivateInPublic(F.NameLoc, "field",
                             TypeIdentity::bareName(Node.getName()) + "." + F.Name,
                             {F.Type.get()});
  // Pass 1 (hoistTopLevel) already registered this struct's name -- but ONLY
  // for a struct declared at the TOP LEVEL of a file or an imported module's
  // body. hoistTopLevel() never recurses into a FUNCTION BODY looking for
  // nested declarations, so a struct declared LOCALLY inside a function
  // (`fn f() { struct Point {...}; mut p: Point = ...; }` -- a supported,
  // already-tested pattern, see tests/06_structs/02_struct_local.tr) is
  // never hoisted at all. Pass 2 visits statements in textual order, so by
  // the time THIS node is visited, it's still safe to register it here for
  // the first time -- any later statement in the same or a nested scope
  // that references the name will see it correctly.
  //
  // A registration that finds the name taken is a real duplicate only if
  // it came from a DIFFERENT declaration. The same node is legitimately
  // seen twice -- a top-level struct already hoisted by Pass 1, a local
  // struct inside a generic function whose body is cloned per
  // instantiation -- and both report the declaration's own location. This
  // used to be `if (!isKnownStruct(name)) register`, which also silently
  // skipped a genuinely SECOND declaration: two functions each declaring a
  // local `struct P` (or a local `P` shadowing a top-level one) shared ONE
  // registration and one layout, and whichever the Parser saw last won --
  // the other function's `p.x` failed as "Struct 'P' has no field named
  // 'x'", or read the wrong offset. A type's identity is (module, name)
  // (FREEZE.md §6.11), with no function-level scope, so this is E034.
  {
    SourceLocation Loc = Node.getLoc();
    if (auto Prev = SymTable_.registerStruct(Node.getName(), {Loc.Line, Loc.Col},
                                             currentModuleName())) {
      if (Prev->Line != Loc.Line || Prev->Col != Loc.Col) {
        DuplicateTypeNameError(Node.getNameLoc().Line > 0 ? Node.getNameLoc() : Loc,
                               Node.getName(), "struct",
                               {Prev->Line, Prev->Col})
            .raise();
        return;
      }
    }
  }

  // A generic struct's field types with each of its own type parameters as
  // an open TurfGenericParamType ("T" in `val: T`): the syntax cannot tell
  // `T` is a parameter. They are registered, as the struct's TurfStructType,
  // and that is the one copy every later pass reads (resolvedFieldsOf());
  // the declaration keeps its syntax (F-S3b). Registering them here also
  // keeps a parameter apart from a real struct of the same name: `struct T
  // { x: int }` beside `List<T>` is never mistaken for the list's element
  // type. What Pass 1b resolved is taken as resolved (Pass1bResolved_).
  const auto &TypeParams = Node.getTypeParams();
  const bool Registered =
      SymTable_.isStructDeclaredAt(Node.getName(), {Node.getLoc().Line, Node.getLoc().Col});
  if (!Registered || SuppressUnqualifiedVisibilityCheck_) {
    // A monomorphized instantiation's fields are the Monomorphizer's,
    // already resolved; a second declaration of the name (E034) is checked
    // against the registered one, which it never replaces. Either way only
    // checked.
    for (const auto &Field : resolvedFieldsOf(Node))
      checkResolvedType(Field.Type, Field.TypeLoc.Line > 0 ? Field.TypeLoc : Node.getLoc(),
                        TypeParams);
    return;
  }
  std::vector<StructField> Fields;
  for (const auto &Field : Node.getFields())
    Fields.push_back(Field.withType(
        resolveWritten(Field.Type.get(), Field.TypeLoc.Line > 0 ? Field.TypeLoc : Node.getLoc(),
                       TypeParams, false, &Pass1bResolved_)));
  registerResolvedFields(Node, std::move(Fields));
  // Pass 1's layout check sees only top-level structs: a local one that holds
  // itself by value is E069 here, before anything walks its fields.
  if (FunctionNestingDepth_ > 0)
    checkStructLayoutAcyclicityForClone(&Node);
}


void Resolver::visitArrayDecl(ArrayDeclExprAST &Node) {
  // FDN-003: `mut a: Node[4];`'s element type is a spelling too, checked
  // and resolved like a plain variable's declared type (visitVarDecl), so an
  // unknown element type is E042 here rather than a codegen failure later.
  resolveTypeAt(Node, sem::TypeSlot::Own, Node.getElementTypePtr(),
                Node.TypeLoc.Line > 0 ? Node.TypeLoc : Node.getLoc());

  // Resolve the initializer list expressions.
  for (const auto &Init : Node.getInitList())
    visitChild(Init.get());
  if (Node.getInitExpr())
    visitChild(Node.getInitExpr().get());

  // Register the array variable in the current scope.
  // Capture the returned symbol and attach it to the AST node (Issue #5).
  try {
    ResolverSourceLocation Loc{Node.getLoc().Line, Node.getLoc().Col};
    sem::setResolvedSymbol(Node, SymTable_.declareVariable(Node.getName(), makeArrayType(sem::elementType(Node), Node.getSize()), Loc, Node.isImmutable()));
  } catch (const std::runtime_error &) {
    auto Prev = SymTable_.lookupVariable(Node.getName());
    if (Prev) {
      SourceLocation PrevLoc{Prev->DeclLoc.Line, Prev->DeclLoc.Col};
      DuplicateDeclarationError(Node.getLoc(), Node.getName(), PrevLoc).raise();
    } else {
      SyntaxError(Node.getLoc(), ErrCode::DuplicateDeclaration, "I found `" + Node.getName() + "` declared twice.").raise();
    }
  }
}


void Resolver::visitArrayLiteral(ArrayLiteralExprAST &Node) {
  for (const auto &Elem : Node.getElements()) {
    visitChild(Elem.get());
  }
}

void Resolver::visitArrayAccess(ArrayAccessExprAST &Node) {
  visitChild(Node.getBase());
  visitChild(Node.getIndex());

  // LANG-001: gather BOTH `operator[]` and `operator[]=` candidates
  // unconditionally, here, regardless of whether this particular access
  // turns out to be a read or an assignment target -- the Resolver has no
  // type information yet (that's the TypeChecker's job) and, symmetrically,
  // no syntactic way to know if this node sits on the LHS of '=' until
  // TypeChecker::visitAssignment() looks at it. Mirrors visitBinary()'s own
  // "gather everything visible by name, let TypeChecker's exact-match
  // narrow it" split. A plain array/pointer/string base simply never
  // matches anything here (no `operator[]` is ever declared with a
  // primitive self type -- see validateOperatorDecl()'s all-primitive/
  // orphan checks), so these stay empty and TypeChecker's existing builtin
  // indexing path is completely unaffected.
  sem::mutIndexGetCandidates(Node).clear();
  sem::mutIndexSetCandidates(Node).clear();
  for (const auto *S : SymTable_.lookupCurrentFileFunctions(OperatorIndexGetName()))
    sem::mutIndexGetCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*S));
  for (const auto &M : SymTable_.findInModules(OperatorIndexGetName()))
    sem::mutIndexGetCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*M.Symbol));
  for (const auto *S : SymTable_.lookupCurrentFileFunctions(OperatorIndexSetName()))
    sem::mutIndexSetCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*S));
  for (const auto &M : SymTable_.findInModules(OperatorIndexSetName()))
    sem::mutIndexSetCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*M.Symbol));
}


// A slice has no `operator[]` form to gather candidates for: it only applies
// to built-in arrays (the TypeChecker reports anything else, E142).
void Resolver::visitSlice(SliceExprAST &Node) {
  visitChild(Node.getBase());
  visitChild(Node.getStart());
  visitChild(Node.getEnd());
}


void Resolver::visitModuleImport(ModuleImportExprAST &Node) {
  ModuleStack_.push_back(Node.getModuleName());
  visitChild(Node.getBody());
  ModuleStack_.pop_back();
}


// ExternFuncDeclExprAST: for a FILE-LEVEL extern, hoistTopLevel already
// registered the symbol in Pass 1, so the only work left here is validating
// that the parameter and return type names are real -- see
// resolveWritten()'s doc comment. This used to be a complete no-op,
// meaning an extern fn parameter or return type referencing an unknown
// struct name was never checked anywhere in the compiler; ordinary `fn`
// definitions had the same gap until visitFuncDef() was updated alongside
// this.
//
// A FUNCTION-LOCAL extern (LANG-004 item 3, `extern fn` now legal inside a
// function body -- see ParseBlock()'s TOK_EXTERN branch) is a genuinely
// different case: hoistTopLevel() never enters a function body (see its own
// doc comment; that's the whole reason Pass 1/Pass 2 are split), so a
// function-local extern's symbol is NEVER registered before this visit --
// unlike every other declaration this function handles. It must be
// registered here instead, the moment Pass 2's sequential walk reaches it,
// mirroring hoistTopLevel()'s own ExternFuncDeclExprAST branch verbatim.
// `FunctionNestingDepth_ > 0` (incremented only while visiting a function
// body, see visitFuncDef()) is what distinguishes the two cases -- at depth
// 0 this is the ordinary top-level extern already hoisted, and registering
// it again here would be redundant (registerCurrentFileFunction() dedups by
// arity+param-types so it's harmless, but there's no reason to pay for it).
//
// Known limitation, not fixed here: `CurrentFileFunctions_` is a flat,
// file-wide registry with no block-scoping concept (nothing in this
// compiler's declaration model has one -- a nested `fn` is rejected
// outright, see NestedFunctionError above). A function-local extern
// therefore becomes callable from anywhere later in the file's sequential
// Pass-2 walk, not just from within its own enclosing function -- genuine
// lexical scoping would need a real scoped-function-symbol mechanism, which
// is out of scope for this item (see docs/archive/ARCHITECTURE_OVERHAUL.md
// §8 LANG-004: "Low value, but it is one switch case").
void Resolver::visitExternFuncDecl(ExternFuncDeclExprAST &Node) {
  rejectLocalVisibility(Node, FunctionNestingDepth_);
  checkAnnotations(Node);
  const SourceLocation &ExternNameAt =
      Node.getNameLoc().Line > 0 ? Node.getNameLoc() : Node.getLoc();
  for (size_t I = 0; I < Node.getParams().size(); ++I)
    sem::setResolvedWritten(
        Node, sem::TypeSlot::listed(I),
        resolveWritten(Node.getParams()[I].second.get(),
                       I < Node.ParamTypeLocs.size() ? Node.ParamTypeLocs[I] : ExternNameAt, {},
                       false, &Pass1bResolved_));
  sem::setResolvedWritten(
      Node, sem::TypeSlot::Own,
      resolveWritten(Node.getReturnType().get(),
                     Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : ExternNameAt, {}, false,
                     &Pass1bResolved_));

  // LEC-002 stage 5: a `pub extern fn` is a public signature like any other.
  if (Node.isPublic()) {
    std::vector<TurfTypePtr> Resolved;
    std::vector<const TurfType *> Mentioned;
    for (size_t I = 0; I < Node.getParams().size(); ++I)
      Resolved.push_back(sem::externParamType(Node, I));
    Resolved.push_back(sem::externReturnType(Node));
    for (const auto &T : Resolved)
      Mentioned.push_back(T.get());
    checkNoPrivateInPublic(Node.getNameLoc(), "extern function", Node.getName(), Mentioned);
  }

  if (FunctionNestingDepth_ > 0)
    SymTable_.registerCurrentFileFunction(buildExternSymbol(Node, ""));
}
