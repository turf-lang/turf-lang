/**
 * @file CFG.cpp
 * @brief Control Flow Graph construction and analysis.
 * @details Implements TurfBasicBlock, CFG, and CFGBuilder to model the control
 * flow of TurfLang programs. Provides reachability analysis, dead code
 * detection, and return path validation.
 *
 * @author a2ys
 * @author AaravTandon24
 * @author Karan
 *
 * @copyright Copyright (c) 2026 TurfLang contributors. Licensed under the
 * Apache License.
 * @version 1.0.0
 * @date 2026-05-25
 */

#include "analysis/CFG.h"
#include "sema/Decisions.h"
#include "analysis/AnalysisFacts.h"
#include "frontend/AST.h"
#include "frontend/ASTChildWalker.h"
#include "diagnostics/Errors.h"
#include <optional>
#include <algorithm>
#include <functional>
#include <iostream>
#include <queue>
#include <set>
#include <unordered_map>

// Global CFG storage
std::vector<std::unique_ptr<CFG>> GlobalCFGs;
void ClearGlobalCFGs() { GlobalCFGs.clear(); }

/**
 * @brief Creates a new basic block within the CFG.
 *
 * @param Name The debugging name of the basic block (e.g., "entry", "if.then").
 * @param In The region the block belongs to, null for the function itself.
 * @return TurfBasicBlock* A pointer to the newly created basic block.
 */
TurfBasicBlock *CFG::createBlock(std::string Name, CFGRegion *In) {
  auto BB = std::make_unique<TurfBasicBlock>(NextID++, std::move(Name));
  TurfBasicBlock *Ptr = BB.get();
  FlowBlocks.push_back(std::make_unique<FlowBlock>(Ptr, nullptr));
  Ptr->FlowEntry = Ptr->FlowEnd = FlowBlocks.back().get();
  Ptr->Region = In;
  if (In)
    In->Blocks.push_back(Ptr);
  (In ? RegionBlocks : Blocks).push_back(std::move(BB));
  return Ptr;
}

void CFG::addEdge(TurfBasicBlock *From, TurfBasicBlock *To) {
  if (!From || !To)
    return;
  From->addSuccessor(To);
  To->addPredecessor(From);
}

void CFG::computeReachability() {
  // Reset all blocks to unreachable
  for (auto &BB : Blocks) {
    BB->setReachable(false);
  }

  if (!EntryBlock)
    return;

  // BFS from entry block
  std::queue<TurfBasicBlock *> Worklist;
  Worklist.push(EntryBlock);
  EntryBlock->setReachable(true);

  while (!Worklist.empty()) {
    TurfBasicBlock *Current = Worklist.front();
    Worklist.pop();

    for (TurfBasicBlock *Successor : Current->getAllSuccessors()) {
      if (!Successor->isReachable()) {
        Successor->setReachable(true);
        Worklist.push(Successor);
      }
    }
  }
}

std::vector<TurfBasicBlock *> CFG::getUnreachableBlocks() const {
  std::vector<TurfBasicBlock *> Unreachable;
  for (auto &BB : Blocks) {
    // Skip the virtual exit block
    if (BB.get() == ExitBlock)
      continue;
    if (!BB->isReachable() && !BB->isEmpty()) {
      Unreachable.push_back(BB.get());
    }
  }
  return Unreachable;
}

bool CFG::allPathsReturn() const {
  if (!EntryBlock || !ExitBlock)
    return false;

  // Check if the exit block has any incoming edges from non-return terminators
  // A proper return means all paths that reach exit have explicit return
  // statements
  for (TurfBasicBlock *Pred : ExitBlock->getPredecessors()) {
    if (Pred->isReachable() &&
        Pred->getTerminator() != TerminatorKind::Return) {
      // Found a path to exit that doesn't end with explicit return
      return false;
    }
  }

  return true;
}

std::vector<TurfBasicBlock *> CFG::getDeadBranches() const {
  std::vector<TurfBasicBlock *> Dead;

  for (auto &BB : Blocks) {
    if (!BB->isReachable() && BB.get() != ExitBlock) {
      Dead.push_back(BB.get());
    }
  }

  return Dead;
}

/**
 * @brief Computes the cyclomatic complexity of this function's CFG.
 *
 * Uses the standard formula M = E - N + 2P where:
 *   E = total directed edges (sum of each block's successor count)
 *   N = total nodes (number of basic blocks)
 *   P = 1 (a single-function CFG is one connected component)
 *
 * Values above 15 are considered too complex for comfortable reading,
 * testing, and maintenance. The CFG includes the virtual exit block and its
 * incoming edges (from every return path), so the count is faithful to the
 * actual control-flow structure — no special-casing of the exit block needed.
 */
int CFG::calculateCyclomaticComplexity() const {
  int E = 0, N = static_cast<int>(Blocks.size());
  for (const auto &Block : Blocks)
    E += static_cast<int>(Block->getSuccessors().size());
  return E - N + 2;
}

/**
 * @brief Returns true when the CFG contains a loop with no reachable exit.
 *
 * Uses Tarjan's SCC algorithm on the reachable sub-graph. A Strongly
 * Connected Component with ≥ 2 blocks (or one block with a self-edge) that
 * has NO outgoing edge to any block outside the SCC is an unbreakable loop.
 *
 * This is strictly more correct than path-based back-edge detection because:
 *
 * 1. Nested break: `while true { while true { break; } }` — the inner break
 *    exits to inner.end, but inner.end → outer.cond keeps everything in the
 *    same SCC. The SCC has no outside edge → correctly warns.
 *
 * 2. Branching inside while true: `while true { if true { continue; } }` —
 *    path-based detection excludes if.end from the cycle when the back-edge
 *    is found through if.then, creating a spurious "outside successor". In
 *    the SCC view both if.then and if.end loop back into outer.cond, so they
 *    all belong to the same SCC → correctly warns.
 *
 * 3. Normal while(cond): the condition block always has an edge to while.end
 *    (a different SCC), so the SCC containing the loop IS NOT closed and the
 *    check correctly does not warn.
 *
 * Only reachable blocks are considered; unreachable loops cannot execute.
 */
