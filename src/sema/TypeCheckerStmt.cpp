/**
 * @file TypeCheckerStmt.cpp
 * @brief Control-flow statement type checking: block, if/while/do-while/for/for-each, return.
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

// AST.h is needed for the full definition of every node type.
// It drags in LLVM headers, but TypeChecker itself does not use any LLVM API.
#include "frontend/AST.h"

#include "resolve/SymbolTable.h"

#include "diagnostics/Errors.h"
#include "diagnostics/SuggestionIndex.h"

#include "sema/Builtins.h"

#include "sema/TypeCheckerInternal.h"
#include "frontend/ASTChildWalker.h"

#include <cassert>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>


// ─── Control flow visitors ────────────────────────────────────────────────────

namespace {

const VariableSymbol *nullableVar(const ExprAST *E) {
  const auto *VE = dynamic_cast<const VariableExprAST *>(E);
  if (!VE)
    return nullptr;
  const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
  return Sym && Sym->Type && Sym->Type->isNullableReference() ? Sym : nullptr;
}

// Where a deferred statement reads through a `&?T` variable: a field, a bound
// method's receiver, a cast to `&T` (the uses NullabilityPass checks).
struct DeferredNullableUse {
  const VariableSymbol *Sym;
  std::string Name, Member;
  SourceLocation Loc;
  enum { Field, Method, Cast } Kind;
};

class DeferredNullableUses : public ASTChildWalker {
public:
  std::vector<DeferredNullableUse> Uses;
  // Tested against `null` in the deferred statement itself, whose flow
  // NullabilityPass follows.
  std::unordered_set<const VariableSymbol *> Tested;
  void visitBinary(BinaryExprAST &N) override {
    if (N.getOp() == TOK_EQ || N.getOp() == TOK_NEQ) {
      const bool Left = dynamic_cast<const NullExprAST *>(N.getLHS());
      if (Left || dynamic_cast<const NullExprAST *>(N.getRHS()))
        Tested.insert(nullableVar(Left ? N.getRHS() : N.getLHS()));
    }
    ASTChildWalker::visitBinary(N);
  }
  void visitFieldAccess(FieldAccessExprAST &N) override {
    if (const VariableSymbol *S = nullableVar(N.getBase()))
      Uses.push_back({S, S->Name, N.getFieldName(), N.getLoc(), DeferredNullableUse::Field});
    ASTChildWalker::visitFieldAccess(N);
  }
  void visitMethodCall(MethodCallExprAST &N) override {
    if (sem::getResolvedCallTarget(N) && (!sem::resolvedViaUFCS(N) || sem::ufcsLoadsReceiver(N)))
      if (const VariableSymbol *S = nullableVar(N.getBase()))
        Uses.push_back({S, S->Name, N.getMethod(), N.getLoc(), DeferredNullableUse::Method});
    ASTChildWalker::visitMethodCall(N);
  }
  void visitCast(CastExprAST &N) override {
    const TurfTypePtr DestTy = sem::destType(N);
    const TurfType *D = DestTy.get();
    if (D && D->isReference() && !D->isNullableReference())
      if (const VariableSymbol *S = nullableVar(N.getOperand()))
        Uses.push_back({S, S->Name, "", N.getLoc(), DeferredNullableUse::Cast});
    ASTChildWalker::visitCast(N);
  }
};

// `&?T` variables assigned a value that may be null, and where first.
class NullableAssignments : public ASTChildWalker {
  TypeChecker &TC;

public:
  explicit NullableAssignments(TypeChecker &TC) : TC(TC) {}
  std::unordered_map<const VariableSymbol *, SourceLocation> First;
  void visitAssignment(AssignmentExprAST &N) override {
    if (const VariableSymbol *S = nullableVar(N.getLHS())) {
      // `&x` or a `&T` value cannot be null; anything else might be.
      TurfTypePtr R = TC.getType(N.getRHS());
      bool NonNull = dynamic_cast<const AddressOfExprAST *>(N.getRHS()) ||
                     (R && R->isReference() && !R->isNullableReference());
      if (!NonNull)
        First.emplace(S, N.getLoc());
    }
    ASTChildWalker::visitAssignment(N);
  }
};

} // namespace

void TypeChecker::rejectDeferredNullableUse(const BlockExprAST &Block) {
  const auto &Stmts = Block.getExpressions();
  for (size_t I = 0; I < Stmts.size(); ++I) {
    const auto *Def = dynamic_cast<const DeferExprAST *>(Stmts[I].get());
    if (!Def || !Def->getStmt())
      continue;
    DeferredNullableUses Uses;
    Uses.visitChild(Def->getStmt());
    if (Uses.Uses.empty())
      continue;
    NullableAssignments Later(*this);
    for (size_t J = I + 1; J < Stmts.size(); ++J)
      Later.visitChild(Stmts[J].get());
    for (const auto &U : Uses.Uses) {
      auto It = Later.First.find(U.Sym);
      if (It == Later.First.end() || Uses.Tested.count(U.Sym))
        continue;
#ifndef TYPECHECKER_NO_ERRORS
      if (U.Kind == DeferredNullableUse::Cast) {
        UnnarrowedNullableCastError Err(U.Loc, U.Name);
        Err.withRelated({It->second.Line, It->second.Col},
                        "the deferred statement runs when the block exits, after `" +
                            U.Name + "` is assigned here");
        Err.raise();
      }
      PossibleNullDereferenceError Err(
          U.Loc, U.Name, U.Member,
          U.Kind == DeferredNullableUse::Method
              ? PossibleNullDereferenceError::Member::Method
              : PossibleNullDereferenceError::Member::Field);
      Err.withRelated({It->second.Line, It->second.Col},
                      "the deferred statement runs when the block exits, after `" +
                          U.Name + "` is assigned here");
      Err.raise();
#else
      throw std::runtime_error("PossibleNullDereferenceError");
#endif
    }
  }
}

TypeChecker::StatementState TypeChecker::saveStatementState() const {
  return {ReturnTypeStack_, FuncStack_.size(), MachineNarrowStack_.size(), LoopVarTypes_,
          UnsafeDepth_, UnsafeUsed_.size(), InCallerLocationFunc_, CurrentFuncName_,
          CurrentModule_};
}

void TypeChecker::restoreStatementState(const StatementState &S) {
  ReturnTypeStack_ = S.Returns;
  FuncStack_.resize(S.Funcs);
  MachineNarrowStack_.resize(S.Narrow);
  LoopVarTypes_ = S.LoopVars;
  UnsafeDepth_ = S.Unsafe;
  UnsafeUsed_.resize(S.UnsafeUsed);
  InCallerLocationFunc_ = S.CallerLocation;
  CurrentFuncName_ = S.FuncName;
  CurrentModule_ = S.Module;
}

void TypeChecker::visitBlock(BlockExprAST &Node) {
  if (Node.lostStatement())
    ++AbandonedStatements_; // DX-8: the parser left a statement out
  TurfTypePtr LastTy;
  for (const auto &Expr : Node.getExpressions()) {
    // DX-8: a statement the Resolver could not finish is not checked; its
    // error already explains it.
    if (Expr && sem::fact(*Expr, SemanticModel::Fact::ResolutionFailed)) {
      ++AbandonedStatements_;
      LastTy = nullptr;
      continue;
    }
    if (!RecoverStatements_) {
      Expr->accept(*this);
      LastTy = getType(Expr.get());
      continue;
    }
    // DX-8: each statement recovers on its own.
    const StatementState Saved = saveStatementState();
    const bool SavedRecoverActive = g_recoverActive;
    g_recoverActive = true;
    try {
      Expr->accept(*this);
      LastTy = getType(Expr.get());
    } catch (const RecoverUnwind &) {
      restoreStatementState(Saved);
      ++AbandonedStatements_;
      LastTy = nullptr;
      // A variable whose type was to come from the failed initializer is
      // undecided, so its uses are not reported again.
      if (auto *VD = dynamic_cast<VarDeclExprAST *>(Expr.get()))
        if (const auto &Sym = sem::resolvedSymbol(*VD); Sym && (!Sym->Type || Sym->Type->isGuess()))
          Sym->Type = TurfUndecided();
    }
    g_recoverActive = SavedRecoverActive;
  }
  rejectDeferredNullableUse(Node);
  // The block's type is its last expression's type (or void if empty)
  setType(&Node, LastTy ? LastTy : TurfVoid());
}


void TypeChecker::checkCondition(ExprAST *Cond, SourceLocation Loc,
                                 const char *Construct) {
  if (!Cond)
    return;
  Cond->accept(*this);
  TurfTypePtr Ty = getType(Cond);
  if (!Ty || Ty->isBool())
    return;
  // DX-7: `if x = 5` means `if x == 5`; `=` assigns, and its value is not a
  // `bool`. A `bool` assignment (`if done = true`) has compiled since 2.0,
  // so only the case that is already an error is recognized here.
  if (const auto *Assign = dynamic_cast<const AssignmentExprAST *>(Cond)) {
    const SourceLocation Op = Assign->getLoc();
    SLM::DiagnosticHints Hints;
    if (const std::string *Line = FixItSourceLine(Op);
        Line && Op.Col >= 1 && static_cast<size_t>(Op.Col) <= Line->size() &&
        (*Line)[Op.Col - 1] == '=' &&
        (static_cast<size_t>(Op.Col) == Line->size() || (*Line)[Op.Col] != '=')) {
      Hints.FixIts.push_back({Op.Line, Op.Col, Op.Col + 1, "=="});
      Hints.FixReason = "`==` compares the two sides; `=` stores the right one in the left.";
    }
    reportError(Op, ErrCode::AssignmentInCondition,
                std::string("I found `=` in the condition of `") + Construct +
                    "`, where it stores a value instead of comparing two.",
                {{Loc, std::string("`") + Construct + "` needs a `bool`"}},
                "Write `==` to compare the two sides.", "", Hints);
    return;
  }
  // DX-5: the condition is the primary span; the keyword is what asks for a
  // `bool`.
  SLM::DiagnosticHints Hints;
  Hints.Label = SpanLabels::thisIs(Ty.get());
  const SourceLocation At = SpanLabels::spanOf(Cond, Loc);
  std::vector<RelatedLocation> Related;
  if (At.Line != Loc.Line || At.Col != Loc.Col)
    Related.push_back({Loc, std::string("`") + Construct + "` needs a `bool`"});
  reportError(At,
              codeForMismatch(Ty.get(), TurfBool().get(), ErrCode::TypeMismatch),
              std::string("The condition of `") + Construct +
                  "` must be a `bool`, and I found " + SpanLabels::aType(Ty.get()) + ".",
              Related,
              Ty->isErrorUnion()
                  ? "A fallible call is not a condition. Handle its failure with "
                    "`recover`, e.g. `f() recover run { ... }`."
                  : "Write a comparison, e.g. `n != 0` or `s.length() > 0`.",
              "", Hints);
}

void TypeChecker::visitIf(IfExprAST &Node) {
  bool IsTernary = false;
  if (Node.getBranches().size() == 1 && Node.getElseBody()) {
    bool BodyIsBlock = dynamic_cast<BlockExprAST*>(Node.getThen()) != nullptr;
    bool ElseIsBlock = dynamic_cast<BlockExprAST*>(Node.getElse()) != nullptr;
    if (!BodyIsBlock && !ElseIsBlock) {
      IsTernary = true;
    }
  }

  for (const auto &Branch : Node.getBranches()) {
    checkCondition(Branch.Cond.get(), Branch.Loc, IsTernary ? "give" : "if");
    ControlScope Scope(*this, /*Loop=*/false);
    if (Branch.Body)
      Branch.Body->accept(*this);
  }
  if (Node.getElseBody()) {
    ControlScope Scope(*this, /*Loop=*/false);
    Node.getElseBody()->accept(*this);
  }

  if (IsTernary) {
    TurfTypePtr ThenTy = getType(Node.getThen());
    TurfTypePtr ElseTy = getType(Node.getElse());
    if (ThenTy && ElseTy) {
      if (const auto *TA = dynamic_cast<const ArrayType *>(ThenTy.get()),
                 *EA = dynamic_cast<const ArrayType *>(ElseTy.get());
                 TA && EA && TA->getSize() < 0 && EA->getSize() < 0 &&
                 TA->getElementType()->isEquivalent(EA->getElementType())) {
        // A `Slice<T>` in one branch and a `T[]` in the other: a `T[]`.
        setType(&Node, TA->isBorrowedView() ? ThenTy : ElseTy);
      } else if (ThenTy->getName() == ElseTy->getName()) {
        setType(&Node, ThenTy);
      } else if (ThenTy->isNumeric() && ElseTy->isNumeric()) {
        if (ThenTy->isDouble() || ElseTy->isDouble()) {
          setType(&Node, TurfDouble());
        } else {
          setType(&Node, TurfInt());
        }
      } else {
        reportError(Node.getLoc(), ErrCode::TypeMismatch,
                    "The two branches of this `if` expression have different "
                    "types: " + SpanLabels::aType(ThenTy.get()) + " and " +
                        SpanLabels::aType(ElseTy.get()) + ".",
                    {}, "Give both branches the same type, converting one with "
                        "`to` where they differ.");
        setType(&Node, TurfVoid());
      }
    } else {
      setType(&Node, TurfVoid());
    }
  } else {
    setType(&Node, TurfVoid());
  }
}


