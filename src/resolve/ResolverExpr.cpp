/**
 * @file ResolverExpr.cpp
 * @brief Expression resolution: variable lookup, binary/unary/cast/assignment/compare operators.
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
#include "frontend/Parser.h"        // IsPreludeBareModule -- the prelude tier of a function value
#include "sema/Builtins.h"        // LookupBuiltin — for skipping bare intrinsics in visitFuncCall
#include "frontend/ASTChildWalker.h"  // LaterLocalFinder (E043)
#include "diagnostics/Errors.h"          // ReferenceError, DuplicateDeclarationError
#include "resolve/ResolverSymbolTable.h"
#include "resolve/ResolverInternal.h"
#include "diagnostics/SuggestionIndex.h" // SuggestionIndex::suggestVisible
#include "sema/Types.h"           // RankedSuggestions

#include <memory>
#include <set>
#include <optional>
#include <unordered_set>


// Walk Variable (VarExpr) nodes: look up; emit ReferenceError on miss.
namespace {
// Is there a local `mut`/`immut`/array declaration of `Name` in a function body
// that sits AFTER `Use`? Run only once a name has already FAILED to resolve, so
// it costs nothing for a program that compiles and cannot change one: it only
// picks which of two diagnostics describes a mistake that is an error anyway.
class LaterLocalFinder : public ASTChildWalker {
  const std::string &Name;
  const SourceLocation &Use;
  bool Found = false;

  bool after(const SourceLocation &L) const {
    return L.Line > Use.Line || (L.Line == Use.Line && L.Col > Use.Col);
  }

public:
  LaterLocalFinder(const std::string &Name, const SourceLocation &Use)
      : Name(Name), Use(Use) {}
  bool found() const { return Found; }

  void visitVarDecl(VarDeclExprAST &Node) override {
    if (Node.getName() == Name && after(Node.getLoc()))
      Found = true;
    ASTChildWalker::visitVarDecl(Node);
  }
  void visitArrayDecl(ArrayDeclExprAST &Node) override {
    if (Node.getName() == Name && after(Node.getLoc()))
      Found = true;
    ASTChildWalker::visitArrayDecl(Node);
  }
};
} // namespace

void Resolver::visitSizeOf(SizeOfExprAST &Node) {
  // `sizeof(a)` with a variable `a` is a type expected and a value given
  // (E109). Checked before the type lookup, which would call `a` an unknown
  // type and suggest declaring a struct of that name.
  if (const auto *NT = reprAs<NamedTypeRepr>(Node.getTypeArg().get());
      NT && !NT->isGeneric()) {
    const std::string &Name = NT->name();
    const bool IsTypeParam =
        std::find(CurrentFuncTypeParams_.begin(), CurrentFuncTypeParams_.end(), Name) !=
        CurrentFuncTypeParams_.end();
    if (!IsTypeParam && visibleTypeKind(Name).empty())
      if (auto Var = SymTable_.lookupVariable(Name)) {
        // An inferred variable's type is not known until the TypeChecker runs.
        const std::string VarType =
            Var->Type && !Var->Type->isGuess() ? Var->Type->getName() : "";
        TypeError(Node.getLoc(), ErrCode::ExpectedType,
                  "`sizeof` takes a type, but `" + Name + "` is a variable.",
                  VarType.empty() ? "Write the variable's type, as in `sizeof(int)` or `sizeof(Point)`."
                                  : "Write its type instead, as in `sizeof(" + VarType + ")`.")
            .raise();
        return;
      }
  }
  // FDN-003: `sizeof(Node)` names a type -- resolved silently first, as a
  // cast's destination is (visitCast), and then checked: an unknown name is
  // E042 here, as for a variable's type (unchecked, it reached Codegen as an
  // unsized type, an internal error, turf-fuzz).
  const SourceLocation At = Node.TypeLoc.Line > 0 ? Node.TypeLoc : Node.getLoc();
  if (SuppressUnqualifiedVisibilityCheck_)
    if (TurfTypePtr Recorded = sem::recordedWritten(Node, sem::TypeSlot::Own)) {
      checkResolvedType(Recorded, At, CurrentFuncTypeParams_);
      return;
    }
  SilentResolutions First;
  (void)resolveSilently(Node.getTypeArg().get(), currentModuleName(), CurrentFuncTypeParams_,
                        CurrentFuncTypeParams_, &First);
  sem::setResolvedWritten(
      Node, sem::TypeSlot::Own,
      resolveWritten(Node.getTypeArg().get(), At, CurrentFuncTypeParams_, false, &First));
}

void Resolver::visitVariable(VariableExprAST &Node) {
  resolveWrittenTypeArgs(&Node);
  // A size parameter's read in an instantiation is a constant
  // (Monomorphize): there is no variable to find.
  if (Node.SizeValue)
    return;
  if (IsLambdaName(Node.getName()))
    noteLambdaSite(Node);
  auto Sym = SymTable_.lookupVariable(Node.getName());
  // Checked before the constants and functions below: a local of an
  // enclosing function shadows them there, so that is what the name means.
  if (!Sym)
    Sym = captureOuterLocal(Node.getName());
  if (Sym) {
    // Issue #5: attach the resolved symbol to the AST node so future passes
    // (TypeChecker, Codegen) can read it directly without a second lookup.
    sem::setResolvedSymbol(Node, Sym);
    return;
  }

  // Bare reference to an `export immut` constant -- checked AFTER ordinary
  // scoped variables (a local shadowing an exported name is not an error,
  // same shadowing rule as everywhere else) and BEFORE the ReferenceError
  // fallback. Three sources, mirroring bare function-call resolution
  // exactly: this file's own exported constants (self-reference, always
  // visible, no import needed), a MODULE's own exported constants
  // referenced bare from within that same module's own body (e.g. net.tr's
  // buildSockAddr() using its own AF_INET bare -- the same self-reference
  // rule visitFuncCall already gives functions, via currentModuleName()),
  // then on-demand-imported ones (registerFlatConstantImport, via
  // `import module::CONST;`).
  if (const auto *Const = SymTable_.lookupCurrentFileConstant(Node.getName())) {
    sem::setResolvedConstant(Node, Const);
    return;
  }
  const std::string &SelfModule = currentModuleName();
  if (!SelfModule.empty()) {
    if (const auto *Const = SymTable_.findModuleConstant(SelfModule, Node.getName())) {
      sem::setResolvedConstant(Node, Const);
      return;
    }
  }
  if (const auto *Flat = SymTable_.lookupFlatConstantImport(SelfModule, Node.getName())) {
    if (const auto *Const = SymTable_.findModuleConstant(Flat->SourceModule, Node.getName())) {
      sem::setResolvedConstant(Node, Const);
      return;
    }
  }

  // First-class function reference: a bare name that isn't a variable or
  // constant, but IS a real `fn` -- e.g. `double_it` in `mutable f: fn(int):
  // int = double_it;` or `apply(double_it, 5)`. Same self-file/self-module/
  // on-demand-import visibility rule an ordinary BARE CALL gets (mirrors the
  // three sources above and visitFuncCall's identical VarCallee lookup) --
  // NOT every function visible anywhere in the program. A name used in CALL
  // position never reaches this function at all (see ResolvedFunctionRef's
  // doc comment in AST.h), so this only ever fires for a function used AS A
  // VALUE.
  {
    std::vector<const ResolverFunctionSymbol *> Candidates =
        SymTable_.lookupCurrentFileFunctions(Node.getName());
    if (!SelfModule.empty()) {
      for (const auto &Match : SymTable_.findInModules(Node.getName()))
        if (Match.ModuleName == SelfModule)
          Candidates.push_back(Match.Symbol);
    }
    if (const auto *Flat = SymTable_.lookupFlatFunctionImport(SelfModule, Node.getName())) {
      for (const auto &Match : SymTable_.findInModules(Node.getName()))
        if (Match.ModuleName == Flat->SourceModule)
          Candidates.push_back(Match.Symbol);
    }
    // The prelude tier, as for a bare call (Resolver::visitFuncCall): a name
    // `sqrt(x)` can call with no import is also a value, as the last resort.
    if (Candidates.empty()) {
      for (const auto &Match : SymTable_.findInModules(Node.getName()))
        if (IsPreludeBareModule(Match.ModuleName) && Match.Symbol->IsPublic)
          Candidates.push_back(Match.Symbol);
    }
    if (Candidates.size() == 1) {
      // A `@caller_location` function takes a hidden location argument that
      // its `fn(...)` type does not show, so an indirect call through the
      // value would have nothing to pass for it.
      if (Candidates[0]->HasCallerLocation) {
        TypeError(Node.getLoc(), ErrCode::NotAValue,
                  "I cannot use `" + Node.getName() +
                      "` as a function value, because it is marked `@caller_location` "
                      "and only a direct call can supply the caller's location.",
                  "Write an unmarked function with the same parameters that "
                  "calls `" + Node.getName() + "`, and use that as the value.")
            .raise();
        return;
      }
      // A generic function is a template: the type checker instantiates it
      // from the function type its position expects
      // (TypeChecker::typeGenericFunctionValue()).
      // TDP-2-006: a test is never part of a build, so it has no value (E173).
      if (!Candidates[0]->annotationsNamed(TestAnnotation::Name).empty()) {
        TestFunctionUseError(Node.getLoc(), Candidates[0]->BaseName).raise();
        return;
      }
      sem::setResolvedFunctionRef(Node, std::make_shared<ResolverFunctionSymbol>(*Candidates[0]));
      return;
    }
    if (Candidates.size() > 1) {
      TypeError(Node.getLoc(), ErrCode::AmbiguousCall, "I cannot use `" + Node.getName() +
                                   "` as a function value, because it is overloaded "
                                   "and has no single signature.",
                "Write a function with its own name that calls the overload "
                "you want, and use that as the value.")
          .raise();
      return;
    }
  }

  // Build Damerau-Levenshtein suggestions from every name currently in scope.
  std::vector<std::string> VisibleNames = SymTable_.getAllVisibleNames();
  RankedSuggestions Suggestions;
  Suggestions.Local =
      SuggestionIndex::suggestVisible(Node.getName(), VisibleNames);

  // `y` used on a line ABOVE `mut y: ... = ...;` in the same function is not a
  // missing variable, it is a variable used too early -- and "did you forget to
  // create it?" is exactly the wrong thing to tell someone who did. That is
  // E043. Until #263 this fired only from a Codegen backstop the Resolver
  // always pre-empted, so E043 was documented and never seen.
  if (EnclosingFuncDef_ && EnclosingFuncDef_->getBody() &&
      visibleTypeKind(Node.getName()).empty()) {
    LaterLocalFinder Finder(Node.getName(), Node.getLoc());
    const_cast<ExprAST *>(EnclosingFuncDef_->getBody())->accept(Finder);
    if (Finder.found())
      UseBeforeDeclarationError(Node.getLoc(), Node.getName(), Suggestions)
          .raise();
  }

  ReferenceError(Node.getLoc(), Node.getName(), Suggestions,
                 visibleTypeKind(Node.getName()))
      .raise();
}

void Resolver::noteLambdaSite(VariableExprAST &Ref) {
  if (InMonomorphizedClone_) {
    // Copied from the template's reference, in its capture order.
    for (auto &Read : Ref.CaptureReads)
      visitVariable(*Read);
    return;
  }
  // Each pass resolves the program afresh: the lambda's body, resolved after
  // this, adds the reads again.
  Ref.CaptureReads.clear();
  LambdaSite Site;
  Site.Locals = SymTable_.getLocalVisibleSymbols();
  Site.Ref = &Ref;
  Site.Enclosing = EnclosingFuncDef_;
  LambdaSites_[currentModuleName() + "|" + Ref.getName()] = std::move(Site);
}

std::shared_ptr<VariableSymbol> Resolver::captureOuterLocal(const std::string &Name) {
  if (!EnclosingFuncDef_ || !EnclosingFuncDef_->IsLambda)
    return nullptr;
  return captureIn(const_cast<FuncDefExprAST &>(*EnclosingFuncDef_), Name);
}

std::shared_ptr<VariableSymbol> Resolver::captureIn(FuncDefExprAST &Lambda,
                                                    const std::string &Name) {
  for (const auto &C : sem::captures(Lambda))
    if (C.Name == Name)
      return C.Inner;
  if (InMonomorphizedClone_)
    return nullptr;
  auto It = LambdaSites_.find(currentModuleName() + "|" + sem::functionName(Lambda));
  if (It == LambdaSites_.end())
    return nullptr;
  LambdaSite &Site = It->second;
  std::shared_ptr<VariableSymbol> Outer;
  if (auto L = Site.Locals.find(Name); L != Site.Locals.end())
    Outer = L->second;
  else if (Site.Enclosing && Site.Enclosing->IsLambda)
    Outer = captureIn(const_cast<FuncDefExprAST &>(*Site.Enclosing), Name);
  if (!Outer)
    return nullptr;
  auto Inner = std::make_shared<VariableSymbol>(Name, Outer->Type, Outer->DeclLoc,
                                                /*ScopeDepth=*/1, /*IsImmutable=*/true);
  Inner->IsCapture = true;
  sem::mutCaptures(Lambda).push_back({Name, nullptr, Outer->IsImmutable, Outer, Inner});
  auto Read = std::make_unique<VariableExprAST>(Site.Ref->getLoc(), Name);
  sem::setResolvedSymbol(*Read, Outer);
  Site.Ref->CaptureReads.push_back(std::move(Read));
  return Inner;
}