bool CFG::hasUnbreakableLoop() const {
  if (!EntryBlock)
    return false;

  int Counter = 0;
  std::unordered_map<TurfBasicBlock *, int> DiscIdx; // Tarjan discovery index
  std::unordered_map<TurfBasicBlock *, int> LowLink;  // lowest reachable index
  std::unordered_map<TurfBasicBlock *, bool> OnStack;
  std::vector<TurfBasicBlock *> Stack;
  bool Found = false; // set to true as soon as an unbreakable SCC is found

  // Iterative early-exit: once Found is true, all recursive calls return
  // immediately without inspecting further blocks.
  std::function<void(TurfBasicBlock *)> Tarjan = [&](TurfBasicBlock *V) {
    if (Found)
      return;
    DiscIdx[V] = LowLink[V] = Counter++;
    Stack.push_back(V);
    OnStack[V] = true;

    for (TurfBasicBlock *W : V->getAllSuccessors()) {
      if (Found || !W || !W->isReachable())
        continue;
      if (!DiscIdx.count(W)) {
        Tarjan(W);
        LowLink[V] = std::min(LowLink[V], LowLink[W]);
      } else if (OnStack[W]) {
        LowLink[V] = std::min(LowLink[V], DiscIdx[W]);
      }
    }

    // V is the root of an SCC when its low-link equals its discovery index.
    if (LowLink[V] == DiscIdx[V]) {
      std::set<TurfBasicBlock *> SCC;
      TurfBasicBlock *W;
      do {
        W = Stack.back();
        Stack.pop_back();
        OnStack[W] = false;
        SCC.insert(W);
      } while (W != V);

      // A single-block SCC with no self-loop is just a straight-line node —
      // not a loop at all. Skip it.
      if (SCC.size() == 1) {
        TurfBasicBlock *Sole = *SCC.begin();
        bool SelfLoop = false;
        for (TurfBasicBlock *S : Sole->getAllSuccessors())
          if (S == Sole) {
            SelfLoop = true;
            break;
          }
        if (!SelfLoop)
          return;
      }

      // Check whether the SCC has any exit edge to a block outside itself.
      // If it does, the loop has a reachable exit path and is not unbreakable.
      for (TurfBasicBlock *BB : SCC) {
        for (TurfBasicBlock *S : BB->getAllSuccessors()) {
          if (S && S->isReachable() && !SCC.count(S))
            return; // exit edge found — loop can terminate
        }
      }
      Found = true; // closed SCC — loop can never exit
    }
  };

  for (const auto &BlockPtr : Blocks) {
    TurfBasicBlock *BB = BlockPtr.get();
    if (BB->isReachable() && !DiscIdx.count(BB))
      Tarjan(BB);
    if (Found)
      return true;
  }
  return false;
}

// Whether a statement of BB holds a FuncCallExprAST for which IsTarget is
// true, looking through the expression shapes a call can sit in.
static bool blockCallsAny(const TurfBasicBlock *BB,
                          const std::function<bool(const FuncCallExprAST *)> &IsTarget) {
  for (const ExprAST *Stmt : BB->getStatements()) {
    std::function<bool(const ExprAST *)> scan = [&](const ExprAST *E) -> bool {
      if (!E) return false;
      if (const auto *Call = dynamic_cast<const FuncCallExprAST *>(E)) {
        if (IsTarget(Call)) return true;
        for (const auto &Arg : Call->getArgs())
          if (scan(Arg.get())) return true;
      }
      if (const auto *B = dynamic_cast<const BinaryExprAST *>(E))
        return scan(B->getLHS()) || scan(B->getRHS());
      if (const auto *U = dynamic_cast<const UnaryExprAST *>(E))
        return scan(U->getOperand());
      if (const auto *T = dynamic_cast<const TryExprAST *>(E))
        return scan(T->getOperand());
      if (const auto *R = dynamic_cast<const ReturnExprAST *>(E))
        return scan(R->getVal());
      if (const auto *V = dynamic_cast<const VarDeclExprAST *>(E))
        return scan(V->getInitializer());
      if (const auto *A = dynamic_cast<const AssignmentExprAST *>(E))
        return scan(A->getLHS()) || scan(A->getRHS());
      return false;
    };
    if (scan(Stmt)) return true;
  }
  return false;
}

// Helper (file-scope, anonymous namespace): returns true if the given block
// contains at least one direct call to the function identified by
// (FuncName, MangledFuncName). When MangledFuncName is non-empty and the
// call has a ResolvedCallTarget, identity is decided by mangled name
// (mangledName() encodes the parameter types, so it uniquely identifies one
// overload) -- NOT by FuncName alone, which two different overloads of the
// same base name (e.g. `assert(cond)` and `assert(cond, msg)`) both share.
// Comparing only by base name previously made `assert(cond: bool) { return
// assert(cond, msg); }` look like infinite self-recursion, when it's really
// a call to a completely different, non-recursive sibling overload — the
// exact delegation-to-a-wider-overload shape io.tr's print/printline never
// happens to use, but a minimal assert() library naturally does.
static bool blockContainsSelfCall(const TurfBasicBlock *BB,
                                  const std::string &FuncName,
                                  const std::string &MangledFuncName) {
  for (const ExprAST *Stmt : BB->getStatements()) {
    // Walk the statement tree looking for FuncCallExprAST nodes whose
    // resolved target matches FuncName.
    std::function<bool(const ExprAST *)> scan = [&](const ExprAST *E) -> bool {
      if (!E) return false;
      if (const auto *Call = dynamic_cast<const FuncCallExprAST *>(E)) {
        // Primary: use ResolvedCallTarget (set by TypeChecker). Prefer
        // mangled-name identity when we have one to compare against;
        // otherwise fall back to the old base-name-only comparison (still
        // correct for any non-overloaded function, and preserves behavior
        // for any caller that didn't supply a mangled name). Whichever
        // branch runs, ResolvedCallTarget is authoritative -- this call is
        // NOT allowed to fall through to the bare-name fallback below, or a
        // resolved call to a different overload (the exact case this whole
        // function exists to get right) would still get caught by that
        // fallback's bare name check and produce the same false positive
        // all over again.
        bool IsSelfCall = false;
        if (sem::resolvedCallTarget(*Call)) {
          IsSelfCall = !MangledFuncName.empty()
              ? (sem::resolvedCallTarget(*Call)->mangledName() == MangledFuncName)
              : (sem::resolvedCallTarget(*Call)->BaseName == FuncName);
        } else if (const auto *Var =
                       dynamic_cast<const VariableExprAST *>(Call->getCallee())) {
          // Fallback: no resolved target at all -- match by bare callee name.
          IsSelfCall = (Var->getName() == FuncName);
        }
        if (IsSelfCall) return true;
        // Also check args for nested self-calls (e.g. foo(foo(x)))
        for (const auto &Arg : Call->getArgs())
          if (scan(Arg.get())) return true;
      }
      // Recurse into binary/unary/return/vardecl/assignment nodes
      if (const auto *B = dynamic_cast<const BinaryExprAST *>(E))
        return scan(B->getLHS()) || scan(B->getRHS());
      if (const auto *U = dynamic_cast<const UnaryExprAST *>(E))
        return scan(U->getOperand());
      if (const auto *T = dynamic_cast<const TryExprAST *>(E))
        return scan(T->getOperand()); // LEC-004: `return try f(n - 1);` calls f
      if (const auto *R = dynamic_cast<const ReturnExprAST *>(E))
        return scan(R->getVal());
      if (const auto *V = dynamic_cast<const VarDeclExprAST *>(E))
        return scan(V->getInitializer());
      if (const auto *A = dynamic_cast<const AssignmentExprAST *>(E))
        return scan(A->getLHS()) || scan(A->getRHS());
      return false;
    };
    if (scan(Stmt)) return true;
  }
  return false;
}

// CFG Phase 2 (Issue #186): Returns true when every path from EntryBlock
// to ExitBlock passes through a self-call block.
//
// Algorithm: DFS from EntryBlock. If we reach ExitBlock on a path that
// did NOT pass through any self-call block → a base case exists → return false.
// If all DFS paths to ExitBlock contained at least one self-call → return true.
//
// `Visited` prevents infinite traversal of back-edges (loop cycles).
// We do NOT use `Visited` to prune paths early — a block can be entered on
// multiple paths with different `hasSelfCall` prefix states — instead we use
// a per-path `OnPath` set.
bool CFG::allPathsRecurse() const {
  if (!EntryBlock || !ExitBlock) return false;

  // Pre-compute which blocks contain a self-call.
  std::unordered_set<const TurfBasicBlock *> SelfCallBlocks;
  for (const auto &BB : Blocks) {
    if (blockContainsSelfCall(BB.get(), FunctionName, MangledFunctionName))
      SelfCallBlocks.insert(BB.get());
  }
  return allPathsThrough(SelfCallBlocks);
}