void TypeChecker::visitWhile(WhileExprAST &Node) {
  checkCondition(const_cast<ExprAST *>(Node.getCond()), Node.getLoc(), "while");
  if (Node.getBody()) {
    ControlScope Scope(*this, /*Loop=*/true);
    Node.getBody()->accept(*this);
  }
  setType(&Node, TurfVoid());
}


void TypeChecker::visitDoWhile(DoWhileExprAST &Node) {
  if (Node.getBody()) {
    ControlScope Scope(*this, /*Loop=*/true);
    Node.getBody()->accept(*this);
  }
  checkCondition(const_cast<ExprAST *>(Node.getCond()), Node.getLoc(),
                 "do-while");
  setType(&Node, TurfVoid());
}


// `for i in 5..1 { }` counts up (the default step) from above its end, so it
// never ends unless the body leaves it. Judged only when both bounds are
// integer constants and the step is the default or a literal `i++`, `i--`,
// `i += k` or `i -= k` on the loop variable; anything else is not knowable
// here and is left alone.
void TypeChecker::warnIfRangeNeverEnds(const ForExprAST &Node, const TurfType *StartTy,
                                       const TurfType *EndTy) {
  if (!StartTy || !EndTy || StartTy->isDouble() || EndTy->isDouble())
    return;
  auto Start = tryFoldUntypedIntConstant(Node.getStart(), /*IsTopLevel=*/true);
  auto End = tryFoldUntypedIntConstant(Node.getEnd(), /*IsTopLevel=*/true);
  if (!Start || !End || !Start->isSignedIntN(64) || !End->isSignedIntN(64))
    return;
  const long long S = Start->getSExtValue();
  const long long E = End->getSExtValue();
  if (S == E)
    return;
  auto IsLoopVar = [&](const ExprAST *X) {
    const auto *V = dynamic_cast<const VariableExprAST *>(X);
    return V && V->getName() == Node.getVarName();
  };
  bool Up = true;
  if (const ExprAST *Step = Node.getStep()) {
    if (const auto *P = dynamic_cast<const PostfixExprAST *>(Step)) {
      if (!IsLoopVar(P->getOperand()))
        return;
      Up = P->getOpcode() == '+';
    } else if (const auto *C = dynamic_cast<const CompoundAssignmentExprAST *>(Step)) {
      auto K = tryFoldUntypedIntConstant(C->getRHS(), /*IsTopLevel=*/true);
      if (!IsLoopVar(C->getLHS()) || !K || K->isZero() ||
          (C->getOpcode() != '+' && C->getOpcode() != '-'))
        return;
      Up = (C->getOpcode() == '+') != K->isNegative();
    } else {
      return;
    }
  }
  if ((S > E && Up) || (S < E && !Up))
    RangeNeverEndsWarning(Node.getLoc(), S, E, Up, Node.getVarName()).emit();
}