std::string Resolver::visibleTypeKind(const std::string &Name) const {
  auto Identity = tryResolveTypeSpelling("", Name, currentModuleName());
  if (!Identity)
    return "";
  if (SymTable_.isKnownStruct(*Identity))
    return "struct";
  if (SymTable_.isEnumName(*Identity) || SymTable_.lookupPayloadEnum(*Identity))
    return "enum";
  if (SymTable_.isErrorTypeName(*Identity))
    return "error type";
  return "type";
}


// ─── Structural visitors (recurse into children) ──────────────────────────────

void Resolver::visitBinary(BinaryExprAST &Node) {
  // LEC-004: `err == IOError::NotFound` reads only which variant occurred, so
  // the bare reference may name a variant that has payload fields -- which no
  // other position may (visitScopeAccess()). Marked before the operands are
  // visited, and only for a DIRECT operand: `(f(IOError::NotFound)) == x` is
  // still a bare value.
  if (Node.getOp() == TOK_EQ || Node.getOp() == TOK_NEQ) {
    for (const ExprAST *Operand : {Node.getLHS(), Node.getRHS()})
      if (auto *SA = dynamic_cast<ScopeAccessExprAST *>(const_cast<ExprAST *>(Operand)))
        sem::setTagOperand(*SA, true);
  }
  visitChild(Node.getLHS());
  visitChild(Node.getRHS());

  sem::mutOperatorCandidates(Node).clear();
  if (!isOverloadableBinaryOp(Node.getOp()))
    return; // bitwise/&&/||/** etc never go through operator resolution

  const std::string Key = operatorFunctionName(Node.getOp());

  // Self-module: lets a program declare `operator +(a: Vec2, b: Vec2)` in
  // its own file and use it there via bare `a + b`, mirroring
  // visitFuncCall's identical self-reference allowance for ordinary `fn`s.
  for (const auto *S : SymTable_.lookupCurrentFileFunctions(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*S));

  // Every other module: visible if the module is known/hoisted ANYWHERE in
  // this compile (Option A visibility -- confirmed with the user; see
  // STRING_UFCS_OPERATOR_CHAR_RFC.md §4.5's discussion). Operators have no
  // qualifier syntax (`a + b`, never `strings::+(a, b)`), so the strict
  // per-file on-demand-import gating ordinary bare `fn` calls get doesn't
  // apply here -- this instead matches how qualified `Module::func()` calls
  // already work (validateModuleQualifier() only checks the module exists
  // globally, not per-file).
  for (const auto &M : SymTable_.findInModules(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*M.Symbol));

  // No candidates found is NOT an error here -- e.g. `int + int` legitimately
  // has none and must fall through to the builtin arithmetic path. The
  // TypeChecker decides whether the absence of a candidate is actually an
  // error (no builtin match either).

  // LANG-001: this node's LHS is the REAL operand of a user-written `!x`
  // (see notOperatorCandidates()'s own doc comment, ASTExpr.h) --
  // gather unary `operator!` candidates against it too, same two-source
  // visibility as above. Harmless/empty for an ordinary literal `a != b`
  // (IsDesugaredNot is false there).
  sem::mutNotOperatorCandidates(Node).clear();
  if (Node.IsDesugaredNot) {
    const std::string NotKey = operatorFunctionName('!');
    for (const auto *S : SymTable_.lookupCurrentFileFunctions(NotKey))
      sem::mutNotOperatorCandidates(Node).push_back(
          std::make_shared<ResolverFunctionSymbol>(*S));
    for (const auto &M : SymTable_.findInModules(NotKey))
      sem::mutNotOperatorCandidates(Node).push_back(
          std::make_shared<ResolverFunctionSymbol>(*M.Symbol));
  }
}