std::unordered_set<const TurfBasicBlock *> CFG::selfCallBlocks() const {
  std::unordered_set<const TurfBasicBlock *> Out;
  for (const auto &BB : Blocks)
    if (blockContainsSelfCall(BB.get(), FunctionName, MangledFunctionName))
      Out.insert(BB.get());
  return Out;
}

bool CFG::allPathsRecurseWithout(const std::set<Edge> &Dead) const {
  if (!EntryBlock || !ExitBlock) return false;
  return allPathsThrough(selfCallBlocks(), Dead);
}

std::unordered_set<const TurfBasicBlock *> CFG::blocksReachingExitWithoutSelfCall() const {
  std::unordered_set<const TurfBasicBlock *> Out;
  if (!ExitBlock) return Out;
  const auto Self = selfCallBlocks();
  std::vector<const TurfBasicBlock *> Work{ExitBlock};
  Out.insert(ExitBlock);
  while (!Work.empty()) {
    const TurfBasicBlock *B = Work.back();
    Work.pop_back();
    for (const TurfBasicBlock *P : B->getPredecessors())
      if (!Self.count(P) && Out.insert(P).second)
        Work.push_back(P);
  }
  return Out;
}

std::vector<std::string> CFG::calledFunctions() const {
  std::vector<std::string> Out;
  for (const auto &BB : Blocks)
    blockCallsAny(BB.get(), [&](const FuncCallExprAST *Call) {
      if (sem::resolvedCallTarget(*Call))
        Out.push_back(sem::resolvedCallTarget(*Call)->mangledName());
      return false; // see every call
    });
  return Out;
}

bool CFG::allPathsCallAnyOf(const std::unordered_set<std::string> &Targets) const {
  if (!EntryBlock || !ExitBlock) return false;
  std::unordered_set<const TurfBasicBlock *> CallBlocks;
  for (const auto &BB : Blocks)
    if (blockCallsAny(BB.get(), [&](const FuncCallExprAST *Call) {
          return sem::resolvedCallTarget(*Call) &&
                 Targets.count(sem::resolvedCallTarget(*Call)->mangledName());
        }))
      CallBlocks.insert(BB.get());
  return allPathsThrough(CallBlocks);
}

bool CFG::allPathsThrough(const std::unordered_set<const TurfBasicBlock *> &SelfCallBlocks,
                          const std::set<Edge> &Dead) const {
  // If there are no self-call blocks at all, it's not recursive.
  if (SelfCallBlocks.empty()) return false;

  // DFS: returns true if ALL paths from `current` to ExitBlock pass through
  // a self-call. `seenSelfCall` tracks whether the current path so far has
  // seen a self-call. `OnPath` is the per-path visited set (prevents cycles).
  std::function<bool(const TurfBasicBlock *, bool,
                     std::unordered_set<const TurfBasicBlock *> &)>
      dfs = [&](const TurfBasicBlock *Cur, bool SeenSelfCall,
                std::unordered_set<const TurfBasicBlock *> &OnPath) -> bool {
    bool CurHasSelf = SelfCallBlocks.count(Cur) > 0;
    bool NowSeen = SeenSelfCall || CurHasSelf;

    if (Cur == ExitBlock) {
      // This path reached the exit: does it pass through a self-call?
      return NowSeen;
    }

    if (OnPath.count(Cur)) {
      // Back-edge (cycle in CFG): treat as "this path recurses" to avoid
      // falsely claiming a loop provides a base case.
      return true;
    }

    const auto &Succs = Cur->getSuccessors();
    if (Succs.empty()) {
      // Dead-end that isn't ExitBlock: not a valid return path. Skip.
      return true;
    }

    OnPath.insert(Cur);
    for (const TurfBasicBlock *Succ : Succs) {
      if (Dead.count({Cur, Succ}))
        continue;
      std::unordered_set<const TurfBasicBlock *> ChildPath = OnPath;
      if (!dfs(Succ, NowSeen, ChildPath)) {
        return false; // Found a base-case path — not all paths recurse
      }
    }
    return true; // All successor paths recurse
  };

  std::unordered_set<const TurfBasicBlock *> OnPath;
  return dfs(EntryBlock, false, OnPath);
}

void CFG::reportFlowDiagnostics() const {
  // Report unreachable code
  auto Unreachable = getUnreachableBlocks();
  for (TurfBasicBlock *BB : Unreachable) {
    if (!BB->getStatements().empty()) {
      // Report on first statement in unreachable block. Anchored at the
      // block's own TERMINATOR location, not the first statement's --
      // ExprAST has no virtual getLoc() (every concrete node type defines
      // its own, non-polymorphically), so there is no generic way to pull a
      // location off an arbitrary statement here. This mirrors
      // StatementAfterTerminatorError's own precedent immediately above in
      // the pipeline (CFGBuilder::visitExpr(), anchored at the terminator's
      // location rather than the unreachable statement's) rather than
      // inventing new AST-wide dispatch for it. Still a real position
      // inside the unreachable block itself, since the terminator is one of
      // that block's own statements.
      UnreachableBlockWarning(BB->getTerminatorLoc(), FunctionName,
                              BB->getName())
          .warn();
    }
  }

  // Report missing return paths - ERROR for non-void functions, ignore for void
  if (!ReturnType->isVoid() && !allPathsReturn()) {
    MissingReturnError(FuncLoc, FunctionName).raise();
  }

  // Report dead branches
  auto Dead = getDeadBranches();
  for (TurfBasicBlock *BB : Dead) {
    if (BB->getTerminator() == TerminatorKind::Branch) {
      DeadBranchWarning(BB->getTerminatorLoc(), FunctionName).warn();
    }
  }
}

void CFG::print() const {
  std::cout << "CFG for function '" << FunctionName << "':\n";
  std::cout << "  Entry: " << (EntryBlock ? EntryBlock->getName() : "none")
            << "\n";
  std::cout << "  Exit: " << (ExitBlock ? ExitBlock->getName() : "none")
            << "\n";
  std::cout << "  Blocks:\n";

  for (auto &BB : Blocks) {
    std::cout << "    BB" << BB->getID() << " (" << BB->getName() << ")";
    std::cout << " [" << (BB->isReachable() ? "reachable" : "unreachable")
              << "]";
    std::cout << " - " << BB->getStatements().size() << " statements\n";

    if (!BB->getPredecessors().empty()) {
      std::cout << "      Predecessors: ";
      for (TurfBasicBlock *Pred : BB->getPredecessors()) {
        std::cout << "BB" << Pred->getID() << " ";
      }
      std::cout << "\n";
    }

    if (!BB->getSuccessors().empty()) {
      std::cout << "      Successors: ";
      for (TurfBasicBlock *Succ : BB->getSuccessors()) {
        std::cout << "BB" << Succ->getID() << " ";
      }
      std::cout << "\n";
    }

    const char *TermStr = "none";
    switch (BB->getTerminator()) {
    case TerminatorKind::Return:
      TermStr = "return";
      break;
    case TerminatorKind::Break:
      TermStr = "break";
      break;
    case TerminatorKind::Continue:
      TermStr = "continue";
      break;
    case TerminatorKind::Branch:
      TermStr = "branch";
      break;
    case TerminatorKind::Unconditional:
      TermStr = "jump";
      break;
    case TerminatorKind::None:
      TermStr = "fallthrough";
      break;
    }
    std::cout << "      Terminator: " << TermStr << "\n";
  }
  std::cout << "\n";
}