void TypeChecker::visitFor(ForExprAST &Node) {
  // Visit start / end first so we know their types -- this determines the
  // loop variable's inferred type below.
  if (Node.getStart())
    const_cast<ExprAST *>(Node.getStart())->accept(*this);
  if (Node.getEnd())
    const_cast<ExprAST *>(Node.getEnd())->accept(*this);

  // Infer loop variable type from the range bounds.
  // If both start and end are integers → int; if either is double → double.
  TurfTypePtr StartTy = getType(Node.getStart());
  TurfTypePtr EndTy   = getType(Node.getEnd());

  // A range counts with `<` and a numeric step, so each bound is a number.
  for (const auto &[Bound, BoundExpr] :
       {std::pair{StartTy, Node.getStart()}, std::pair{EndTy, Node.getEnd()}}) {
    if (Bound && !Bound->isInt() && !Bound->isInt32() && !Bound->isDouble()) {
      reportError(SpanLabels::spanOf(BoundExpr, Node.getLoc()),
                  codeForMismatch(Bound.get(), TurfInt().get(), ErrCode::TypeMismatch),
                  "A `for` range bound must be an `int`, an `int32` or a "
                  "`double`, and I found " + SpanLabels::aType(Bound.get()) + ".",
                  {},
                  "Range over numbers (`for i in 0..n`), or use `for x in arr` "
                  "to walk an array.");
      break;
    }
  }

  TurfTypePtr LoopVarTy = TurfInt(); // default: int for integer ranges
  if ((StartTy && StartTy->isDouble()) || (EndTy && EndTy->isDouble()))
    LoopVarTy = TurfDouble();

  // Register the loop variable BEFORE visiting Step, not after.
  //
  // This ordering is load-bearing, not cosmetic: Step almost always
  // references the loop variable directly (`step x += 1`, `step x++`), and
  // visitVariable() only returns the correctly-inferred type (int or double,
  // just computed above) by checking LoopVarTypes_ FIRST -- if that lookup
  // misses, it falls back to Node.resolvedSymbol()->Type, which is the
  // Resolver's registration of the loop variable and is UNCONDITIONALLY
  // TurfInt() regardless of the range's real type (Resolver::visitFor()
  // doesn't do type inference; that's this pass's job). Visiting Step before
  // this map was populated meant any double-ranged for-loop whose step
  // touched the loop variable -- i.e. essentially every double-ranged for
  // loop, since that's the entire point of a step clause -- failed with
  // "Cannot assign value of type 'double' to variable of type 'int'".
  // Confirmed via `for x in 0.0..3.0 step x += 1.0 { ... }` before this fix.
  LoopVarTypes_[Node.getVarName()] = LoopVarTy;

  // Also commit the inferred type back onto the actual VariableSymbol the
  // Resolver created for this loop variable (Node.resolvedLoopVar()) -- the
  // same shared_ptr<VariableSymbol> instance every VariableExprAST reference
  // to the loop variable gets via SymTable_.lookupVariable(), so mutating it
  // here propagates everywhere, mirroring how visitVarDecl() already
  // corrects Node.resolvedSymbol()->Type when resolving a NamedType to its
  // real struct type.
  //
  // LoopVarTypes_ alone is NOT enough: it is TypeChecker-private bookkeeping
  // that only affects visitVariable()'s answer, and the symbol's type is what
  // the later passes read for the variable itself. Left at the Resolver's
  // TurfInt(), `for x in 0.0..3.0 step x += 1.0 { ... }` hung at run time:
  // `x += 1.0` added 1 to the double's bit pattern instead of 1.0 to its
  // value.
  if (sem::resolvedLoopVar(Node))
    sem::resolvedLoopVar(Node)->Type = LoopVarTy;

  if (Node.getStep())
    const_cast<ExprAST *>(Node.getStep())->accept(*this);

  warnIfRangeNeverEnds(Node, StartTy.get(), EndTy.get());

  // Visit body
  if (Node.getBody()) {
    ControlScope Scope(*this, /*Loop=*/true);
    Node.getBody()->accept(*this);
  }

  // Remove loop variable from scope
  LoopVarTypes_.erase(Node.getVarName());

  setType(&Node, TurfVoid());
}