void Resolver::visitUnary(UnaryExprAST &Node) {
  visitChild(Node.getOperand());

  sem::mutOperatorCandidates(Node).clear();
  if (!isOverloadableUnaryOp(Node.getOpcode()))
    return; // unary '+' (and anything else) never goes through operator resolution

  const std::string Key = operatorFunctionName(Node.getOpcode());

  // Same two-source visibility as visitBinary() above (self-file, then
  // every other known module) -- see its comment for the reasoning.
  for (const auto *S : SymTable_.lookupCurrentFileFunctions(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*S));
  for (const auto &M : SymTable_.findInModules(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*M.Symbol));
}


void Resolver::visitAddressOf(AddressOfExprAST &Node) {
  // Recurse so the operand variable is resolved before codegen reads it.
  visitChild(Node.getOperand());
}


void Resolver::visitAssignment(AssignmentExprAST &Node) {
  // Check RHS first, then LHS (which may be a variable that must exist).
  visitChild(Node.getRHS());
  visitChild(Node.getLHS());
}


void Resolver::visitCast(CastExprAST &Node) {
  visitChild(Node.getOperand());
  // FDN-003: `x to Node` -- the destination is a type spelling like any
  // annotation. Silent (never validated here before FDN-003; an unknown
  // destination is still the TypeChecker's cast-legality error).
  if (SuppressUnqualifiedVisibilityCheck_ && sem::recordedWritten(Node, sem::TypeSlot::Own))
    return; // a monomorphized clone's, resolved already
  sem::setResolvedWritten(Node, sem::TypeSlot::Own,
                          resolveSilently(Node.getDestTypePtr().get(), currentModuleName(),
                                          CurrentFuncTypeParams_, CurrentFuncTypeParams_));
}