/**
 * @brief Constructs a Control Flow Graph from an Abstract Syntax Tree.
 *
 * Visits the function body AST recursively to build a graph of basic blocks
 * connected by control flow edges (branches, loops, returns).
 *
 * @param FunctionName The name of the function being analyzed.
 * @param ReturnType The declared return type of the function.
 * @param Body The root AST node of the function body.
 * @return std::unique_ptr<CFG> The completed Control Flow Graph.
 */
std::unique_ptr<CFG> CFGBuilder::buildCFG(const std::string &FunctionName,
                                          TurfTypePtr ReturnType,
                                          ExprAST *Body,
                                          SourceLocation FuncLoc,
                                          const std::string &MangledFunctionName) {
  auto CFGPtr = std::make_unique<CFG>(FunctionName, std::move(ReturnType), FuncLoc,
                                      MangledFunctionName);
  CurrentCFG = CFGPtr.get();
  DeferScopes.clear();
  LoopDeferDepth = 0;

  // Create entry and exit blocks
  TurfBasicBlock *Entry = CurrentCFG->createBlock("entry");
  TurfBasicBlock *Exit = CurrentCFG->createBlock("exit");
  CurrentCFG->setEntryBlock(Entry);
  CurrentCFG->setExitBlock(Exit);

  // Start building from entry
  setInsertPoint(Entry);

  // Visit the function body
  visitExpr(Body);

  // If current block doesn't have a terminator, link to exit
  if (CurrentBlock && !CurrentBlock->hasExplicitTerminator()) {
    link(CurrentBlock, Exit);
  }

  // Compute reachability
  CurrentCFG->computeReachability();

  return CFGPtr;
}

TurfBasicBlock *CFGBuilder::createBlock(std::string Name) {
  return CurrentCFG->createBlock(std::move(Name), Region);
}

void CFGBuilder::finishBlock(TerminatorKind Kind, SourceLocation Loc) {
  if (CurrentBlock) {
    CurrentBlock->setTerminator(Kind, Loc);
  }
}

void CFGBuilder::visitExpr(ExprAST *E) {
  if (!E)
    return;

  // Check if current block already has an explicit terminator or is null
  // If so, statements after it are unreachable - report error immediately
  if (!CurrentBlock || CurrentBlock->hasExplicitTerminator()) {
    if (Region) { // reported by the pass that analyses the region, or not at all
      if (!Region->Unreachable)
        Region->Unreachable = {LastTerminatorLoc, LastTerminatorWord};
      return;
    }
    // Report the error using the location of the last terminator we encountered
    StatementAfterTerminatorError(LastTerminatorLoc, LastTerminatorWord)
        .raise();
    return;
  }

  // Determine expression type and dispatch
  if (dynamic_cast<BlockExprAST *>(E)) {
    visitBlock(E);
  } else if (auto *Unsafe = dynamic_cast<UnsafeBlockExprAST *>(E)) {
    // `unsafe { }` (issue #238) is a pure lexical gate, not a new
    // control-flow construct (see its own AST doc comment, ASTStmt.h) --
    // for CFG/return-path-analysis purposes it's completely transparent:
    // delegate straight to its Body (always a BlockExprAST, from
    // ParseUnsafeExpr()) exactly as if the `unsafe { }` wrapper weren't
    // there. Without this case, a `return` statement lexically inside an
    // `unsafe { }` block was invisible to this analysis (UnsafeBlockExprAST
    // doesn't dynamic_cast to any of the other handled kinds, so it fell
    // into the "regular statement" branch below and was never recursed
    // into), producing a false "doesn't always return" diagnostic on any
    // function whose only return happened to be wrapped in `unsafe { }`.
    visitBlock(Unsafe->getBodyMut());
  } else if (dynamic_cast<IfExprAST *>(E)) {
    visitIf(E);
  } else if (dynamic_cast<WhileExprAST *>(E)) {
    visitWhile(E);
  } else if (dynamic_cast<DoWhileExprAST *>(E)) {
    visitDoWhile(E);
  } else if (dynamic_cast<ForExprAST *>(E)) {
    visitFor(E);
  } else if (dynamic_cast<ForEachExprAST *>(E)) {
    visitForEach(E);
  } else if (dynamic_cast<CompareExprAST *>(E)) {
    visitCompare(E);
  } else if (dynamic_cast<ReturnExprAST *>(E)) {
    visitReturn(E);
  } else if (dynamic_cast<BreakExprAST *>(E)) {
    visitBreak(E);
  } else if (dynamic_cast<ContinueExprAST *>(E)) {
    visitContinue(E);
  } else {
    // Regular statement - add to current block. A `defer` stays where it is
    // written for every pass but EscapePass, LivenessAnalysisPass and
    // NullabilityPass, and its statement is also recorded to run at each exit of the enclosing scope (owner decision
    // 2026-10-12: `p = heap(n); defer p = &n; return p;` was a false E086,
    // the return value being computed before the defer runs).
    if (auto *D = dynamic_cast<DeferExprAST *>(E))
      if (!DeferScopes.empty() && D->getStmt())
        DeferScopes.back().push_back(D->getStmt());
    branchToRecoverBlocks(E);
    if (dynamic_cast<DeferExprAST *>(E))
      CurrentBlock->addStatement(E); // runs at the exits, not here
    else
      addEvaluated(CurrentBlock, E);
  }
}

namespace {

// The `recover ... run { }` blocks a statement evaluates itself: not one
// inside another such block (built with that block) and not one under a
// `defer` (its statement runs at the scope's exits, outside this CFG
// position).
class RecoverBlockFinder : public ASTChildWalker {
public:
  std::vector<RecoverExprAST *> Found;
  void visitRecoverExpr(RecoverExprAST &Node) override {
    visitChild(Node.getWrapped());
    visitChild(Node.getProduceExpr());
    if (Node.getBlock())
      Found.push_back(&Node);
  }
  void visitDefer(DeferExprAST &) override {}
};

} // namespace

// `mut v = g(x) recover run { B };` is a branch: g fails and B runs, or the
// statement completes. B is built as ordinary blocks, so a loop, `return`,
// `break` or `continue` inside it has its edges, and every pass sees B's
// statements once, on the path where they run. The branch is placed before
// the statement: on B's path nothing the statement defines is assigned yet
// (`v = g() recover run { use(v); ... }` reads the old v). What the wrapped
// call reads is read on the statement's path, from the same state. Between
// FlowBlocks the branch is where it really is, after the wrapped call
// (evaluateRecover()).
void CFGBuilder::branchToRecoverBlocks(ExprAST *Stmt) {
  if (dynamic_cast<DeferExprAST *>(Stmt))
    return;
  RecoverBlockFinder Finder;
  Stmt->accept(Finder);
  if (Finder.Found.empty())
    return;
  TurfBasicBlock *Pre = CurrentBlock;
  TurfBasicBlock *Ok = createBlock("recover.ok");
  Ok->FlowEntry->Part = "recover.call"; // the call is still to come here
  link(Pre, Ok);
  for (RecoverExprAST *R : Finder.Found) {
    // One in a region is marked when that region is analysed: the passes
    // before that one still walk the statement the region is in.
    if (Region)
      Region->RecoverBlocks.push_back(R->getNodeID());
    else
      markRecoverBlockInCFG(R->getNodeID());
    TurfBasicBlock *Run = createBlock("recover.run");
    Run->FailedStatement = Stmt;
    CurrentCFG->addEdge(Pre, Run);
    setInsertPoint(Run);
    visitExpr(R->getBlock());
    // A run block diverges (E066); an analysis that goes on past that error
    // lets it fall through to the statement.
    const bool GoesOn = CurrentBlock && !CurrentBlock->hasExplicitTerminator();
    if (GoesOn)
      CurrentCFG->addEdge(CurrentBlock, Ok);
    RunBlocks[R] = {Run, GoesOn ? CurrentBlock->FlowEnd : nullptr};
  }
  Pre->setTerminator(TerminatorKind::Unconditional, Finder.Found.front()->getLoc());
  setInsertPoint(Ok);
}

