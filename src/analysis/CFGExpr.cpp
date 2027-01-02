/**
 * @file CFGExpr.cpp
 * @brief The control flow inside a statement: CFGBuilder's FlowBlocks.
 * @details CFG.cpp splits a function at its statements. This file splits each
 * statement where the generated code branches: `&&`, `||`, a ternary, `try`,
 * `recover` and `compare`, with the pending `defer`s at every exit. The order
 * of evaluation and the shape are Codegen's; a change to one of those
 * codegen() functions belongs here too. The two levels are described in CFG.h.
 *
 * @copyright Copyright (c) 2026 TurfLang contributors. Licensed under the
 * Apache License.
 */

#include "analysis/CFG.h"
#include "frontend/AST.h"
#include "frontend/ASTChildWalker.h"
#include "sema/Decisions.h"
#include <algorithm>

namespace {

// Whether evaluating a node branches by itself.
template <typename Node> bool branches(const Node &) { return false; }
bool branches(const BinaryExprAST &E) { return E.getOp() == TOK_AND || E.getOp() == TOK_OR; }
bool branches(const IfExprAST &) { return true; }
bool branches(const TryExprAST &) { return true; }
bool branches(const RecoverExprAST &) { return true; }
bool branches(const CompareExprAST &) { return true; }

// Collects the nodes of a statement that branch, or hold an operand that does.
// Most statements have none, and are then one step.
class EveryBranch : public ASTChildWalker {
  std::unordered_set<const ExprAST *> &Found;
  bool Branches = false;

public:
  explicit EveryBranch(std::unordered_set<const ExprAST *> &Found) : Found(Found) {}

#define TURF_NOTE_BRANCH(Name, Class)                                          \
  void visit##Name(Class &N) override {                                        \
    const bool Outside = Branches;                                             \
    Branches = branches(N);                                                    \
    ASTChildWalker::visit##Name(N);                                            \
    if (Branches)                                                              \
      Found.insert(&N);                                                        \
    Branches |= Outside;                                                       \
  }
  TURF_AST_NODE_LIST(TURF_NOTE_BRANCH)
#undef TURF_NOTE_BRANCH
};
class BranchFinder : public EveryBranch {
public:
  using EveryBranch::EveryBranch;
  // Not evaluated as part of the statement: a `recover ... run { }` block is
  // built as statements, a deferred one at the exits.
  void visitBlock(BlockExprAST &) override {}
  void visitDefer(DeferExprAST &) override {}
  void visitFuncDef(FuncDefExprAST &) override {}
};

// The parts of a node, in source order.
class Parts : public ASTChildWalker {
  bool AtRoot = true;

public:
  std::vector<ExprAST *> Found;
#define TURF_COLLECT_PART(Name, Class)                                         \
  void visit##Name(Class &N) override {                                        \
    if (!AtRoot) {                                                             \
      Found.push_back(&N);                                                     \
      return;                                                                  \
    }                                                                          \
    AtRoot = false;                                                            \
    ASTChildWalker::visit##Name(N);                                            \
  }
  TURF_AST_NODE_LIST(TURF_COLLECT_PART)
#undef TURF_COLLECT_PART
};

std::vector<ExprAST *> partsOf(const ExprAST *E) {
  Parts P;
  const_cast<ExprAST *>(E)->accept(P);
  return std::move(P.Found);
}

// Whether a pattern matches every value, so its header tests nothing.
bool alwaysMatches(const ExprAST *Pattern) {
  if (dynamic_cast<const WildcardPatternExprAST *>(Pattern) ||
      dynamic_cast<const BindingPatternExprAST *>(Pattern))
    return true;
  const auto All = [](const std::vector<ExprAST *> &Subs, bool Any) {
    for (const ExprAST *Sub : Subs)
      if (alwaysMatches(Sub) == Any)
        return Any;
    return !Any;
  };
  if (dynamic_cast<const StructPatternExprAST *>(Pattern))
    return All(partsOf(Pattern), /*Any=*/false);
  if (dynamic_cast<const OrPatternExprAST *>(Pattern))
    return All(partsOf(Pattern), /*Any=*/true);
  return false;
}

// Whether a deferred statement has statements or blocks of its own.
bool isControlFlow(const ExprAST *E) {
  return dynamic_cast<const BlockExprAST *>(E) || dynamic_cast<const UnsafeBlockExprAST *>(E) ||
         dynamic_cast<const IfExprAST *>(E) || dynamic_cast<const WhileExprAST *>(E) ||
         dynamic_cast<const DoWhileExprAST *>(E) || dynamic_cast<const ForExprAST *>(E) ||
         dynamic_cast<const ForEachExprAST *>(E) || dynamic_cast<const CompareExprAST *>(E);
}

} // namespace