const TurfStructType *TypeChecker::structBehind(TurfTypePtr T) const {
  if (const auto *Ref = dynamic_cast<const TurfPointerType *>(T.get()))
    T = Ref->getPointee();
  if (!T || !Symbols())
    return dynamic_cast<const TurfStructType *>(T.get());
  if (const auto *NT = dynamic_cast<const NamedType *>(T.get()))
    T = Symbols()->LookupType(NT->getName());
  else if (const auto *GT = dynamic_cast<const GenericType *>(T.get()))
    T = Symbols()->LookupType(GT->getBaseName());
  return dynamic_cast<const TurfStructType *>(T.get());
}

TurfTypePtr TypeChecker::typeCollectionLoop(ForEachExprAST &Node, TurfTypePtr SeqTy) {
  const SourceLocation At = SpanLabels::spanOf(Node.getIterable(), Node.getLoc());

  // The method `Name` taking `self` and @p Args more parameters, or null.
  // @p Named says whether any method has the name at all.
  auto Find = [&](const TurfStructType &S, const char *Name, size_t Args, bool &Named) {
    auto All = RST_.lookupCurrentFileFunctions(S.getName() + "." + Name);
    for (const auto &M : RST_.findInModules(S.getName() + "." + Name))
      if (M.Symbol)
        All.push_back(M.Symbol);
    Named = !All.empty();
    for (const ResolverFunctionSymbol *F : All)
      if (F->Params.size() == Args + 1 && F->Params[0].Name == "self" &&
          (Args == 0 || (F->Params[1].Type && F->Params[1].Type->getName() == "int")))
        return F;
    return static_cast<const ResolverFunctionSymbol *>(nullptr);
  };
  auto Refuse = [&](const TurfTypePtr &T, const std::string &Why,
                    const ResolverFunctionSymbol *F) {
    std::vector<RelatedLocation> Related;
    if (F)
      Related.push_back({candidateLocation(*F), "declared here", false});
    reportError(At, ErrCode::IncompleteCollection,
                "`for` cannot walk a `" + T->getName() + "`: " + Why, Related,
                "Give the type both methods `for` calls: `length(): int`, and "
                "`get(i: int)` returning the element at position `i`.",
                "");
    return TurfTypePtr();
  };
  auto Bind = [&](const TurfTypePtr &T) {
    // A reference, so the loop reads the collection where it is: what the
    // body does to it is seen as `c.get(i)` in a hand-written loop sees it.
    const TurfTypePtr Ref = T->isPointer() ? T : TypeTable::reference(T);
    for (const ExprAST *C : {Node.KeysCall.get(), Node.LengthCall.get(), Node.GetCall.get()})
      if (const auto &Sym = sem::resolvedSymbol(*static_cast<const VariableExprAST *>(
              static_cast<const MethodCallExprAST *>(C)->getBase())))
        Sym->Type = Ref;
  };
  auto Mutates = [&](const ResolverFunctionSymbol *F) {
    return F->MutatesSelf || RST_.mutatesSelfTransitively(F->Decl);
  };

  const TurfStructType *S = structBehind(SeqTy);
  bool HasKeys = false, HasLength = false, HasGet = false;
  // A type with `keys()` is walked by key: its `get` takes a key, and for an
  // `int` key would otherwise be mistaken for a position.
  if (const auto *Keys = Find(*S, "keys", 0, HasKeys)) {
    if (Mutates(Keys))
      return Refuse(SeqTy, "its `keys` changes the value it is called on.", Keys);
    Bind(SeqTy);
    Node.KeysCall->accept(*this);
    const TurfTypePtr KeysTy = getType(Node.KeysCall.get());
    if (!KeysTy)
      return nullptr; // reported by the call
    if (!structBehind(KeysTy))
      return Refuse(SeqTy, "its `keys()` returns `" + KeysTy->getName() +
                               "`, which is not a collection.", Keys);
    SeqTy = KeysTy;
    S = structBehind(SeqTy);
  }

  const auto *Length = Find(*S, "length", 0, HasLength);
  const auto *Get = Find(*S, "get", 1, HasGet);
  if (!HasLength && !HasGet) {
    ForEachNonArrayError(At, SeqTy->getName()).raise();
    return nullptr;
  }
  if (!Length)
    return Refuse(SeqTy, HasLength ? "its `length` takes arguments, and `for` passes none."
                                   : "it has no `length(): int` method.", nullptr);
  if (!Get)
    return Refuse(SeqTy, HasGet ? "its `get` does not take one `int`, the position."
                                : "it has no `get(i: int)` method.", nullptr);
  if (Mutates(Length))
    return Refuse(SeqTy, "its `length` changes the value it is called on.", Length);
  if (Mutates(Get))
    return Refuse(SeqTy, "its `get` changes the value it is called on.", Get);

  Bind(SeqTy);
  Node.LengthCall->accept(*this);
  const TurfTypePtr LengthTy = getType(Node.LengthCall.get());
  if (!LengthTy)
    return nullptr;
  if (LengthTy->getName() != "int")
    return Refuse(SeqTy, "its `length()` returns `" + LengthTy->getName() + "`, not `int`.", Length);
  Node.GetCall->accept(*this);
  const TurfTypePtr ElemTy = getType(Node.GetCall.get());
  if (!ElemTy)
    return nullptr;
  if (ElemTy->isVoid() || ElemTy->isErrorUnion())
    return Refuse(SeqTy, "its `get` returns `" + ElemTy->getName() + "`, not an element.", Get);
  return ElemTy;
}