void CFGBuilder::emitDeferredRuns(size_t Depth) {
  if (!CurrentBlock)
    return;
  for (size_t S = DeferScopes.size(); S > Depth; --S)
    for (auto It = DeferScopes[S - 1].rbegin(); It != DeferScopes[S - 1].rend(); ++It)
      if (S > RegionDeferDepth)
        CurrentBlock->addDeferredRun(*It);
      else
        CurrentBlock->OuterDeferredRuns.push_back(*It);
  Host = CurrentBlock;
  Flow = CurrentBlock->FlowEnd;
  runDeferred(Depth);
  CurrentBlock->FlowEnd = Flow;
}

void CFGBuilder::visitBlock(ExprAST *E) {
  auto *Block = dynamic_cast<BlockExprAST *>(E);
  if (!Block)
    return;

  DeferScopes.emplace_back();
  // Visit each statement in the block sequentially
  for (const auto &Expr : Block->getExpressions()) {
    visitExpr(Expr.get());
    // Continue processing all statements - visitExpr will handle unreachable
    // code
  }
  // Falling off the end of the block runs its defers.
  if (CurrentBlock && !CurrentBlock->hasExplicitTerminator())
    emitDeferredRuns(DeferScopes.size() - 1);
  DeferScopes.pop_back();
}

void CFGBuilder::visitIf(ExprAST *E) {
  auto *If = dynamic_cast<IfExprAST *>(E);
  if (!If)
    return;

  TurfBasicBlock *IfEntry = CurrentBlock;
  TurfBasicBlock *MergeBB = createBlock("if.end");

  const auto &Branches = If->getBranches();
  bool AllTerminate = true;

  TurfBasicBlock *CurrentCondBlock = IfEntry;

  for (size_t i = 0; i < Branches.size(); ++i) {
    TurfBasicBlock *ThenBB = createBlock(i == 0 ? "if.then" : "elseif.then");
    TurfBasicBlock *NextBB =
        (i + 1 < Branches.size())
            ? createBlock("elseif.cond")
            : (If->getElseBody() ? createBlock("if.else") : MergeBB);

    // Add the condition expression as a statement so the DAP can detect
    // reads of uninitialized variables used as if/elseif conditions.
    if (Branches[i].Cond)
      addEvaluated(CurrentCondBlock, Branches[i].Cond.get());

    link(CurrentCondBlock, ThenBB);
    link(CurrentCondBlock, NextBB);
    decide(CurrentCondBlock->FlowEnd, FlowBlock::Branch::Condition, Branches[i].Cond.get());
    CurrentCondBlock->setTerminator(TerminatorKind::Branch, Branches[i].Loc);
    if (Branches[i].Cond) {
      CurrentCondBlock->BranchCond = Branches[i].Cond.get();
      CurrentCondBlock->TrueSucc = ThenBB;
      CurrentCondBlock->FalseSucc = NextBB;
    }

    // Build then/elseif body
    setInsertPoint(ThenBB);
    visitExpr(Branches[i].Body.get());
    if (CurrentBlock && !CurrentBlock->hasExplicitTerminator()) {
      link(CurrentBlock, MergeBB);
    } else {
      // This branch terminates (return/break/continue)
    }

    bool BranchTerminates =
        !CurrentBlock || CurrentBlock->hasExplicitTerminator();
    if (!BranchTerminates)
      AllTerminate = false;

    CurrentCondBlock = NextBB;
  }

  // Handle else
  if (If->getElseBody()) {
    setInsertPoint(CurrentCondBlock); // This is the else block
    visitExpr(If->getElseBody());
    bool ElseTerminates =
        !CurrentBlock || CurrentBlock->hasExplicitTerminator();
    if (!ElseTerminates) {
      link(CurrentBlock, MergeBB);
      AllTerminate = false;
    }
  } else {
    // No else: the last NextBB is already MergeBB
    AllTerminate = false; // no else means the "fall-through" path exists
  }

  if (AllTerminate) {
    setInsertPoint(nullptr);
  } else {
    setInsertPoint(MergeBB);
  }
}

/**
 * @brief Model a `compare { matches ...: ... done ... otherwise: ... }`
 *        construct's control flow, mirroring visitIf()'s per-branch/merge
 *        structure.
 *
 * Before this existed, CompareExprAST had no case in visitExpr()'s dispatch
 * at all, so it fell into the generic "regular statement, add to current
 * block" branch -- an opaque, non-terminating statement as far as the CFG
 * was concerned, regardless of what was actually inside it. This produced a
 * confirmed, reproducible FALSE "missing return" error for a function whose
 * ENTIRE body is one exhaustive `compare` with a `return` in every arm and
 * no trailing return statement.
 *
 * `compare` is NEVER treated as a hard CFG terminator by itself, even when
 * every arm (and `otherwise`, if present) provably terminates -- i.e.
 * `AllTerminate` is always false here, unlike visitIf()'s equivalent logic.
 * Two earlier, more "precise" versions of this function were tried and both
 * had to be walked back:
 *   1. Treating a verified-exhaustive enum compare (`Cmp->SubjectIsEnum`,
 *      which TypeChecker only sets once every variant is covered) as
 *      unconditionally terminating when there's no `otherwise`.
 *   2. Treating ANY compare where every arm AND an explicit `otherwise`
 *      both terminate as unconditionally terminating.
 * Both are logically sound reasoning, but BOTH broke a widely-used,
 * clearly intentional idiom throughout this codebase's own test suite: a
 * compare that already covers every case (via exhaustive enum matching or
 * an explicit `otherwise`) with a `return` in every arm, immediately
 * followed by a redundant "belt and suspenders" trailing `return` that's
 * never actually reachable. Treating the compare as a hard terminator
 * turned that trailing return into a hard "unreachable code" error --
 * confirmed to break at least 7 existing tests each time. Since the
 * codebase clearly prefers "always allow a trailing statement after
 * compare" over precise unreachable-code detection for this construct,
 * this stays maximally conservative: entering/exiting via break/continue/
 * return *inside* an arm is still modeled correctly (so code INSIDE later
 * arms, or after an if-with-break inside an arm, etc., is unaffected), but
 * the compare's own arms/otherwise never influence whether code AFTER the
 * whole compare block is considered reachable.
 *
 * `Cmp->SubjectIsEnum` DOES still matter for one thing: whether the "no
 * arm matched" fallthrough EDGE itself is added when there's no explicit
 * `otherwise` (see below). That edge doesn't affect reachability -- nothing
 * downstream treats it specially for that purpose -- but it DOES feed into
 * DefiniteAssignmentPass's dataflow, which computes "is X assigned here" as
 * the intersection of "assigned at end" across every predecessor of a
 * block. Adding that edge unconditionally (regardless of exhaustiveness)
 * was also tried and reverted: a spurious edge representing "no arm ran at
 * all" is a predecessor where nothing is assigned, which drags the
 * intersection down to "unassigned" even when every real arm assigns the
 * same variable -- producing a false "used before it has a value" error
 * for a variable genuinely assigned on every reachable path through an
 * exhaustive compare. So: the edge is omitted when `SubjectIsEnum` is true
 * (TypeChecker already guarantees every variant is covered by some arm),
 * added whenever it's false and there's no `otherwise`.
 */