// ── Joining blocks ──────────────────────────────────────────────────────────

FlowBlock *CFGBuilder::flowBlock(const char *Part) {
  CurrentCFG->FlowBlocks.push_back(std::make_unique<FlowBlock>(Host, Part));
  return CurrentCFG->FlowBlocks.back().get();
}

void CFGBuilder::flowEdge(FlowBlock *From, FlowBlock *To) {
  From->Successors.push_back(To);
  To->Predecessors.push_back(From);
}

void CFGBuilder::decide(FlowBlock *From, FlowBlock::Branch Kind, const ExprAST *Tested) {
  From->Kind = Kind;
  From->Tested = Tested;
}

void CFGBuilder::link(TurfBasicBlock *From, TurfBasicBlock *To) {
  if (!From || !To)
    return;
  if (From->Region == To->Region)
    CurrentCFG->addEdge(From, To);
  else
    leave(From, To);
  flowEdge(From->FlowEnd, To->FlowEntry);
}

void CFGBuilder::leave(TurfBasicBlock *From, TurfBasicBlock *To) {
  while (From->Region && From->Region != To->Region)
    From = From->Region->Host;
  auto &Out = From->InnerSuccessors;
  if (std::find(Out.begin(), Out.end(), To) != Out.end())
    return;
  Out.push_back(To);
  To->InnerPredecessors.push_back(From);
}

// ── Evaluating an expression ────────────────────────────────────────────────

void CFGBuilder::evaluateIn(TurfBasicBlock *BB, ExprAST *E) {
  if (!E)
    return;
  Host = BB;
  Flow = BB->FlowEnd;
  Evaluating = E;
  findBranches(E);
  evaluate(E);
  BB->FlowEnd = Flow;
}

void CFGBuilder::findBranches(const ExprAST *E) {
  if (!E)
    return;
  BranchFinder Finder(Branching);
  const_cast<ExprAST *>(E)->accept(Finder);
}

void CFGBuilder::operand(const ExprAST *E) {
  if (!E)
    return;
  evaluate(const_cast<ExprAST *>(E));
  CurrentCFG->OwnSteps.insert(E);
}

// `a[i && j].f = v` evaluates the index before it writes; `a` and `.f` are not
// read, and belong to the assignment's own step.
void CFGBuilder::place(const ExprAST *E) {
  if (const auto *Field = dynamic_cast<const FieldAccessExprAST *>(E)) {
    place(Field->getBase());
  } else if (const auto *Element = dynamic_cast<const ArrayAccessExprAST *>(E)) {
    place(Element->getBase());
    operand(Element->getIndex());
  } else if (E && !dynamic_cast<const VariableExprAST *>(E)) {
    operand(E);
  }
}

void CFGBuilder::evaluate(ExprAST *E) {
  if (!Branching.count(E)) {
    Flow->Steps.push_back(E);
    return;
  }
  // The operands, in the order Codegen evaluates them, then E.
  if (auto *B = dynamic_cast<BinaryExprAST *>(E); B && branches(*B)) {
    evaluateLogical(*B);
  } else if (auto *If = dynamic_cast<IfExprAST *>(E)) {
    evaluateTernary(*If);
  } else if (auto *Try = dynamic_cast<TryExprAST *>(E)) {
    evaluateTry(*Try);
  } else if (auto *Recover = dynamic_cast<RecoverExprAST *>(E)) {
    evaluateRecover(*Recover);
  } else if (auto *Cmp = dynamic_cast<CompareExprAST *>(E)) {
    evaluateCompare(*Cmp);
  } else if (auto *A = dynamic_cast<AssignmentExprAST *>(E)) {
    operand(A->getRHS());
    if (Branching.count(A->getLHS()))
      place(A->getLHS());
  } else if (auto *CA = dynamic_cast<CompoundAssignmentExprAST *>(E)) {
    operand(CA->getRHS());
    if (Branching.count(CA->getLHS()))
      place(CA->getLHS());
  } else if (auto *P = dynamic_cast<PostfixExprAST *>(E)) {
    place(P->getOperand());
  } else if (auto *AO = dynamic_cast<AddressOfExprAST *>(E)) {
    place(AO->getOperand());
  } else if (auto *Call = dynamic_cast<FuncCallExprAST *>(E)) {
    if (Branching.count(Call->getCallee())) // else a name, read by the call
      operand(Call->getCallee());
    for (const auto &Arg : Call->getArgs())
      operand(Arg.get());
  } else {
    for (const ExprAST *Part : partsOf(E))
      operand(Part);
  }
  Flow->Steps.push_back(E);
}

