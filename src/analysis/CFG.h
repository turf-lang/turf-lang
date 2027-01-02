#ifndef CFG_H
#define CFG_H

#include "frontend/Lexer.h"
#include "sema/Types.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Forward declarations
class ExprAST;
class BinaryExprAST;
class CompareExprAST;
class ForEachExprAST;
class ForExprAST;
class FuncCallExprAST;
class IfExprAST;
class RecoverExprAST;
class TryExprAST;
class TurfBasicBlock;
struct CFGRegion;

// Unique identifier for each basic block
using BlockID = size_t;

// Terminator type for a basic block
enum class TerminatorKind {
  None,         // No explicit terminator (fallthrough)
  Return,       // return statement
  Break,        // break statement
  Continue,     // continue statement
  Branch,       // Conditional branch (if)
  Unconditional // Unconditional jump (end of then/else, loop body)
};

// The graph has two levels, built together by CFGBuilder and owned by one CFG:
//
//   - TurfBasicBlock, a run of whole statements. An `if`, a loop or a
//     `compare` splits it; `a && b` or a `try` inside a statement does not.
//   - FlowBlock, a basic block of the code that is emitted. Every
//     TurfBasicBlock is made of one or more of them, and they are joined
//     by the edges the program really takes: `&&`, `||`, a ternary, `try`,
//     `recover` and `compare` branch, a `try` that fails runs the pending
//     `defer`s and leaves the function, and a `defer` runs at each exit.
//
// A pass that looks at whole statements reads the first. One that asks what
// holds at a point inside an expression needs the second.

// A basic block as the generated code has it (Codegen's own block names).
class FlowBlock {
public:
  // What decides between two successors. Successors[0] is the one taken when
  // the condition is true, the call succeeded, the pattern matched, or the loop
  // goes round again.
  enum class Branch { None, Condition, Success, Match, Loop };

  FlowBlock(const TurfBasicBlock *Host, const char *Part) : Host(Host), Part(Part) {}

  const TurfBasicBlock *getHost() const { return Host; }
  // "and.rhs"; the name of the TurfBasicBlock for the first of its blocks.
  std::string getName() const;
  // What is evaluated here, in order. An operand evaluated before its
  // statement branches is listed on its own, in the block where that
  // happens, and the expression it belongs to is listed where its value is
  // complete: `x = a && f(b);` is [a] -> [f(b)] -> [a && f(b), x = ...]. A walk
  // over a step stops at an operand that has a step of its own
  // (CFG::hasOwnStep()), or it would see that operand twice.
  const std::vector<ExprAST *> &getSteps() const { return Steps; }
  const std::vector<FlowBlock *> &getPredecessors() const { return Predecessors; }
  const std::vector<FlowBlock *> &getSuccessors() const { return Successors; }
  Branch getBranch() const { return Successors.size() == 2 ? Kind : Branch::None; }
  // The condition, the call or the pattern a two-way branch tests.
  const ExprAST *getTested() const { return Tested; }

private:
  friend class CFG;
  friend class CFGBuilder;
  const TurfBasicBlock *Host;
  const char *Part; // null for the first block of Host, named like it
  std::vector<ExprAST *> Steps;
  std::vector<FlowBlock *> Predecessors, Successors;
  Branch Kind = Branch::None;
  const ExprAST *Tested = nullptr;
};