void CFGBuilder::visitCompare(ExprAST *E) {
  auto *Cmp = dynamic_cast<CompareExprAST *>(E);
  if (!Cmp)
    return;

  TurfBasicBlock *CmpEntry = CurrentBlock;
  TurfBasicBlock *MergeBB = createBlock("compare.end");

  // Add the subject expression as a statement so the DAP can detect reads
  // of uninitialized variables used as the compare subject.
  if (Cmp->getSubject())
    addEvaluated(CmpEntry, const_cast<ExprAST *>(Cmp->getSubject()));

  // LEC-003 (FREEZE.md §6.17): arms are tried in SOURCE ORDER and the first
  // header that matches wins, so the graph is a chain, not the old fan-out
  // from the subject to every arm. Each `matches` header is its own test
  // block holding what that header reads and defines -- a value pattern's
  // expression, a struct pattern's bindings (definitions, on the edge into
  // the arm), then its guard LAST, so a guard is a real two-way branch whose
  // true edge (successor 0, into the arm body) NullabilityPass narrows
  // through, exactly like an `if` condition. Every header of an arm reaches
  // the same body block, which is how stacked headers share one body.
  //
  //   Prev --fail--> test(arm0,h0) --match--> body0
  //   test(arm0,h0) --fail--> test(arm0,h1) --match--> body0 ...
  //   last test --fail--> otherwise | end (unless the compare is exhaustive)
  //
  // `Prev` is the block whose FAIL edge leads to the next test. The match edge
  // is added before the fail edge, so successor 0 is always the match.
  //
  // Between FlowBlocks a header with a guard has two ways to fail, before the
  // guard and after it (evaluateHeader()): FailsFrom holds where Prev's leave.
  TurfBasicBlock *Prev = CmpEntry;
  CmpEntry->setTerminator(TerminatorKind::Unconditional, Cmp->getLoc());
  bool PrevIsRealTest = false;
  std::vector<FlowBlock *> FailsFrom{CmpEntry->FlowEnd};
  auto FailTo = [&](TurfBasicBlock *To) {
    CurrentCFG->addEdge(Prev, To);
    for (FlowBlock *From : FailsFrom)
      flowEdge(From, To->FlowEntry);
  };

  for (const auto &Arm : Cmp->getArms()) {
    TurfBasicBlock *ArmBodyBB = createBlock("compare.arm");

    for (size_t K = 0; K < Arm.Values.size(); ++K) {
      TurfBasicBlock *TestBB = createBlock("compare.test");
      FailTo(TestBB); // Prev's fail edge (or the entry's only one)
      if (PrevIsRealTest)
        Prev->setTerminator(TerminatorKind::Branch, Cmp->getLoc());

      TestBB->addStatement(Arm.Values[K].get());
      if (K < Arm.Guards.size() && Arm.Guards[K])
        TestBB->addStatement(Arm.Guards[K].get());
      CurrentCFG->addEdge(TestBB, ArmBodyBB); // the match edge: successor 0 once a fail edge follows
      const ExprAST *Guard = K < Arm.Guards.size() ? Arm.Guards[K].get() : nullptr;
      findBranches(Arm.Values[K].get());
      findBranches(Guard);
      Host = TestBB;
      Flow = TestBB->FlowEnd;
      FailsFrom = evaluateHeader(Arm.Values[K].get(), Guard, ArmBodyBB->FlowEntry);
      TestBB->FlowEnd = Flow;
      TestBB->setTerminator(TerminatorKind::Unconditional, Cmp->getLoc());

      Prev = TestBB;
      PrevIsRealTest = true;
    }

    setInsertPoint(ArmBodyBB);
    visitExpr(Arm.Body.get());
    if (CurrentBlock && !CurrentBlock->hasExplicitTerminator())
      link(CurrentBlock, MergeBB);
  }

  // Where a failed last header goes. The fail edge of a test was appended AFTER
  // its match edge, which is the order NullabilityPass reads as (true, false).
  auto linkFail = [&](TurfBasicBlock *To) {
    FailTo(To);
    if (PrevIsRealTest)
      Prev->setTerminator(TerminatorKind::Branch, Cmp->getLoc());
  };

  if (Cmp->getOtherBody()) {
    TurfBasicBlock *OtherBB = createBlock("compare.otherwise");
    linkFail(OtherBB);

    setInsertPoint(OtherBB);
    visitExpr(Cmp->getOtherBodyMut());
    if (CurrentBlock && !CurrentBlock->hasExplicitTerminator())
      link(CurrentBlock, MergeBB);
  } else if (!sem::fact(*Cmp, SemanticModel::Fact::Exhaustive)) {
    // No `otherwise`, and the TypeChecker could not prove the arms cover every
    // value (an enum/bool with every value listed, or an unguarded header
    // that matches everything -- see its exhaustiveness step): "nothing
    // matched" is genuinely possible and reaches MergeBB without running any
    // arm.
    //
    // Deliberately NOT added for a proven-exhaustive compare: doing so
    // unconditionally was tried and reverted -- it doesn't affect
    // reachability/unreachable-code detection (see this function's doc
    // comment, `setInsertPoint(MergeBB)` runs either way below), but it DOES
    // corrupt DefiniteAssignmentPass's dataflow: that pass computes "is X
    // assigned at this point" as the INTERSECTION of "assigned at end" across
    // every predecessor block, and a spurious edge to MergeBB from the last
    // test -- with no arm having run -- is a predecessor where nothing is
    // assigned. That drags the intersection down to "unassigned" even when
    // every real arm assigns the same variable, producing a false "used
    // before it has a value" error for a variable that's genuinely assigned
    // on every reachable path through an exhaustive compare.
    linkFail(MergeBB);
  }
  // else: proven exhaustive, no `otherwise` -- the last test has no fail edge;
  // MergeBB's only predecessors are the arms themselves (or none, if every arm
  // terminates -- in which case MergeBB is simply unreachable, which is fine:
  // see this function's doc comment for why unreachable trailing code is never
  // flagged as an error for this construct anyway).

  // See this function's doc comment: `compare` never counts as a hard
  // terminator on its own, so execution always continues from MergeBB,
  // regardless of whether every arm/otherwise happened to terminate.
  setInsertPoint(MergeBB);
}