// BinaryExprAST::codegen(): the right operand runs only when the left one did
// not decide the result.
void CFGBuilder::evaluateLogical(BinaryExprAST &E) {
  const bool And = E.getOp() == TOK_AND;
  operand(E.getLHS());
  FlowBlock *Left = Flow;
  FlowBlock *Rhs = flowBlock(And ? "and.rhs" : "or.rhs");
  FlowBlock *Merge = flowBlock(And ? "and.merge" : "or.merge");
  flowEdge(Left, And ? Rhs : Merge);
  flowEdge(Left, And ? Merge : Rhs);
  decide(Left, FlowBlock::Branch::Condition, E.getLHS());
  Flow = Rhs;
  operand(E.getRHS());
  flowEdge(Flow, Merge);
  Flow = Merge;
}

// IfExprAST::codegen(), the form that gives a value: `c give a otherwise b`.
void CFGBuilder::evaluateTernary(IfExprAST &E) {
  std::vector<FlowBlock *> Ends;
  for (const auto &Branch : E.getBranches()) {
    operand(Branch.Cond.get());
    FlowBlock *Then = flowBlock("then"), *Else = flowBlock("else");
    flowEdge(Flow, Then);
    flowEdge(Flow, Else);
    decide(Flow, FlowBlock::Branch::Condition, Branch.Cond.get());
    Flow = Then;
    operand(Branch.Body.get());
    Ends.push_back(Flow);
    Flow = Else;
  }
  operand(E.getElse());
  Ends.push_back(Flow);
  Flow = flowBlock("ifcont");
  for (FlowBlock *End : Ends)
    flowEdge(End, Flow);
}

// TryExprAST::codegen(): on an error every pending `defer` runs, and the
// function returns it (INV-ERR-1).
void CFGBuilder::evaluateTry(TryExprAST &E) {
  operand(E.getOperand());
  FlowBlock *Ok = flowBlock("try.ok"), *Fail = flowBlock("try.fail");
  flowEdge(Flow, Ok);
  flowEdge(Flow, Fail);
  decide(Flow, FlowBlock::Branch::Success, E.getOperand());
  Flow = Fail;
  std::vector<ExprAST *> Pending;
  for (size_t S = DeferScopes.size(); S > RegionDeferDepth; --S)
    Pending.insert(Pending.end(), DeferScopes[S - 1].rbegin(), DeferScopes[S - 1].rend());
  if (!Pending.empty())
    CurrentCFG->TryExits[Evaluating] = {E.getLoc(), std::move(Pending)};
  runDeferred(0);
  flowEdge(Flow, CurrentCFG->getExitBlock()->FlowEntry);
  leave(Host, CurrentCFG->getExitBlock());
  Flow = Ok;
}

// RecoverExprAST::codegen()
void CFGBuilder::evaluateRecover(RecoverExprAST &E) {
  operand(E.getWrapped());
  FlowBlock *Ok = flowBlock("recover.ok"), *Fail = flowBlock("recover.fail");
  FlowBlock *Merge = flowBlock("recover.merge");
  flowEdge(Flow, Ok);
  flowEdge(Flow, Fail);
  decide(Flow, FlowBlock::Branch::Success, E.getWrapped());
  flowEdge(Ok, Merge);
  Flow = Fail;
  if (E.getBlock())
    CurrentCFG->OwnSteps.insert(E.getBlock()); // its statements are steps
  if (E.getKind() == RecoverKind::Produce) {
    operand(E.getProduceExpr());
  } else if (auto Built = RunBlocks.find(&E); Built != RunBlocks.end()) {
    flowEdge(Fail, Built->second.Entry->FlowEntry);
    Flow = Built->second.End;
  } else if (E.getBlock()) {
    Flow = buildRegion(&E, "recover.run", E.getBlock());
  }
  if (Flow)
    flowEdge(Flow, Merge);
  Flow = Merge;
}