// Represents a single block of statements in the control flow graph:
// a maximal sequence of statements with:
// - Single entry point (at the beginning)
// - No branches between two statements except at the end
class TurfBasicBlock {
private:
  BlockID ID;       // Unique identifier
  std::string Name; // Human-readable name (e.g., "entry", "if.then")
  std::vector<ExprAST *> Statements; // Statements in this block (non-owning)
  // Statements plus, interleaved where they run, each `defer`'s statement at
  // the exits of its scope (CFGBuilder's DeferScopes). Read by EscapePass,
  // LivenessAnalysisPass and NullabilityPass; every other pass still sees a
  // `defer` where it is written.
  std::vector<ExprAST *> StatementsWithDeferredRuns;
  std::vector<TurfBasicBlock *> Predecessors; // Blocks that can jump here
  std::vector<TurfBasicBlock *> Successors;   // Blocks this can jump to
  TerminatorKind Terminator;                  // How this block ends
  SourceLocation TerminatorLoc; // Location of terminator statement
  bool IsReachable;             // Whether this block is reachable from entry

public:
  // What the value-range analysis (ValueRange.cpp) needs to narrow a value
  // on an edge. A block ending in an `if`/`else if`/`while`/`do while` test
  // holds that test as its last statement and records it here, with the
  // successor taken when it is true and the one taken when it is false (null
  // for a `while true`). A range `for` records itself on its test block
  // (ForTest) and on its step block (ForStep), whose `step` expression is in
  // no block's statements.
  const ExprAST *BranchCond = nullptr;
  TurfBasicBlock *TrueSucc = nullptr;
  TurfBasicBlock *FalseSucc = nullptr;
  const ForExprAST *ForTest = nullptr;
  const ForExprAST *ForStep = nullptr;
  // A for-each loop is entered from the end of one block (ForEachEntered:
  // the iterable's address is taken there, once) and binds its value variable
  // at the start of its body block (ForEachBound). Read by EscapePass.
  const ForEachExprAST *ForEachEntered = nullptr;
  const ForEachExprAST *ForEachBound = nullptr;
  // The first block of a `recover ... run { }`: the statement whose wrapped
  // call failed. Its edge comes from before that statement, but the call ran.
  const ExprAST *FailedStatement = nullptr;
  // In a region, the deferred statements of the scopes around it that run when
  // this block leaves it, in order. The region's own are in
  // StatementsWithDeferredRuns.
  std::vector<ExprAST *> OuterDeferredRuns;
  // The edges out of this block that start in a region (CFGRegion) inside one of
  // its statements: a `return`, or a `break` or `continue` of a loop around it, in
  // the `recover` block of a condition, or a `try` that fails (to the exit
  // block). They leave while the statement is evaluated, so nothing its outcome
  // proves holds on them. A pass that follows Successors for what can run next
  // has to follow these too, or it takes the loop's test for the only way out.
  std::vector<TurfBasicBlock *> InnerSuccessors;
  std::vector<TurfBasicBlock *> InnerPredecessors;
  // The first and the last of the FlowBlocks this block is made of. An edge
  // between two TurfBasicBlocks joins the last of one to the first of the other.
  FlowBlock *FlowEntry = nullptr;
  FlowBlock *FlowEnd = nullptr;
  // The region this block is in, null for a block of the function itself.
  const CFGRegion *Region = nullptr;

  TurfBasicBlock(BlockID ID, std::string Name)
      : ID(ID), Name(std::move(Name)), Terminator(TerminatorKind::None),
        IsReachable(false) {}

  // Accessors
  BlockID getID() const { return ID; }
  const std::string &getName() const { return Name; }
  const std::vector<ExprAST *> &getStatements() const { return Statements; }
  const std::vector<ExprAST *> &getStatementsWithDeferredRuns() const {
    return StatementsWithDeferredRuns;
  }
  const std::vector<TurfBasicBlock *> &getPredecessors() const {
    return Predecessors;
  }
  const std::vector<TurfBasicBlock *> &getSuccessors() const {
    return Successors;
  }
  // Every block that can run next: Successors, then InnerSuccessors.
  std::vector<TurfBasicBlock *> getAllSuccessors() const {
    std::vector<TurfBasicBlock *> All = Successors;
    All.insert(All.end(), InnerSuccessors.begin(), InnerSuccessors.end());
    return All;
  }
  std::vector<TurfBasicBlock *> getAllPredecessors() const {
    std::vector<TurfBasicBlock *> All = Predecessors;
    All.insert(All.end(), InnerPredecessors.begin(), InnerPredecessors.end());
    return All;
  }
  TerminatorKind getTerminator() const { return Terminator; }
  const SourceLocation &getTerminatorLoc() const { return TerminatorLoc; }
  bool isReachable() const { return IsReachable; }
  bool isEmpty() const { return Statements.empty(); }
  