void TypeChecker::visitForEach(ForEachExprAST &Node) {
  if (Node.getIterable())
    const_cast<ExprAST *>(Node.getIterable())->accept(*this);

  TurfTypePtr IterableTy = getType(Node.getIterable());

  // SY-1 (TDP-2-021): a `string` is iterated byte by byte, each a `char`,
  // as `s[i]` reads it.
  const bool IsString = IterableTy && IterableTy->isString();

  // F-2: anything else is walked through its own `length()` and `get(i)`.
  const bool IsCollection = IterableTy && !IsString && !isArrayType(IterableTy.get()) &&
                            Node.GetCall && structBehind(IterableTy);
  TurfTypePtr CollectionElemTy;
  if (IsCollection) {
    CollectionElemTy = typeCollectionLoop(Node, IterableTy);
    if (!CollectionElemTy) {
      setType(&Node, TurfVoid());
      return;
    }
  }

  if (!IterableTy || (!IsString && !IsCollection && !isArrayType(IterableTy.get()))) {
    ForEachNonArrayError(SpanLabels::spanOf(Node.getIterable(), Node.getLoc()),
                         IterableTy ? IterableTy->getName() : "unknown")
        .raise();
    setType(&Node, TurfVoid());
    return;
  }

  // A `T[]` parameter is accepted like a `T[N]`: since issue #260 it is a
  // slice that carries its length at run time (E006, which refused it, is
  // retired).
  const auto *ArrTy = dynamic_cast<const ArrayType *>(IterableTy.get());
  TurfTypePtr ElemTy = IsCollection ? CollectionElemTy
                       : IsString   ? TurfChar()
                                    : ArrTy->getElementTypePtr();

  // If the element type is a NamedType (e.g. "User"), resolve it to the
  // actual TurfStructType/enum via the symbol table -- same "Issue #17 fix"
  // visitArrayAccess() already applies. Without this, `for user in users {
  // user.name }` would set the value var's type to a bare NamedType("User")
  // and the field access inside the body would fail to type-check.
  if (ElemTy) {
    if (const auto *NT = dynamic_cast<const NamedType *>(ElemTy.get())) {
      if (Symbols()) {
        if (auto Resolved = Symbols()->LookupType(NT->getName()))
          ElemTy = Resolved;
      }
    }
  }

  // Same reasoning as visitFor(): LoopVarTypes_ only affects
  // visitVariable()'s answer, so the symbols' types are updated too.
  LoopVarTypes_[Node.getValueVarName()] = ElemTy;
  if (sem::resolvedValueVar(Node))
    sem::resolvedValueVar(Node)->Type = ElemTy;
  if (Node.hasIndexVar() && sem::resolvedIndexVar(Node))
    sem::resolvedIndexVar(Node)->Type = TurfInt();

  if (Node.getBody()) {
    ControlScope Scope(*this, /*Loop=*/true);
    Node.getBody()->accept(*this);
  }

  LoopVarTypes_.erase(Node.getValueVarName());

  setType(&Node, TurfVoid());
}