std::vector<FlowBlock *> CFGBuilder::evaluateHeader(const ExprAST *Pattern, const ExprAST *Guard,
                                                    FlowBlock *Arm) {
  std::vector<FlowBlock *> Fails;
  operand(Pattern);
  if (!alwaysMatches(Pattern)) {
    decide(Flow, FlowBlock::Branch::Match, Pattern);
    Fails.push_back(Flow);
  }
  if (Guard) {
    if (!Fails.empty()) {
      FlowBlock *Matched = flowBlock("compare.guard");
      flowEdge(Flow, Matched);
      Flow = Matched;
    }
    operand(Guard);
    decide(Flow, FlowBlock::Branch::Condition, Guard);
    Fails.push_back(Flow);
  }
  flowEdge(Flow, Arm);
  return Fails;
}

// CompareExprAST::codegenPatterns() for a `compare` used as a value: its arms
// are expressions. visitCompare() builds the form whose arms are statements.
void CFGBuilder::evaluateCompare(CompareExprAST &E) {
  operand(E.getSubject());
  std::vector<FlowBlock *> Fails{Flow}, Ends;
  const auto FailTo = [&](FlowBlock *To) {
    for (FlowBlock *From : Fails)
      flowEdge(From, To);
  };
  for (const auto &Arm : E.getArms()) {
    FlowBlock *Body = flowBlock("compare.arm");
    for (size_t K = 0; K < Arm.Values.size(); ++K) {
      FlowBlock *Test = flowBlock("compare.test");
      FailTo(Test);
      Flow = Test;
      Fails = evaluateHeader(Arm.Values[K].get(),
                             K < Arm.Guards.size() ? Arm.Guards[K].get() : nullptr, Body);
    }
    Flow = Body;
    operand(Arm.Body.get());
    Ends.push_back(Flow);
  }
  // The arms cover every value (E093), so the last header has nowhere to fail to.
  Flow = flowBlock("compare.end");
  for (FlowBlock *End : Ends)
    flowEdge(End, Flow);
}

// ── Statements inside an expression, or at an exit ──────────────────────────

FlowBlock *CFGBuilder::buildRegion(const ExprAST *Of, const char *Name,
                                   ExprAST *Body) {
  TurfBasicBlock *const SavedBlock = CurrentBlock;
  CFGRegion *const SavedRegion = Region;
  const size_t SavedDepth = RegionDeferDepth;
  TurfBasicBlock *const SavedHost = Host;
  const ExprAST *const SavedStatement = Evaluating;
  const SourceLocation SavedLoc = LastTerminatorLoc;
  const std::string SavedWord = LastTerminatorWord;

  CurrentCFG->Regions.push_back(std::make_unique<CFGRegion>());
  Region = CurrentCFG->Regions.back().get();
  Region->Host = Host;
  Region->Deferred = InDeferred;
  CurrentCFG->RegionOf[Of] = Region;
  RegionDeferDepth = DeferScopes.size();
  CurrentBlock = createBlock(Name);
  flowEdge(Flow, CurrentBlock->FlowEntry);
  visitExpr(Body);
  FlowBlock *End =
      CurrentBlock && !CurrentBlock->hasExplicitTerminator() ? CurrentBlock->FlowEnd : nullptr;

  CurrentBlock = SavedBlock;
  Region = SavedRegion;
  RegionDeferDepth = SavedDepth;
  Host = SavedHost;
  Evaluating = SavedStatement;
  LastTerminatorLoc = SavedLoc;
  LastTerminatorWord = SavedWord;
  return End;
}

// FlushPendingDefers(): each exit has its own copy of a deferred statement.
void CFGBuilder::runDeferred(size_t Depth) {
  std::vector<ExprAST *> Runs;
  for (size_t S = DeferScopes.size(); S > Depth; --S)
    Runs.insert(Runs.end(), DeferScopes[S - 1].rbegin(), DeferScopes[S - 1].rend());
  if (Runs.empty())
    return;
  // Nothing is pending inside a deferred statement but what it defers itself.
  std::vector<std::vector<ExprAST *>> Pending;
  std::swap(Pending, DeferScopes);
  const size_t SavedDepth = std::exchange(LoopDeferDepth, 0);
  const bool SavedDeferred = std::exchange(InDeferred, true);
  for (ExprAST *Run : Runs) {
    if (isControlFlow(Run)) {
      Flow = buildRegion(Run, "defer", Run);
      if (!Flow) // it never ends, and what follows is not reached
        Flow = flowBlock("defer.end");
      continue;
    }
    findBranches(Run);
    evaluate(Run);
  }
  InDeferred = SavedDeferred;
  LoopDeferDepth = SavedDepth;
  std::swap(Pending, DeferScopes);
}