  // Mutators
  void addStatement(ExprAST *Stmt) {
    Statements.push_back(Stmt);
    StatementsWithDeferredRuns.push_back(Stmt);
  }
  // A deferred statement running here, at an exit of its scope.
  void addDeferredRun(ExprAST *Stmt) { StatementsWithDeferredRuns.push_back(Stmt); }
  void addPredecessor(TurfBasicBlock *BB) { Predecessors.push_back(BB); }
  void addSuccessor(TurfBasicBlock *BB) { Successors.push_back(BB); }
  void setTerminator(TerminatorKind Kind, SourceLocation Loc) {
    Terminator = Kind;
    TerminatorLoc = Loc;
  }
  void setReachable(bool R) { IsReachable = R; }

  // Returns true if this block has a terminator that prevents fallthrough
  bool hasExplicitTerminator() const {
    return Terminator == TerminatorKind::Return ||
           Terminator == TerminatorKind::Break ||
           Terminator == TerminatorKind::Continue;
  }
};

inline std::string FlowBlock::getName() const { return Part ? Part : Host->getName(); }

// Statements that run in the middle of an expression: the block of a `recover
// ... run { }` in a condition, and a deferred `if` or loop, once for each exit
// it runs at. CFG::getBlocks() does not list their blocks, since the statement
// they are inside is one entry there; their FlowBlocks are in the graph like
// any other. An edge that leaves the region (a `return`, a `break` of a loop
// around it) is one of Host's InnerSuccessors.
struct CFGRegion {
  TurfBasicBlock *Host;  // the block whose statement it is inside
  bool Deferred = false; // in a deferred statement
  std::vector<TurfBasicBlock *> Blocks; // the first is where it is entered
  // The place and the word of the `return`, `break` or `continue` that a
  // statement in the region follows, when one does (E012). That statement
  // and the ones after it are not in the graph.
  std::optional<std::pair<SourceLocation, std::string>> Unreachable;
  // The `recover` expressions whose run block is a branch of this region.
  std::vector<uint64_t> RecoverBlocks;
};

// Where a `try` in a statement leaves the function, and the deferred statements
// that run then, in order.
struct TryExit {
  SourceLocation Loc;
  std::vector<ExprAST *> Runs;
};

// Represents the control flow graph for a function
class CFG {
private:
  std::string FunctionName; // Name of the function this CFG represents
  // Mangled identity of this function (e.g. "turf_assert_bool_string"),
  // distinct from FunctionName ("assert") whenever overloading is in play.
  // Empty when the caller didn't supply one (buildCFG's mangled-name param
  // defaults to ""). Exists solely so isSelfCall()
  // can tell "this function calls ITSELF" apart from "this function calls a
  // same-named sibling overload" -- see that function's doc comment for the
  // false-positive this fixes. FunctionName stays the plain, user-facing
  // name for every diagnostic message; only self-call detection needs the
  // mangled form.
  std::string MangledFunctionName;
  TurfTypePtr ReturnType;   // Return type of the function
  SourceLocation FuncLoc;
  std::vector<std::unique_ptr<TurfBasicBlock>> Blocks; // All blocks (owned)
  TurfBasicBlock *EntryBlock; // First block (entry point)
  TurfBasicBlock *ExitBlock;  // Virtual exit block (all returns jump here)
  BlockID NextID;             // Next available block ID
  std::vector<std::unique_ptr<TurfBasicBlock>> RegionBlocks;
  std::vector<std::unique_ptr<CFGRegion>> Regions;
  std::unordered_map<const ExprAST *, const CFGRegion *> RegionOf;
  std::unordered_map<const ExprAST *, TryExit> TryExits;
  std::vector<std::unique_ptr<FlowBlock>> FlowBlocks; // every one, regions' included
  std::unordered_set<const ExprAST *> OwnSteps;
  friend class CFGBuilder;

public:
  // Whether the value-range analysis already recorded which of this
  // function's checks can never fire (ValueRangePass).
  bool ElidableChecksRecorded = false;