void CFGBuilder::visitWhile(ExprAST *E) {
  auto *While = dynamic_cast<WhileExprAST *>(E);
  if (!While)
    return;

  TurfBasicBlock *WhileEntry = CurrentBlock;

  // Create blocks
  TurfBasicBlock *CondBB = createBlock("while.cond");
  TurfBasicBlock *BodyBB = createBlock("while.body");
  TurfBasicBlock *ExitBB = createBlock("while.end");

  // Entry jumps to condition
  link(WhileEntry, CondBB);
  WhileEntry->setTerminator(TerminatorKind::Unconditional, While->getLoc());

  // Condition branches to body or exit
  // Add the condition expression as a statement so the DAP can detect reads
  // of uninitialized variables used as while-loop conditions.
  if (While->getCond())
    addEvaluated(CondBB, const_cast<ExprAST *>(While->getCond()));
  link(CondBB, BodyBB);

  // Detect `while true`: a literal BoolExprAST(true) condition means the
  // false-exit branch from the cond block can never be taken at runtime.
  // Omitting the cond→exit edge makes the cycle structurally closed — no
  // outside-cycle successor — which is exactly the signal hasUnbreakableLoop()
  // needs to distinguish `while true` from `while (cond)`. For normal
  // while(cond) loops the cond→exit edge remains and hasUnbreakableLoop()
  // condition (2) silences them.
  bool IsLiteralTrue = false;
  if (const auto *BoolCond = dynamic_cast<const BoolExprAST *>(While->getCond()))
    IsLiteralTrue = BoolCond->getVal();

  CondBB->BranchCond = While->getCond();
  CondBB->TrueSucc = BodyBB;
  CondBB->FalseSucc = IsLiteralTrue ? nullptr : ExitBB;
  if (!IsLiteralTrue) {
    link(CondBB, ExitBB);
    decide(CondBB->FlowEnd, FlowBlock::Branch::Condition, While->getCond());
    CondBB->setTerminator(TerminatorKind::Branch, While->getLoc());
  } else {
    // while(true): cond only reaches the body; there is no reachable exit
    // from the condition itself. Mark Unconditional so downstream analyses
    // don't treat this like a normal conditional branch.
    CondBB->setTerminator(TerminatorKind::Unconditional, While->getLoc());
  }

  // Save loop targets for break/continue
  TurfBasicBlock *SavedBreak = LoopBreakTarget;
  TurfBasicBlock *SavedContinue = LoopContinueTarget;
  LoopBreakTarget = ExitBB;
  LoopContinueTarget = CondBB;

  // Build body
  setInsertPoint(BodyBB);
  if (While->getBody()) {
    size_t SavedDeferDepth = LoopDeferDepth;
    LoopDeferDepth = DeferScopes.size();
    visitExpr(While->getBody());
    LoopDeferDepth = SavedDeferDepth;
  }
  // Loop back to condition if no explicit terminator
  if (CurrentBlock && !CurrentBlock->hasExplicitTerminator()) {
    link(CurrentBlock, CondBB);
  }

  // Restore loop targets
  LoopBreakTarget = SavedBreak;
  LoopContinueTarget = SavedContinue;

  // Continue from exit (while.end is unreachable for while(true) when there
  // is no break/return, but we still set the insert point so that any code
  // textually following the loop is modelled correctly in the CFG — it will
  // simply end up in an unreachable block, which is fine and correct).
  setInsertPoint(ExitBB);
}

void CFGBuilder::visitDoWhile(ExprAST *E) {
  auto *DoWhile = dynamic_cast<DoWhileExprAST *>(E);
  if (!DoWhile)
    return;

  TurfBasicBlock *DoWhileEntry = CurrentBlock;

  // Create blocks
  TurfBasicBlock *BodyBB = createBlock("dowhile.body");
  TurfBasicBlock *CondBB = createBlock("dowhile.cond");
  TurfBasicBlock *ExitBB = createBlock("dowhile.end");

  // Entry jumps straight into the body — no condition check on first entry,
  // unlike while's entry->cond edge.
  link(DoWhileEntry, BodyBB);
  DoWhileEntry->setTerminator(TerminatorKind::Unconditional, DoWhile->getLoc());

  // Save loop targets for break/continue: continue re-checks the condition,
  // break exits the loop, same convention as visitWhile.
  TurfBasicBlock *SavedBreak = LoopBreakTarget;
  TurfBasicBlock *SavedContinue = LoopContinueTarget;
  LoopBreakTarget = ExitBB;
  LoopContinueTarget = CondBB;

  // Build body
  setInsertPoint(BodyBB);
  if (DoWhile->getBody()) {
    size_t SavedDeferDepth = LoopDeferDepth;
    LoopDeferDepth = DeferScopes.size();
    visitExpr(DoWhile->getBody());
    LoopDeferDepth = SavedDeferDepth;
  }
  // Fall through to the condition check if no explicit terminator
  if (CurrentBlock && !CurrentBlock->hasExplicitTerminator()) {
    link(CurrentBlock, CondBB);
  }

  // Restore loop targets
  LoopBreakTarget = SavedBreak;
  LoopContinueTarget = SavedContinue;

  // Condition branches back to the body or out to exit.
  // Add the condition expression as a statement so the DAP can detect reads
  // of uninitialized variables used as do-while conditions.
  if (DoWhile->getCond())
    addEvaluated(CondBB, const_cast<ExprAST *>(DoWhile->getCond()));
  link(CondBB, BodyBB);

  // Detect `do { } while(true)`: same literal-true special case as visitWhile
  // — omitting the cond→exit edge makes the cycle structurally closed, which
  // is what hasUnbreakableLoop() needs to flag it as unbreakable.
  bool IsLiteralTrue = false;
  if (const auto *BoolCond = dynamic_cast<const BoolExprAST *>(DoWhile->getCond()))
    IsLiteralTrue = BoolCond->getVal();

  CondBB->BranchCond = DoWhile->getCond();
  CondBB->TrueSucc = BodyBB;
  CondBB->FalseSucc = IsLiteralTrue ? nullptr : ExitBB;
  if (!IsLiteralTrue) {
    link(CondBB, ExitBB);
    decide(CondBB->FlowEnd, FlowBlock::Branch::Condition, DoWhile->getCond());
    CondBB->setTerminator(TerminatorKind::Branch, DoWhile->getLoc());
  } else {
    CondBB->setTerminator(TerminatorKind::Unconditional, DoWhile->getLoc());
  }

  // Continue from exit
  setInsertPoint(ExitBB);
}