void Resolver::visitCompoundAssignment(CompoundAssignmentExprAST &Node) {
  visitChild(Node.getRHS());
  visitChild(Node.getLHS());

  sem::mutOperatorCandidates(Node).clear();
  if (!isOverloadableBinaryOp(Node.getOpcode()))
    return; // bitwise/`**` compound forms have their own builtin-only rules

  const std::string Key = operatorFunctionName(Node.getOpcode());
  for (const auto *S : SymTable_.lookupCurrentFileFunctions(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*S));
  for (const auto &M : SymTable_.findInModules(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*M.Symbol));
}


void Resolver::visitPostfixExpr(PostfixExprAST &Node) {
  visitChild(Node.getOperand());

  // D21 (docs/development/changes/LANG-001.md): both `x++`/`x--` and
  // `++x`/`--x` (one shared node, see PostfixExprAST's own doc comment,
  // ASTExpr.h) pick up `operator+`/`operator-`, matched against
  // (OperandType, int) -- gathered here rather than reusing BinaryExprAST's
  // candidates since neither direction is a real BinaryExprAST any more
  // (the old prefix desugaring to `x = x + 1` is gone, LANG-001 follow-up).
  sem::mutOperatorCandidates(Node).clear();
  const std::string Key = operatorFunctionName(Node.getOpcode());
  for (const auto *S : SymTable_.lookupCurrentFileFunctions(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*S));
  for (const auto &M : SymTable_.findInModules(Key))
    sem::mutOperatorCandidates(Node).push_back(
        std::make_shared<ResolverFunctionSymbol>(*M.Symbol));
}