  // FuncLoc defaults to {0, 0} (not left uninitialized): SourceLocation is a
  // plain aggregate with no default member initializers, so before this
  // explicit default, a CFG built via the single-arg constructor (still
  // used by anything that doesn't pass a location) left FuncLoc containing
  // whatever garbage happened to be on the stack. reportFlowDiagnostics()
  // passes FuncLoc straight into MissingReturnError() with no validation --
  // confirmed to print things like "at line 1986079736, col 30179" instead
  // of the function's real declaration site.
  explicit CFG(std::string FunctionName, TurfTypePtr ReturnType = TurfVoid(),
              SourceLocation FuncLoc = {0, 0},
              std::string MangledFunctionName = "")
      : FunctionName(std::move(FunctionName)),
        MangledFunctionName(std::move(MangledFunctionName)),
        ReturnType(std::move(ReturnType)),
        FuncLoc(FuncLoc), EntryBlock(nullptr), ExitBlock(nullptr), NextID(0) {}

  // Accessors
  const std::string &getFunctionName() const { return FunctionName; }
  const std::string &getMangledFunctionName() const { return MangledFunctionName; }
  const TurfType *getReturnType() const { return ReturnType.get(); }
  TurfTypePtr getReturnTypePtr() const { return ReturnType; }
  TurfBasicBlock *getEntryBlock() const { return EntryBlock; }
  TurfBasicBlock *getExitBlock() const { return ExitBlock; }
  const std::vector<std::unique_ptr<TurfBasicBlock>> &getBlocks() const {
    return Blocks;
  }

  const std::vector<std::unique_ptr<CFGRegion>> &getRegions() const { return Regions; }
  // The graph of the emitted code. Its entry is getEntryBlock()->FlowEntry
  // and its exit getExitBlock()->FlowEntry.
  const std::vector<std::unique_ptr<FlowBlock>> &getFlowBlocks() const { return FlowBlocks; }
  // Whether E, a part of some step, was evaluated by a step of its own before
  // (or, for the block of a `recover ... run { }`, by its statements' steps).
  bool hasOwnStep(const ExprAST *E) const { return OwnSteps.count(E) > 0; }
  // The region of a `recover ... run { }` inside a condition or another
  // expression the statement graph does not split; null for any other.
  const CFGRegion *regionOf(const ExprAST *E) const {
    auto It = RegionOf.find(E);
    return It != RegionOf.end() ? It->second : nullptr;
  }
  // Null when no `try` in Stmt has a deferred statement to run.
  const TryExit *getTryExit(const ExprAST *Stmt) const {
    auto It = TryExits.find(Stmt);
    return It != TryExits.end() ? &It->second : nullptr;
  }

  // Block creation, in the function or, when In is given, in that region
  TurfBasicBlock *createBlock(std::string Name, CFGRegion *In = nullptr);

  // Set entry/exit blocks
  void setEntryBlock(TurfBasicBlock *BB) { EntryBlock = BB; }
  void setExitBlock(TurfBasicBlock *BB) { ExitBlock = BB; }

  // Link two blocks (adds edge BB1 -> BB2)
  void addEdge(TurfBasicBlock *From, TurfBasicBlock *To);

  // Analysis passes
  void computeReachability(); // Mark reachable blocks from entry
  std::vector<TurfBasicBlock *>
  getUnreachableBlocks() const; // Get unreachable blocks
  bool allPathsReturn() const;  // Check if all paths end in return
  std::vector<TurfBasicBlock *>
  getDeadBranches() const; // Get dead conditional branches

  // CFG Phase 1 analysis passes (Issue #185)
  // M = E - N + 2P (P=1 per function). Values above 15 indicate functions
  // that are hard to read, test, and maintain.
  int calculateCyclomaticComplexity() const;
  // True when the CFG contains a back-edge cycle where no block in the cycle
  // has a Break/Return terminator AND no block has a successor outside the
  // cycle — i.e. the loop cannot exit by any path.
  bool hasUnbreakableLoop() const;

  // CFG Phase 2 (Issue #186): Infinite Recursion Detection.
  // Returns true when every path from EntryBlock to ExitBlock passes through
  // at least one block that contains a direct call to `FunctionName` — i.e.
  // no base case exists. Uses DFS with a visited-set to handle CFG cycles
  // (loops within a recursive function) without infinite traversal.
  bool allPathsRecurse() const;