void TypeChecker::visitBreak(BreakExprAST &Node) {
  setType(&Node, TurfVoid());
}


void TypeChecker::visitContinue(ContinueExprAST &Node) {
  setType(&Node, TurfVoid());
}


// True if `T` is (or, if an unresolved NamedType, names) a declared `error`
// type (docs/architecture/errors_and_recover.md). A bare `error` variant
// reference (TypeChecker::visitScopeAccess) already resolves directly to the
// real TurfUserErrorType, but a CONSTRUCTED variant
// (`IOError::FileNotFound(...)`) gets its type from the Resolver's synthetic
// candidate, which -- like StructName::new(...) -- deliberately returns a bare
// NamedType(LeftName) (see Resolver::visitFuncCall's struct-constructor branch
// for why: the exact-getName()-match fallback in typesCompatible() already
// makes NamedType("MathError") interchangeable with the real TurfUserErrorType
// everywhere else, so nothing but THIS specific check -- "is this actually
// an error type at all," which name-equality alone can't answer -- needs the
// real lookup).
static bool isDeclaredErrorTypeValue(const TurfType *T) {
  if (!T)
    return false;
  if (T->isUserError())
    return true;
  // AnyErrorType (docs/architecture/errors_and_recover.md) -- the type `err` is
  // bound to inside `recover as err run { ... }` (Resolver::visitRecoverExpr,
  // `SymTable_.declareVariable(Node.getBoundName(), TurfAnyError(), ...)`).
  // Without this, propagating a caught error straight out of an outer
  // `!T`-returning function (`inner() recover as err run { return err; }`)
  // was flatly rejected: `err`'s erased AnyErrorType never satisfied
  // `T->isUserError()` above (a DIFFERENT flag -- see TurfType::isAnyError()'s
  // own doc comment in Types.h for why the two are deliberately distinct),
  // so visitReturn's Compatible check failed no matter what the outer
  // function's success type was, always reporting a confusing "function
  // declares '!T' but returns '<error>'" (AnyErrorType's own getName()).
  // Confirmed live with the smallest possible repro (`fn inner(): !int {
  // return MyError::Bad; } fn outer(): !int { immut x: int = inner()
  // recover as err run { return err; }; return x; }`) before this fix --
  // this is a general gap in the core `!T` propagation idiom, not specific
  // to any one caller. Codegen already treats AnyErrorType and a concrete
  // user-error type identically (both are just the tag string, see
  // getLLVMType()'s `T->isUserError() || T->isAnyError()` branch), so
  // accepting it here doesn't newly permit anything Codegen can't already
  // handle correctly.
  if (T->isAnyError())
    return true;
  if (const auto *NT = dynamic_cast<const NamedType *>(T)) {
    if (Symbols()) {
      if (auto Registered = Symbols()->LookupType(NT->getName()))
        return Registered->isUserError();
    }
  }
  return false;
}