void Resolver::resolveArmPattern(
    ExprAST *Pat, MatchesArm &Arm,
    std::unordered_map<std::string, std::shared_ptr<VariableSymbol>> &ArmNames,
    std::vector<std::string> &HeaderNames) {
  if (!Pat)
    return;

  if (dynamic_cast<WildcardPatternExprAST *>(Pat))
    return;

  if (auto *B = dynamic_cast<BindingPatternExprAST *>(Pat)) {
    if (std::find(HeaderNames.begin(), HeaderNames.end(), B->getName()) !=
        HeaderNames.end()) {
      InvalidPatternError(
          B->getLoc(),
          "I found `" + B->getName() + "` bound twice in the same pattern.",
          "Give the second one its own name, or write `_` to ignore it.")
          .raise();
      return;
    }
    HeaderNames.push_back(B->getName());

    auto Existing = ArmNames.find(B->getName());
    if (Existing != ArmNames.end()) {
      sem::setResolvedVar(*B, Existing->second);
      return;
    }
    // Immutable, like `immut`: a binding names a value, and assigning to it
    // would only change a private copy of the field. The type is a
    // placeholder until TypeChecker::visitCompare() writes the field's real
    // one in -- the contract ForEachExprAST's loop variable already uses.
    ResolverSourceLocation Loc{B->getLoc().Line, B->getLoc().Col};
    sem::setResolvedVar(*B, SymTable_.declareVariable(B->getName(), TurfGuess(), Loc,
                                                /*IsImmutable=*/true));
    ArmNames[B->getName()] = sem::resolvedVar(*B);
    Arm.Bindings.push_back(sem::resolvedVar(*B));
    return;
  }

  if (auto *S = dynamic_cast<StructPatternExprAST *>(Pat)) {
    // The struct is a type SPELLING: validating it also resolves it to its
    // TypeIdentity (FDN-003), recorded in the SemanticModel (F-S3b), and
    // reports an unknown, ambiguous or private type the way a type
    // annotation would. A generic struct is named bare (`Pair { a, b }`): its
    // arguments come from the subject, not the pattern.
    resolveTypeAt(*S, sem::TypeSlot::Own, S->getTypeSpelling(), S->getLoc(),
                  /*AllowBareGeneric=*/true);

    std::vector<std::string> SeenFields;
    for (auto &F : S->getFieldsMut()) {
      if (std::find(SeenFields.begin(), SeenFields.end(), F.Name) !=
          SeenFields.end()) {
        InvalidPatternError(
            F.Loc, "I found the field `" + F.Name + "` listed twice in this pattern.",
            "Remove one of them. To test a field and also keep it, bind it and "
            "add a guard, as in `matches P { x } if x == 0:`.")
            .raise();
        continue;
      }
      SeenFields.push_back(F.Name);
      normalizeHeaderPattern(F.Sub);
      resolveArmPattern(F.Sub.get(), Arm, ArmNames, HeaderNames);
    }
    return;
  }

  // LEC-004: `Type::Variant(sub, sub, ..)`. The head is an ordinary scope
  // access (resolving it validates the type, its visibility and that the
  // variant exists, with suggestions), marked so a variant that has payload
  // fields is not rejected as a value -- a pattern head only reads its tag.
  // Each sub-pattern is then resolved exactly as a struct pattern's field is.
  if (auto *EV = dynamic_cast<ErrorVariantPatternExprAST *>(Pat)) {
    if (auto *Head = dynamic_cast<ScopeAccessExprAST *>(EV->getHeadMut())) {
      sem::setTagOperand(*Head, true);
      visitChild(Head);
    }
    for (auto &Sub : EV->getSubsMut()) {
      normalizeHeaderPattern(Sub);
      resolveArmPattern(Sub.get(), Arm, ArmNames, HeaderNames);
    }
    return;
  }

  if (auto *R = dynamic_cast<RangePatternExprAST *>(Pat)) {
    visitChild(R->getLow());
    visitChild(R->getHigh());
    return;
  }

  // `a | b`: each alternative starts from the names bound so far, and all of
  // them have to add the same ones, since the arm's body reads one symbol per
  // name whichever matched.
  if (auto *Or = dynamic_cast<OrPatternExprAST *>(Pat)) {
    const std::vector<std::string> Before = HeaderNames;
    std::optional<std::set<std::string>> Bound;
    for (auto &A : Or->getAlternativesMut()) {
      std::vector<std::string> Names = Before;
      normalizeHeaderPattern(A);
      resolveArmPattern(A.get(), Arm, ArmNames, Names);
      std::set<std::string> Added(Names.begin() + Before.size(), Names.end());
      if (!Bound) {
        Bound = Added;
        HeaderNames = Names;
      } else if (*Bound != Added) {
        std::string Differs;
        for (const auto &N : *Bound)
          if (!Added.count(N))
            Differs = N;
        for (const auto &N : Added)
          if (!Bound->count(N))
            Differs = N;
        InvalidPatternError(
            Or->getLoc(),
            "The alternatives of this pattern do not all bind `" + Differs + "`.",
            "Bind the same names in every alternative, or write `_` where the value "
            "is not needed.")
            .raise();
        return;
      }
    }
    return;
  }

  // A value pattern: an ordinary expression (a literal, an enum variant, or
  // -- at the top of a header only -- any expression at all).
  visitChild(Pat);
}