  // AN-3 (a): the mangled names of every function a resolved call in this
  // CFG reaches (the call graph's edges), and whether every path from entry
  // to exit passes through a call to one of `Targets` (a call-graph cycle
  // with no base case on any path, when every member says so).
  std::vector<std::string> calledFunctions() const;
  bool allPathsCallAnyOf(const std::unordered_set<std::string> &Targets) const;
  const SourceLocation &getFuncLoc() const { return FuncLoc; }

  // AN-3 (b): an edge the value-range analysis proved is never taken.
  using Edge = std::pair<const TurfBasicBlock *, const TurfBasicBlock *>;
  // Whether every path calls this function itself once the edges in Dead are
  // removed (allPathsRecurse() with every edge), and the blocks from which
  // the exit is reachable without a self call (a base case starts in one).
  bool allPathsRecurseWithout(const std::set<Edge> &Dead) const;
  std::unordered_set<const TurfBasicBlock *> blocksReachingExitWithoutSelfCall() const;

private:
  bool isSelfCall(const FuncCallExprAST *Call) const;
  std::unordered_set<const TurfBasicBlock *> selfCallBlocks() const;
  // Whether every path from entry to exit makes a call IsTarget is true for,
  // never following an edge in Dead.
  bool allPathsCall(const std::function<bool(const FuncCallExprAST *)> &IsTarget,
                    const std::set<Edge> &Dead = {}) const;
  // allPathsRecurse()'s walk, for any set of "calls into the cycle" blocks,
  // never following an edge in Dead.
  bool allPathsThrough(const std::unordered_set<const TurfBasicBlock *> &Blocks,
                       const std::set<Edge> &Dead = {}) const;

public:

  // Diagnostics
  void reportFlowDiagnostics() const;

  // Utility
  void print() const; // Debug print CFG structure
};

// Builder for constructing CFGs from AST
class CFGBuilder {
private:
  CFG *CurrentCFG;              // CFG being built
  TurfBasicBlock *CurrentBlock; // Current insertion point
  TurfBasicBlock
      *LoopContinueTarget; // Target for 'continue' (innermost loop header)
  TurfBasicBlock *LoopBreakTarget;  // Target for 'break' (innermost loop exit)
  SourceLocation LastTerminatorLoc; // Location of last terminator encountered
  std::string LastTerminatorWord = "return"; // `return`, `break` or `continue`: which one it was
  // One entry per `{ }` being built, innermost last: the statements of the
  // `defer`s written directly in it, in order. Run (LIFO) at each exit of
  // that scope -- see emitDeferredRuns().
  std::vector<std::vector<ExprAST *>> DeferScopes;
  // DeferScopes.size() at the innermost loop's body: `break`/`continue`
  // leave the scopes above it.
  size_t LoopDeferDepth = 0;

  // ── The FlowBlock side (CFGExpr.cpp) ──────────────────────────────────────
  const ExprAST *Evaluating = nullptr;  // the statement or condition Flow is in
  FlowBlock *Flow = nullptr;            // where the next step goes
  TurfBasicBlock *Host = nullptr;       // the block Flow is part of
  // The nodes that branch, or hold an operand that does.
  std::unordered_set<const ExprAST *> Branching;
  // The region being built, null in the function itself, and DeferScopes.size()
  // where it started: a `return` in it runs the scopes below as well, which
  // are not the region's own.
  CFGRegion *Region = nullptr;
  size_t RegionDeferDepth = 0;
  bool InDeferred = false; // building what a `defer` runs
  // A `recover` whose run block branchToRecoverBlocks() already built: its
  // first block, and the FlowBlock that goes on to the statement (null when,
  // as E066 asks, none does).
  struct RunBlock {
    TurfBasicBlock *Entry;
    FlowBlock *End;
  };
  std::unordered_map<const RecoverExprAST *, RunBlock> RunBlocks;

public:
  CFGBuilder()
      : CurrentCFG(nullptr), CurrentBlock(nullptr), LoopContinueTarget(nullptr),
        LoopBreakTarget(nullptr), LastTerminatorLoc{0, 0} {}