void TypeChecker::visitReturn(ReturnExprAST &Node) {
  // LG-5: this lambda's return type is what its `return`s give.
  if (LambdaReturns_ && !ReturnTypeStack_.empty() && ReturnTypeStack_.back() &&
      ReturnTypeStack_.back()->isGuess()) {
    if (Node.getVal())
      visitWithExpectedType(Node.getVal(), nullptr);
    const TurfTypePtr T = getType(Node.getVal());
    LambdaReturns_->push_back({T, Node.getVal(), Node.getLoc()});
    setType(&Node, T ? T : TurfVoid());
    return;
  }
  if (Node.getVal()) {
    TurfTypePtr Want = ReturnTypeStack_.empty() ? nullptr : ReturnTypeStack_.back();
    if (Want && Want->isErrorUnion())
      Want = static_cast<const TurfErrorUnionType *>(Want.get())->getSuccessTypePtr();
    visitWithExpectedType(Node.getVal(), Want);
  }

  TurfTypePtr RetTy = getType(Node.getVal());

  // `return Box::default();` in a `fn f(): Box<int>` builds a `Box<int>`
  // (the success type for a `!Box<int>`); it built the bare template before,
  // an unsized LLVM type the verifier rejected.
  if (Node.getVal() && !ReturnTypeStack_.empty() && ReturnTypeStack_.back()) {
    TurfTypePtr Want = ReturnTypeStack_.back();
    if (Want->isErrorUnion())
      Want = static_cast<const TurfErrorUnionType *>(Want.get())->getSuccessTypePtr();
    noteConstructed(Node.getVal(), Want);
  }

  // Check against the enclosing function's declared return type
  if (!ReturnTypeStack_.empty() && ReturnTypeStack_.back()) {
    const TurfType *Declared = ReturnTypeStack_.back().get();
    if (RetTy) {
      bool Compatible;
      // `!T` (docs/architecture/errors_and_recover.md): a function declared to
      // return `!T` may return either something compatible with T, OR a value
      // of ANY declared error type -- `!T` is an open/unenumerated union,
      // unlike e.g. Rust's `Result<T, E>`, so there's no specific error type to
      // check RetTy against here; only "is this some declared error value
      // at all" matters.
      // OVH-005: an untyped literal (`return 5;` for a declared 'int32'
      // success type) acquires 'int32' directly rather than being rejected
      // as an 'int -> int32' narrowing -- see
      // untypedLiteralAcquiresInt32()'s own doc comment.
      if (Declared->isErrorUnion()) {
        const auto *EU = static_cast<const TurfErrorUnionType *>(Declared);
        Compatible = typesCompatible(RetTy.get(), EU->getSuccessType()) ||
                     isDeclaredErrorTypeValue(RetTy.get()) ||
                     literalAcquiresType(Node.getVal(), EU->getSuccessType());
        // Codegen cannot tell an error from a success value by shape: a
        // `c give E::A otherwise E::B` is neither a variant nor a variable.
        if (isDeclaredErrorTypeValue(RetTy.get()) &&
            !typesCompatible(RetTy.get(), EU->getSuccessType()))
          sem::setFact(Node, SemanticModel::Fact::ReturnsError);
        // LEC-004 (FREEZE.md §6.18): `return f();` where `f` returns exactly
        // the `!T` this function declares hands the fallible value back as it
        // is -- success or error, never unwrapped. Before, it was rejected
        // with "declares '!Rec' but returns '!Rec'" (audit F-21): the success
        // type was compared with the operand's WHOLE union. Recorded on the
        // node because Codegen cannot tell this from `return g(x);` by shape.
        if (!Compatible && RetTy->isErrorUnion() &&
            typesCompatible(RetTy.get(), Declared)) {
          Compatible = true;
          sem::setFact(Node, SemanticModel::Fact::PassesThroughFallible);
        }
      } else {
        Compatible = typesCompatible(RetTy.get(), Declared) ||
                     literalAcquiresType(Node.getVal(), Declared);
      }

      if (!Compatible) {
        // A fallible value returned where it cannot be passed through is the
        // commonest way to reach this, and the plain message gives no way out
        // of it (audit F-21), so name the two that exist.
        if (RetTy->isErrorUnion()) {
          // Already fallible, but of a different success type: the value can
          // only be passed through as exactly the `!T` this function returns,
          // so the way out is to take the success value out first.
          const std::string Hint =
              Declared->isErrorUnion()
                  ? "Take the success out first with `try f()` (an error still "
                    "leaves this function) or `recover`, then return " +
                        SpanLabels::aType(static_cast<const TurfErrorUnionType *>(Declared)
                                              ->getSuccessType()) +
                        ": `return f();` passes " + SpanLabels::aType(RetTy) +
                        " through only when the function returns exactly that."
                  : "Handle the failure here with `recover`, or declare this "
                    "function `" + RetTy->getName() + "` so it can pass the "
                    "error on with `return f();` or `try f()`.";
          reportError(SpanLabels::spanOf(Node.getVal(), Node.getLoc()), ErrCode::ReturnTypeMismatch,
                      "I cannot return " + SpanLabels::aType(RetTy.get()) +
                          " from a function that returns " +
                          SpanLabels::aType(Declared) + ".",
                      {}, Hint);
        } else {
          // The types of the identifiers in the returned expression, for the
          // SLM (see visitVarDecl()).
          SLM::DiagnosticHints Hints;
          addIdentifierTypes(Node.getVal(), Hints);
          // DX-5: the returned value is the primary span; the declared
          // return type is where the expectation came from.
          Hints.Label = SpanLabels::thisIs(RetTy.get());
          std::vector<RelatedLocation> Related;
          if (!FuncStack_.empty() && FuncStack_.back() &&
              FuncStack_.back()->RetTypeLoc.Line > 0)
            Related.push_back({FuncStack_.back()->RetTypeLoc,
                               "`" + sem::sourceName(*FuncStack_.back()) + "` returns " +
                                   SpanLabels::aType(Declared) + " because of this"});
          reportError(SpanLabels::spanOf(Node.getVal(), Node.getLoc()),
                      codeForMismatch(RetTy.get(), nullptr,
                                      ErrCode::ReturnTypeMismatch),
                      "I cannot return " + SpanLabels::aType(RetTy.get()) +
                          " from a function that returns " +
                          SpanLabels::aType(Declared) + ".",
                      Related,
                      hintForMismatch(
                          RetTy.get(), nullptr,
                          FuncStack_.empty() || !FuncStack_.back()
                              ? std::string()
                              : hintForExpectedType(
                                    "`" + sem::sourceName(*FuncStack_.back()) + "` returns " +
                                        SpanLabels::aType(Declared),
                                    "return", RetTy.get(), Declared, /*Plural=*/false),
                          Declared),
                      "", Hints);
        }
      } else {
        // SEM-002 -- see visitVarDecl()'s identical comment
        // (TypeCheckerDecl.cpp). For a '!T'-declared function, the
        // relevant destination is the success type T, not the error union
        // itself (an error-tag value never has a NumberExprAST shape
        // anyway, so this is a no-op on that path regardless).
        const TurfType *EffectiveDest =
            Declared->isErrorUnion()
                ? static_cast<const TurfErrorUnionType *>(Declared)->getSuccessType()
                : Declared;
        checkLiteralRepresentable(Node.getVal(), EffectiveDest, Node.getLoc());
        if (sem::fact(Node, SemanticModel::Fact::PassesThroughFallible))
          requireListedErrors(Node.getVal(), Node.getLoc(), errorsOfCall(Node.getVal()), true);
        else if (Declared->isErrorUnion() && isDeclaredErrorTypeValue(RetTy.get()))
          requireListedErrors(Node.getVal(), Node.getLoc(), errorsOfValue(Node.getVal()), false);
      }
    }
  }

  // A bare `return;` hands back nothing, so it is only for a function that
  // returns nothing (`void`, or `!void`). Checked above only when there was a
  // value, so `fn main(): int { return; }` reached Codegen, which emitted
  // `ret void` in an i64 function -- "Internal compiler error: generated LLVM
  // IR is invalid" from one missing expression (REL-004 fuzzer).
  if (!Node.getVal() && !ReturnTypeStack_.empty() && ReturnTypeStack_.back()) {
    const TurfType *Declared = ReturnTypeStack_.back().get();
    const TurfType *Effective =
        Declared->isErrorUnion()
            ? static_cast<const TurfErrorUnionType *>(Declared)->getSuccessType()
            : Declared;
    if (Effective && !Effective->isVoid()) {
      reportError(Node.getLoc(), ErrCode::ReturnTypeMismatch,
                  "This `return` gives back nothing, and the function returns " +
                      SpanLabels::aType(Declared) + ".",
                  {}, "Write what to return, e.g. `return 0;`, or declare the function `: void`.");
    }
  }

  setType(&Node, RetTy ? RetTy : TurfVoid());
}

void TypeChecker::visitDefer(DeferExprAST &Node) {
  // Type-check the wrapped statement exactly as if it appeared directly in
  // the enclosing block -- a `defer` is a lowering/scheduling detail, not a
  // new typing context (LANG-003, ARCHITECTURE_OVERHAUL.md §8). Without
  // this override, ASTVisitor's default no-op visitDefer() would mean a
  // deferred statement's own expressions never went through the TypeChecker
  // at all (every visit*() call is a DIRECT `Node->accept(*this)` from the
  // parent, not an implicit recursive walk -- see visitBlock() just above).
  // It runs when the block exits, after the statements that follow it, so a
  // machine transition in it is treated like one in a loop body.
  if (Node.getStmt()) {
    ControlScope Scope(*this, /*Loop=*/true);
    const_cast<ExprAST *>(Node.getStmt())->accept(*this);
  }

  // A `defer` statement is always used in statement position (parsed via
  // the same generic ParseExpression()-then-';' path as any other
  // statement, ParserStmt.cpp's ParseDeferStmt()) -- its own "value" is
  // never read by anything, same as return/break/continue alongside it.
  setType(&Node, TurfVoid());
}