void Resolver::normalizeHeaderPattern(std::unique_ptr<ExprAST> &Slot) {
  // `E::V(...)` where E is not an error type: the call it always was. Only a
  // plain expression survives the trip -- a binding turns back into the
  // variable it was spelled as -- and anything pattern-only (`_`, `..`, a
  // struct pattern) has no call to go back to.
  if (auto *EV = dynamic_cast<ErrorVariantPatternExprAST *>(Slot.get())) {
    auto *Head = dynamic_cast<ScopeAccessExprAST *>(EV->getHeadMut());
    if (!Head)
      return;
    resolveScopeLeftType(*Head, Head->getLeftLoc());
    if (SymTable_.isVariantTypeName(sem::leftName(*Head)))
      return;

    std::vector<std::unique_ptr<ExprAST>> Args;
    for (auto &Sub : EV->getSubsMut()) {
      if (auto *B = dynamic_cast<BindingPatternExprAST *>(Sub.get())) {
        Args.push_back(std::make_unique<VariableExprAST>(B->getLoc(), B->getName()));
        continue;
      }
      if (auto *Or = dynamic_cast<OrPatternExprAST *>(Sub.get()))
        if (auto Value = Or->takeAsArgument()) {
          Args.push_back(std::move(Value));
          continue;
        }
      if (dynamic_cast<WildcardPatternExprAST *>(Sub.get()) ||
                 dynamic_cast<OrPatternExprAST *>(Sub.get()) ||
                 dynamic_cast<RangePatternExprAST *>(Sub.get()) ||
                 dynamic_cast<StructPatternExprAST *>(Sub.get()) ||
                 dynamic_cast<ErrorVariantPatternExprAST *>(Sub.get())) {
        InvalidPatternError(
            EV->getLoc(),
            "I cannot destructure `" + sem::leftName(*Head) + "::" + Head->getRightName() +
                "(...)`, because it is not a variant with fields.",
            "Pass plain arguments if `" + Head->getRightName() + "` is a function, "
            "or check the type's name if you meant an error or an enum.")
            .raise();
        return;
      } else {
        Args.push_back(std::move(Sub));
      }
    }
    if (EV->hasRest()) {
      InvalidPatternError(
          EV->getRestLoc(), "I cannot use `..` here, because `" + sem::leftName(*Head) +
              "` has no variants with fields.",
          "Remove the `..`, or use a variant of an error type or an enum.")
          .raise();
      return;
    }
    SourceLocation Loc = EV->getLoc();
    Slot = std::make_unique<FuncCallExprAST>(Loc, EV->releaseHead(), std::move(Args));
    return;
  }

  // A bare `E::V` over an error type is a variant pattern with no
  // sub-patterns. (Whether it may be one -- a variant with fields must say
  // `E::V(..)` -- is the TypeChecker's rule, which knows the variant.)
  if (auto *SA = dynamic_cast<ScopeAccessExprAST *>(Slot.get())) {
    resolveScopeLeftType(*SA, SA->getLeftLoc());
    if (!SymTable_.isVariantTypeName(sem::leftName(*SA)))
      return;
    SourceLocation Loc = SA->getLoc();
    Slot = std::make_unique<ErrorVariantPatternExprAST>(
        Loc, std::move(Slot), std::vector<std::unique_ptr<ExprAST>>{},
        /*HasParens=*/false, /*HasRest=*/false, SourceLocation{0, 0});
  }
}