void CFGBuilder::visitFor(ExprAST *E) {
  auto *For = dynamic_cast<ForExprAST *>(E);
  if (!For)
    return;

  TurfBasicBlock *ForEntry = CurrentBlock;

  // Create blocks
  TurfBasicBlock *CondBB = createBlock("for.cond");
  TurfBasicBlock *BodyBB = createBlock("for.body");
  TurfBasicBlock *StepBB = createBlock("for.step");
  TurfBasicBlock *ExitBB = createBlock("for.end");

  // Entry jumps to condition. The bounds are evaluated once, before the loop,
  // and that is where their FlowBlocks are; the statements below list them in
  // for.cond.
  evaluateIn(ForEntry, const_cast<ExprAST *>(For->getStart()));
  evaluateIn(ForEntry, const_cast<ExprAST *>(For->getEnd()));
  link(ForEntry, CondBB);
  ForEntry->setTerminator(TerminatorKind::Unconditional, SourceLocation{});

  // Condition branches to body or exit
  // Add start/end expressions as statements in for.cond so the DAP can detect
  // reads of uninitialized range variables.
  if (For->getStart())
    CondBB->addStatement(const_cast<ExprAST *>(For->getStart()));
  if (For->getEnd())
    CondBB->addStatement(const_cast<ExprAST *>(For->getEnd()));
  link(CondBB, BodyBB);
  link(CondBB, ExitBB);
  decide(CondBB->FlowEnd, FlowBlock::Branch::Loop, nullptr);
  CondBB->setTerminator(TerminatorKind::Branch, SourceLocation{});
  CondBB->ForTest = For;
  CondBB->TrueSucc = BodyBB;
  CondBB->FalseSucc = ExitBB;
  StepBB->ForStep = For;
  evaluateIn(StepBB, const_cast<ExprAST *>(For->getStep()));

  // Save loop targets for break/continue
  TurfBasicBlock *SavedBreak = LoopBreakTarget;
  TurfBasicBlock *SavedContinue = LoopContinueTarget;
  LoopBreakTarget = ExitBB;
  LoopContinueTarget = StepBB; // continue in for-loop goes to step, not cond

  // Build body
  setInsertPoint(BodyBB);
  if (For->getBody()) {
    size_t SavedDeferDepth = LoopDeferDepth;
    LoopDeferDepth = DeferScopes.size();
    visitExpr(For->getBody());
    LoopDeferDepth = SavedDeferDepth;
  }
  // Fall through to step if no explicit terminator
  if (CurrentBlock && !CurrentBlock->hasExplicitTerminator()) {
    link(CurrentBlock, StepBB);
  }

  // Step block loops back to condition
  link(StepBB, CondBB);
  StepBB->setTerminator(TerminatorKind::Unconditional, SourceLocation{});

  // Restore loop targets
  LoopBreakTarget = SavedBreak;
  LoopContinueTarget = SavedContinue;

  // Continue from exit
  setInsertPoint(ExitBB);
}

void CFGBuilder::visitForEach(ExprAST *E) {
  auto *ForEach = dynamic_cast<ForEachExprAST *>(E);
  if (!ForEach)
    return;

  TurfBasicBlock *ForEachEntry = CurrentBlock;

  // Create blocks
  TurfBasicBlock *CondBB = createBlock("foreach.cond");
  TurfBasicBlock *BodyBB = createBlock("foreach.body");
  TurfBasicBlock *StepBB = createBlock("foreach.step");
  TurfBasicBlock *ExitBB = createBlock("foreach.end");
  ForEachEntry->ForEachEntered = ForEach;
  BodyBB->ForEachBound = ForEach;

  // Entry jumps to condition. Like a range's bounds, the iterable is evaluated
  // once, before the loop.
  evaluateIn(ForEachEntry, const_cast<ExprAST *>(ForEach->getIterable()));
  link(ForEachEntry, CondBB);
  ForEachEntry->setTerminator(TerminatorKind::Unconditional, SourceLocation{});

  // Condition branches to body or exit. Add the iterable expression as a
  // statement in foreach.cond so the DAP can detect reads of uninitialized
  // variables in it -- mirrors visitFor()'s identical Start/End treatment.
  if (ForEach->getIterable())
    CondBB->addStatement(const_cast<ExprAST *>(ForEach->getIterable()));
  link(CondBB, BodyBB);
  link(CondBB, ExitBB);
  decide(CondBB->FlowEnd, FlowBlock::Branch::Loop, nullptr);
  CondBB->setTerminator(TerminatorKind::Branch, SourceLocation{});

  // Save loop targets for break/continue
  TurfBasicBlock *SavedBreak = LoopBreakTarget;
  TurfBasicBlock *SavedContinue = LoopContinueTarget;
  LoopBreakTarget = ExitBB;
  LoopContinueTarget = StepBB; // continue in for-each goes to step, not cond

  // Build body
  setInsertPoint(BodyBB);
  if (ForEach->getBody()) {
    size_t SavedDeferDepth = LoopDeferDepth;
    LoopDeferDepth = DeferScopes.size();
    visitExpr(ForEach->getBody());
    LoopDeferDepth = SavedDeferDepth;
  }
  // Fall through to step if no explicit terminator
  if (CurrentBlock && !CurrentBlock->hasExplicitTerminator()) {
    link(CurrentBlock, StepBB);
  }

  // Step block loops back to condition
  link(StepBB, CondBB);
  StepBB->setTerminator(TerminatorKind::Unconditional, SourceLocation{});

  // Restore loop targets
  LoopBreakTarget = SavedBreak;
  LoopContinueTarget = SavedContinue;

  // Continue from exit
  setInsertPoint(ExitBB);
}

void CFGBuilder::visitReturn(ExprAST *E) {
  auto *Ret = dynamic_cast<ReturnExprAST *>(E);
  if (!Ret || !CurrentBlock)
    return;

  branchToRecoverBlocks(Ret);
  addEvaluated(CurrentBlock, Ret);
  // After the value is computed, every enclosing scope's defers run.
  emitDeferredRuns(0);
  LastTerminatorLoc = Ret->getLoc();
  LastTerminatorWord = "return";
  CurrentBlock->setTerminator(TerminatorKind::Return, LastTerminatorLoc);

  // Link to exit block
  link(CurrentBlock, CurrentCFG->getExitBlock());

  // No further statements in this block
  CurrentBlock = nullptr;
}

void CFGBuilder::visitBreak(ExprAST *E) {
  auto *Brk = dynamic_cast<BreakExprAST *>(E);
  if (!Brk || !CurrentBlock)
    return;

  // One in a region with no loop around it leaves the function (Codegen reports it).
  TurfBasicBlock *Target = LoopBreakTarget ? LoopBreakTarget : Region ? CurrentCFG->getExitBlock() : nullptr;
  if (!Target) {
    ControlFlowError(Brk->getLoc(), "I cannot use `break` outside of a loop.",
                     "Move the `break` into the loop it should leave, or remove it.")
        .raise();
    return;
  }

  emitDeferredRuns(LoopDeferDepth); // the loop body's scopes, then jump
  addEvaluated(CurrentBlock, Brk);
  LastTerminatorLoc = Brk->getLoc();
  LastTerminatorWord = "break";
  CurrentBlock->setTerminator(TerminatorKind::Break, LastTerminatorLoc);
  link(CurrentBlock, Target);

  // No further statements in this block
  CurrentBlock = nullptr;
}

void CFGBuilder::visitContinue(ExprAST *E) {
  auto *Cont = dynamic_cast<ContinueExprAST *>(E);
  if (!Cont || !CurrentBlock)
    return;

  // One in a region with no loop around it leaves the function (Codegen reports it).
  TurfBasicBlock *Target = LoopContinueTarget ? LoopContinueTarget : Region ? CurrentCFG->getExitBlock() : nullptr;
  if (!Target) {
    ControlFlowError(Cont->getLoc(), "I cannot use `continue` outside of a loop.",
                     "Move the `continue` into the loop whose next round it should start, "
                     "or remove it.")
        .raise();
    return;
  }

  emitDeferredRuns(LoopDeferDepth);
  addEvaluated(CurrentBlock, Cont);
  LastTerminatorLoc = Cont->getLoc();
  LastTerminatorWord = "continue";
  CurrentBlock->setTerminator(TerminatorKind::Continue, LastTerminatorLoc);
  link(CurrentBlock, Target);

  // No further statements in this block
  CurrentBlock = nullptr;
}