  // Build CFG for a function. MangledFunctionName, when supplied, lets
  // allPathsRecurse() distinguish real self-recursion from a call to a
  // same-named sibling overload (see CFG::MangledFunctionName's doc comment).
  std::unique_ptr<CFG> buildCFG(const std::string &FunctionName,
                                TurfTypePtr ReturnType, ExprAST *Body,
                                SourceLocation FuncLoc = {0, 0},
                                const std::string &MangledFunctionName = "");

private:
  // Visit methods for different AST nodes
  void visitExpr(ExprAST *E);
  void visitBlock(ExprAST *E);
  void visitIf(ExprAST *E);
  void visitWhile(ExprAST *E);
  void visitDoWhile(ExprAST *E);
  void visitReturn(ExprAST *E);
  void visitBreak(ExprAST *E);
  void visitContinue(ExprAST *E);
  void visitCompare(ExprAST *E);
  void visitFor(ExprAST *E);
  void visitForEach(ExprAST *E);

  // Before Stmt is added to the current block: a branch to each `recover ...
  // run { }` block Stmt evaluates directly, built as CFG blocks, and the
  // insert point moved to a fresh block for Stmt itself.
  void branchToRecoverBlocks(ExprAST *Stmt);

  // Records, in the current block, the deferred statements of every scope
  // from the innermost down to (not including) depth Depth, LIFO.
  void emitDeferredRuns(size_t Depth);

  // Adds a statement or a condition to BB: to its statements, and to the
  // FlowBlocks it is made of.
  void addEvaluated(TurfBasicBlock *BB, ExprAST *E) {
    BB->addStatement(E);
    evaluateIn(BB, E);
  }
  void evaluateIn(TurfBasicBlock *BB, ExprAST *E);
  // An edge between two blocks and between the FlowBlocks they end and start
  // with. One that leaves a region belongs to the block the region is inside.
  void link(TurfBasicBlock *From, TurfBasicBlock *To);
  // An edge out of the middle of a statement of From: To is one of the
  // InnerSuccessors of the block around it that To can see.
  static void leave(TurfBasicBlock *From, TurfBasicBlock *To);
  // From's two successors are decided by Tested.
  static void decide(FlowBlock *From, FlowBlock::Branch Kind, const ExprAST *Tested);

  // Fills Branching for a statement, before it is evaluated.
  void findBranches(const ExprAST *E);

  // The rest work at Flow and leave it where evaluation goes on.
  FlowBlock *flowBlock(const char *Part);
  static void flowEdge(FlowBlock *From, FlowBlock *To);
  void evaluate(ExprAST *E);        // E's steps, ending with E
  void operand(const ExprAST *E);   // the same, for a part of another expression
  void place(const ExprAST *E);     // the operands of a place that is written, or whose address is taken
  void evaluateLogical(BinaryExprAST &E);
  void evaluateTernary(IfExprAST &E);
  void evaluateTry(TryExprAST &E);
  void evaluateRecover(RecoverExprAST &E);
  void evaluateCompare(CompareExprAST &E);
  // One `matches` header: Pattern, then Guard only if it matched, then Arm.
  // Returns the blocks whose second successor is where a header that does not
  // match goes, for the caller to link().
  std::vector<FlowBlock *> evaluateHeader(const ExprAST *Pattern, const ExprAST *Guard,
                                          FlowBlock *Arm);
  // The deferred statements of every scope above Depth, innermost first.
  void runDeferred(size_t Depth);
  // Body as a region entered from Flow; returns where it ends, null if it
  // never does.
  FlowBlock *buildRegion(const ExprAST *Of, const char *Name, ExprAST *Body);

  // Utility methods
  TurfBasicBlock *createBlock(std::string Name);
  void setInsertPoint(TurfBasicBlock *BB) { CurrentBlock = BB; }
  void finishBlock(TerminatorKind Kind, SourceLocation Loc);
};

// Global CFG storage (for diagnostics during compilation)
extern std::vector<std::unique_ptr<CFG>> GlobalCFGs;
void ClearGlobalCFGs();

#endif