void Resolver::visitCompare(CompareExprAST &Node) {
  // Resolve the compare subject
  visitChild(Node.getSubjectMut());

  // Resolve each arm: patterns, guards, then body, all in the arm's own scope
  // so a binding is visible to its guard and body and to nothing else.
  for (auto &Arm : Node.getArmsMut()) {
    // Each arm body gets its own scope so declarations don't leak between arms
    SymTable_.enterScope();

    std::unordered_map<std::string, std::shared_ptr<VariableSymbol>> ArmNames;
    std::vector<std::string> FirstHeaderNames;
    for (size_t K = 0; K < Arm.Values.size(); ++K) {
      std::vector<std::string> HeaderNames;
      normalizeHeaderPattern(Arm.Values[K]);
      resolveArmPattern(Arm.Values[K].get(), Arm, ArmNames, HeaderNames);

      // Every stacked header feeds the ONE shared body, which reads one
      // symbol per name. A name one header binds and another does not would
      // leave the body reading a value that, on that path, was never bound.
      if (K == 0) {
        FirstHeaderNames = HeaderNames;
      } else {
        auto Sorted = [](std::vector<std::string> V) {
          std::sort(V.begin(), V.end());
          return V;
        };
        if (Sorted(HeaderNames) != Sorted(FirstHeaderNames)) {
          InvalidPatternError(
              Arm.Loc,
              "I found stacked `matches` headers that bind different names.",
              "Give each header the same bindings, or split them into "
              "separate arms.")
              .raise();
        }
      }
    }

    for (auto &G : Arm.Guards)
      visitChild(G.get());

    visitChild(Arm.Body.get());
    SymTable_.exitScope();
  }

  // Resolve the otherwise body if present
  if (Node.getOtherBodyMut()) {
    SymTable_.enterScope();
    visitChild(Node.getOtherBodyMut());
    SymTable_.exitScope();
  }
}
