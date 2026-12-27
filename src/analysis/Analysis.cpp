#include "analysis/Analysis.h"
#include "sema/Decisions.h"
#include "analysis/Lint.h"
#include "frontend/TestAnnotation.h"
#include "analysis/AnalysisFacts.h"
#include "analysis/AliasAnalysis.h"
#include "diagnostics/Errors.h"
#include "analysis/ValueRange.h"
#include "frontend/AST.h"
#include "frontend/ASTChildWalker.h"
#include "resolve/SymbolTable.h"
#include "resolve/ResolverSymbolTable.h"
#include "diagnostics/LintLevels.h"
#include "frontend/Parser.h" // IsLibStdWarningLocation
#include "sema/NullablePlace.h"
#include "sema/Monomorphize.h" // instantiatedDeclName(): a generic struct's registered layout

#include <utility>
#include <algorithm>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <optional>

// Use raw VariableSymbol* as the definiteness key.
// VariableSymbol objects are owned by shared_ptrs attached to AST nodes and
// survive the entire compilation of a function — unlike SymbolID from
// Symbols() which is erased when a lexical scope exits.
using AssignSet = std::unordered_set<const VariableSymbol *>;

namespace {

const TurfStructType *escapeStructOf(const TurfType *T); // below

// The fixed-size array local an in-place write lands in: `a[i] = v`, and
// also `g[1][2] = v` and `ps[0].x = v`. Every step indexes a fixed-size array
// or names a field of a struct value, so the target address is the local's
// own storage plus offsets and nothing stored is read on the way. A step
// through a reference, pointer, slice or `operator[]` reads a stored value,
// so it is not such a path. @p Indices receives the index expressions, which
// the write does read. Null when @p E is not such a path.
const VariableExprAST *inPlaceArrayRoot(const ExprAST *E,
                                        std::vector<const ExprAST *> &Indices) {
  std::vector<const ExprAST *> Steps;
  const ExprAST *Cur = E;
  while (true) {
    if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(Cur)) {
      Steps.push_back(AA);
      Cur = AA->getBase();
    } else if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(Cur)) {
      Steps.push_back(FA);
      Cur = FA->getBase();
    } else {
      break;
    }
  }
  const auto *Root = dynamic_cast<const VariableExprAST *>(Cur);
  if (!Root || !sem::resolvedSymbol(*Root) || Steps.empty())
    return nullptr;
  const TurfType *T = sem::resolvedSymbol(*Root)->Type.get();
  const auto *RootArr = dynamic_cast<const ::ArrayType *>(T);
  if (!RootArr || RootArr->getSize() <= 0)
    return nullptr;
  for (auto It = Steps.rbegin(); It != Steps.rend(); ++It) {
    if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(*It)) {
      const auto *AT = dynamic_cast<const ::ArrayType *>(T);
      if (!AT || AT->getSize() <= 0)
        return nullptr;
      Indices.push_back(AA->getIndex());
      T = AT->getElementType();
    } else {
      const auto *FA = static_cast<const FieldAccessExprAST *>(*It);
      if (!T || T->isPointer())
        return nullptr;
      const TurfStructType *ST = escapeStructOf(T);
      TurfTypePtr FieldTy = ST ? ST->getFieldType(FA->getFieldName()) : nullptr;
      if (!FieldTy)
        return nullptr;
      T = FieldTy.get();
    }
  }
  return Root;
}

// ─── AnalysisVisitor ─────────────────────────────────────────────────────────
// Walks an expression and fires onRead/onDef callbacks with the VariableSymbol*
// that the Resolver attached to each variable reference / declaration.
//
// An ASTChildWalker (LEC-005, INV-LINT-1): every node kind is reached, and a
// node kind added later cannot compile until the walker says where ITS
// children are. This class used to keep its own list of container nodes, and
// every omission was a silent false positive -- `defer` (LANG-003) and
// `recover` (OVH-012) each went unseen until a stdlib file tripped over it,
// and `&x` was still skipped, so a variable read only through its address was
// "declared but never used". It now overrides only what has dataflow meaning
// of its own: a read, a definition, or a definition-plus-read.

class AnalysisVisitor : public ASTChildWalker {
  const std::function<void(SourceLocation, const VariableSymbol *)> &onRead;
  const std::function<void(SourceLocation, const VariableSymbol *)> &onDef;

public:
  AnalysisVisitor(
      const std::function<void(SourceLocation, const VariableSymbol *)> &onRead,
      const std::function<void(SourceLocation, const VariableSymbol *)> &onDef)
      : onRead(onRead), onDef(onDef) {}

  void visitVariable(VariableExprAST &Node) override {
    if (sem::resolvedSymbol(Node))
      onRead(Node.getLoc(), sem::resolvedSymbol(Node).get());
    ASTChildWalker::visitVariable(Node); // a lambda's capture reads
  }

  void visitVarDecl(VarDeclExprAST &Node) override {
    visitChild(Node.getInitializer());
    // Only mark as "defined" when there is an explicit initializer.
    // Primitive locals declared without an initializer (e.g. `mut x: int;`)
    // are intentionally left out so the DAP catches reads before assignment.
    if (Node.getInitializer() && sem::resolvedSymbol(Node))
      onDef(Node.getLoc(), sem::resolvedSymbol(Node).get());
  }

  void visitAssignment(AssignmentExprAST &Node) override {
    visitChild(Node.getRHS());
    if (auto *L = dynamic_cast<const VariableExprAST *>(Node.getLHS())) {
      if (sem::resolvedSymbol(*L))
        onDef(Node.getLoc(), sem::resolvedSymbol(*L).get());
    } else if (std::vector<const ExprAST *> Indices;
               const VariableExprAST *Root = inPlaceArrayRoot(Node.getLHS(), Indices)) {
      // An element write (`arr[i] = v`, and a nested one, `g[1][2] = v` or
      // `ps[0].x = v`) changes part of the array and keeps the rest, so it
      // is a read of the array as well as a write: the value stored before
      // it is still live, since the other elements are read later. A
      // fixed-size array is assigned from its declaration (visitArrayDecl),
      // so the read never needs an earlier assignment.
      // This ONLY applies to a path through a fixed-size T[N] local and the
      // struct values and fixed-size arrays inside it (inPlaceArrayRoot()): a
      // `string`/`ptr`/`T*`/unsized-`T[]`/reference step is representationally
      // a pointer, and indexing it genuinely READS the pointer value stored in
      // the base to compute the target address, so those fall through to the
      // ordinary read treatment below (required: `mut buf: string; buf[0] =
      // 'x';` must still be E008, not a silent write through an unassigned
      // pointer).
      for (const ExprAST *I : Indices)
        visitChild(I);
      onRead(Node.getLoc(), sem::resolvedSymbol(*Root).get());
      onDef(Node.getLoc(), sem::resolvedSymbol(*Root).get());
    } else {
      visitChild(Node.getLHS());
    }
  }

  void visitCompoundAssignment(CompoundAssignmentExprAST &Node) override {
    visitChild(Node.getRHS());
    if (auto *L = dynamic_cast<const VariableExprAST *>(Node.getLHS())) {
      if (sem::resolvedSymbol(*L)) {
        onRead(Node.getLoc(), sem::resolvedSymbol(*L).get());
        onDef(Node.getLoc(),  sem::resolvedSymbol(*L).get());
      }
    } else {
      visitChild(Node.getLHS());
    }
  }

  void visitPostfixExpr(PostfixExprAST &Node) override {
    if (auto *L = dynamic_cast<const VariableExprAST *>(Node.getOperand())) {
      if (sem::resolvedSymbol(*L)) {
        onRead(Node.getLoc(), sem::resolvedSymbol(*L).get());
        onDef(Node.getLoc(),  sem::resolvedSymbol(*L).get());
      }
    } else {
      visitChild(Node.getOperand());
    }
  }

  // Containers and operators (binary/unary/cast/block/if/while/for/for-each,
  // `defer`, `recover`, `try`, calls, field and array access, `&x`, ...) take
  // ASTChildWalker's recursion: reading a node's children reads whatever they
  // read. A call's CALLEE is a child too -- `f(3)` where `f` is a local of
  // `fn(...)` type is a genuine read of `f` (an ordinary direct call's
  // VariableExprAST callee never gets a ResolvedSymbol, so visitVariable() is a
  // no-op for it). The deferred statement is recorded as a read/def at its
  // REGISTRATION point (LANG-003): the symbol must already be assigned by
  // there for the eventual deferred use to be sound.

  // LEC-003: a `compare` header's pattern is a CFG statement (see
  // CFGBuilder::visitCompare()), so this is where a binding becomes a
  // DEFINITION -- on the edge into the arm, exactly as FREEZE.md §6.17 says.
  // Without it a binding would be an "undeclared-here" local that no pass ever
  // saw assigned, and a binding read in the arm body could never be proven
  // defined. A struct pattern's value sub-patterns (`x: 0`) read nothing
  // (literals and enum variants), so only the bindings matter.
  void visitBindingPattern(BindingPatternExprAST &Node) override {
    if (sem::resolvedVar(Node))
      onDef(Node.getLoc(), sem::resolvedVar(Node).get());
  }

  // Struct and error-variant patterns (LEC-003/LEC-004) take the walker's
  // recursion into their sub-patterns, which is where the bindings are: each
  // one is a definition on the edge into the arm (visitBindingPattern above).
  //
  // `recover`/`defer`/`try` (OVH-012, LANG-003, LEC-004) take it too. For
  // `recover`, `Wrapped` always runs while the produce expression / run block
  // only run on the failure path -- exactly one of the two exists per
  // RecoverKind -- and a variable read ONLY as the wrapped call's operand
  // (`strings::parse_double(numStr) recover run { ... };`, lib/std/json/
  // json.tr) was once flagged BOTH never-used and a dead store for lack of
  // exactly this recursion. `try f(x)` reads what its operand reads; its early
  // return is not modelled as a CFG edge, which nothing here needs.
  //
  // A run block the CFG holds as blocks of its own (RecoverExprAST::
  // BlockInCFG) is read there, on its own path: walking it here too would put
  // its reads and writes on the statement's path, in one flat sequence with
  // no loop edges, so a loop-carried read inside it looked dead.
  void visitRecoverExpr(RecoverExprAST &Node) override {
    visitChild(Node.getWrapped());
    visitChild(Node.getProduceExpr());
    if (!recoverBlockInCFG(Node.getNodeID()))
      visitChild(Node.getBlock());
  }

  void visitArrayDecl(ArrayDeclExprAST &Node) override {
    ASTChildWalker::visitArrayDecl(Node);
    // A fixed-size array is assigned from its declaration: its storage is
    // zero-filled (ArrayDeclExprAST::codegen() memsets unconditionally), and
    // every element nothing wrote reads as the zero value of its type. An
    // element type with no zero value (one holding a `&N`) needs an
    // initializer instead (E128). Elements are not tracked one by one, so
    // the only sound whole-array rule for `mut a: int[5];` is this one.
    // An unsized `T[]` is a view: it is assigned by an initializer or an
    // assignment, like any other local.
    if ((!Node.getInitList().empty() || Node.getInitExpr() || Node.getSize() >= 0) &&
        sem::resolvedSymbol(Node))
      onDef(Node.getLoc(), sem::resolvedSymbol(Node).get());
  }
};

// ─── BodyDeclCollector ────────────────────────────────────────────────────────
// A simple visitor that collects ALL locally-declared VariableSymbol* — both
// those with and without an explicit initializer. This set is used to
// distinguish local variables (which must be assigned before use) from function
// parameters (which are always defined when the function is called).

//
// An ASTChildWalker (LEC-005, INV-LINT-1), so a declaration nested under ANY
// node kind is found -- it used to recurse through a hand-written list of
// containers, and a local declared inside (say) a `do`/`while` body or an
// `unsafe` block was invisible to it.

class BodyDeclCollector : public ASTChildWalker {
public:
  AssignSet LocalDecls; // All locally-declared symbols (with or without init)
  /// The subset of LocalDecls that are `compare` pattern bindings (LEC-003).
  /// A binding is immutable and defined exactly once, on entry to its arm, so
  /// "assigned but never read" would only repeat the unused-variable warning
  /// the same name already gets -- LivenessAnalysisPass skips dead-store
  /// reports for these.
  AssignSet PatternBindings;
  /// The file each local is declared in. A symbol's DeclLoc is a bare line
  /// and column, and a location with no file is read as a line of the file
  /// being compiled; for a function in an imported module it is not.
  std::unordered_map<const VariableSymbol *, std::string> DeclFiles;

  void visitVarDecl(VarDeclExprAST &Node) override {
    if (sem::resolvedSymbol(Node)) {
      LocalDecls.insert(sem::resolvedSymbol(Node).get());
      DeclFiles[sem::resolvedSymbol(Node).get()] = Node.getLoc().Filename;
    }
    visitChild(Node.getInitializer());
  }

  void visitArrayDecl(ArrayDeclExprAST &Node) override {
    if (sem::resolvedSymbol(Node)) {
      LocalDecls.insert(sem::resolvedSymbol(Node).get());
      DeclFiles[sem::resolvedSymbol(Node).get()] = Node.getLoc().Filename;
    }
    ASTChildWalker::visitArrayDecl(Node);
  }

  // LEC-003: a binding is a body-declared local, like a `mut` -- it MUST be in
  // this set, or DefiniteAssignmentPass treats it as parameter-like (never
  // flagged) and LivenessAnalysisPass never reports it unused.
  void visitBindingPattern(BindingPatternExprAST &Node) override {
    if (sem::resolvedVar(Node)) {
      LocalDecls.insert(sem::resolvedVar(Node).get());
      PatternBindings.insert(sem::resolvedVar(Node).get());
      DeclFiles[sem::resolvedVar(Node).get()] = Node.getLoc().Filename;
    }
  }
  // Everything else -- including a `defer` wrapping a loop that declares its
  // own local (LANG-003) -- takes the walker's recursion.
};

} // namespace

// ─── collectReadsAndDefs ─────────────────────────────────────────────────────

static void collectReadsAndDefs(
    const ExprAST *E,
    const std::function<void(SourceLocation, const VariableSymbol *)> &onRead,
    const std::function<void(SourceLocation, const VariableSymbol *)> &onDef) {
  if (!E) return;
  AssignSet dummy;
  AnalysisVisitor Visitor(onRead, onDef);
  const_cast<ExprAST *>(E)->accept(Visitor);
}

// ─── Facts proven on every path ──────────────────────────────────────────────
//
// DefiniteAssignmentPass, NullabilityPass and EscapePass all ask what holds on
// every path to a point. They share the fixed point below and differ in the facts and in
// what a statement does to them.

namespace {

// What holds where a region (CFGRegion) leaves for a block outside it, such as
// the exit of a loop its `break` ends. The statement graph has no such edge.
template <class Set> using ExitFacts = std::unordered_map<const TurfBasicBlock *, Set>;

// What holds after a block: on the edge to its first and to its second
// successor when it ends in a test (Split), else True on every edge.
template <class Set> struct BlockFacts {
  Set True, False;
  bool Split = false;
  ExitFacts<Set> Exits;
};

template <class Set, class Meet>
void noteExit(ExitFacts<Set> &Exits, const TurfBasicBlock *To, const Set &Facts, Meet meet) {
  auto [It, New] = Exits.emplace(To, Facts);
  if (!New)
    It->second = meet(It->second, Facts);
}

// The edges on which BB leaves its region, taken with Facts.
template <class Set, class Meet>
void noteRegionExits(const TurfBasicBlock &BB, const Set &Facts, ExitFacts<Set> &Exits, Meet meet) {
  if (!BB.Region)
    return;
  for (const FlowBlock *To : BB.FlowEnd->getSuccessors())
    if (To->getHost()->Region != BB.Region)
      noteExit(Exits, To->getHost(), Facts, meet);
}

// Whether a block's last statement is the test its two edges depend on.
bool endsInTest(const TurfBasicBlock &BB) {
  return !BB.getStatements().empty() && BB.getTerminator() == TerminatorKind::Branch &&
         BB.getSuccessors().size() == 2;
}

// The fixed point over the blocks of a function or of one region of it, entered
// at the first with EntryIn. `evaluate(Block, In, Report)` gives a block's
// BlockFacts. It runs without reporting until nothing changes, since facts that
// have not converged must not reach the user, and then once more if Report. What
// holds where the blocks leave for one outside them is added to Outer.
//
// Every block but the entry starts at Top, "everything proven", and only loses
// facts. Starting empty would be sound but would lose every fact at a loop
// header, whose back edge would contribute nothing on the first round.
template <class Set, class Meet, class Evaluate>
void runForwardDataflow(const std::vector<TurfBasicBlock *> &Blocks, const Set &EntryIn,
                        const Set &Top, Meet meet, Evaluate evaluate, bool Report,
                        ExitFacts<Set> *Outer) {
  const size_t N = Blocks.size();
  if (N == 0)
    return;
  std::unordered_map<const TurfBasicBlock *, size_t> Index;
  for (size_t B = 0; B < N; ++B)
    Index[Blocks[B]] = B;
  std::vector<std::vector<std::pair<size_t, bool>>> Preds(N); // and whether on its second edge
  for (size_t P = 0; P < N; ++P) {
    const auto &Succs = Blocks[P]->getSuccessors();
    for (size_t K = 0; K < Succs.size(); ++K)
      if (auto It = Index.find(Succs[K]); It != Index.end())
        Preds[It->second].push_back({P, K != 0});
  }

  std::vector<Set> IN(N, Top);
  IN[0] = EntryIn;
  std::vector<BlockFacts<Set>> OUT;
  for (size_t B = 0; B < N; ++B)
    OUT.push_back(evaluate(*Blocks[B], IN[B], false));
  for (bool Changed = true; Changed;) {
    Changed = false;
    for (size_t B = 1; B < N; ++B) {
      std::optional<Set> New;
      const auto Add = [&](const Set &Facts) { New = New ? meet(*New, Facts) : Facts; };
      for (const auto &[P, Second] : Preds[B])
        Add(OUT[P].Split && Second ? OUT[P].False : OUT[P].True);
      for (const BlockFacts<Set> &From : OUT)
        if (auto It = From.Exits.find(Blocks[B]); It != From.Exits.end())
          Add(It->second);
      if (!New || *New == IN[B])
        continue;
      IN[B] = std::move(*New);
      OUT[B] = evaluate(*Blocks[B], IN[B], false);
      Changed = true;
    }
  }
  if (Report)
    for (size_t B = 0; B < N; ++B)
      evaluate(*Blocks[B], IN[B], true);
  if (Outer)
    for (const BlockFacts<Set> &From : OUT)
      for (const auto &[To, Facts] : From.Exits)
        if (!Index.count(To))
          noteExit(*Outer, To, Facts, meet);
}

// Whether a deferred statement has blocks of its own, which are a region.
bool hasOwnFlow(const ExprAST *E) {
  return dynamic_cast<const IfExprAST *>(E) || dynamic_cast<const WhileExprAST *>(E) ||
         dynamic_cast<const DoWhileExprAST *>(E) || dynamic_cast<const ForExprAST *>(E) ||
         dynamic_cast<const ForEachExprAST *>(E) || dynamic_cast<const CompareExprAST *>(E) ||
         dynamic_cast<const BlockExprAST *>(E) || dynamic_cast<const UnsafeBlockExprAST *>(E);
}

// ─── DefiniteAssignmentPass ──────────────────────────────────────────────────

AssignSet meetAssigned(const AssignSet &A, const AssignSet &B) {
  AssignSet R;
  for (const VariableSymbol *S : A)
    if (B.count(S))
      R.insert(S);
  return R;
}

// The reads of a statement, and what it leaves assigned. A part that may not
// run (the right side of `&&`, a value of a ternary, an arm of a `compare`, a
// `recover`'s fallback) assigns nothing for the code after the statement, unless
// every way through it does; a condition is followed on each outcome, so
// `if a && set(y = 5) { use(y); }` reads an assigned `y`.
class AssignmentVisitor : public AnalysisVisitor {
  const CFG &Cfg;
  AssignSet &Cur; // assigned at this point; the caller's callbacks update and read it
  // Analyses the blocks of a region entered with Cur.
  const std::function<void(const CFGRegion &)> &runRegion;

public:
  struct Outcomes {
    AssignSet True, False;
  };

  AssignmentVisitor(const std::function<void(SourceLocation, const VariableSymbol *)> &onRead,
                    const std::function<void(SourceLocation, const VariableSymbol *)> &onDef,
                    const CFG &Cfg, AssignSet &Cur,
                    const std::function<void(const CFGRegion &)> &runRegion)
      : AnalysisVisitor(onRead, onDef), Cfg(Cfg), Cur(Cur), runRegion(runRegion) {}

  // What is assigned when E is true and when it is false; the same twice for
  // anything but a condition.
  Outcomes evaluate(const ExprAST *E) {
    if (const auto *B = dynamic_cast<const BinaryExprAST *>(E)) {
      if (B->getOp() == TOK_AND || B->getOp() == TOK_OR) {
        const bool And = B->getOp() == TOK_AND;
        const Outcomes L = evaluate(B->getLHS());
        Cur = And ? L.True : L.False;
        const Outcomes R = evaluate(B->getRHS());
        return And ? Outcomes{R.True, meetAssigned(L.False, R.False)}
                   : Outcomes{meetAssigned(L.True, R.True), R.False};
      }
      // `!x`, parsed as `x != true`
      if (B->IsDesugaredNot && !sem::notOperatorTarget(*B)) {
        const Outcomes X = evaluate(B->getLHS());
        return {X.False, X.True};
      }
    } else if (const auto *If = dynamic_cast<const IfExprAST *>(E)) {
      std::optional<Outcomes> Out;
      const auto Value = [&](const ExprAST *V) {
        const Outcomes O = evaluate(V);
        Out = Out ? Outcomes{meetAssigned(Out->True, O.True), meetAssigned(Out->False, O.False)} : O;
      };
      for (const auto &Branch : If->getBranches()) {
        const Outcomes C = evaluate(Branch.Cond.get());
        Cur = C.True;
        Value(Branch.Body.get());
        Cur = C.False;
      }
      Value(If->getElse());
      return *Out;
    }
    if (E)
      const_cast<ExprAST *>(E)->accept(*this);
    return {Cur, Cur};
  }

  void visitBinary(BinaryExprAST &Node) override {
    if (Node.getOp() == TOK_AND || Node.getOp() == TOK_OR)
      either(evaluate(&Node));
    else
      AnalysisVisitor::visitBinary(Node);
  }
  void visitIf(IfExprAST &Node) override { either(evaluate(&Node)); }

  // One used as a value; the arms of a statement are blocks.
  void visitCompare(CompareExprAST &Node) override {
    visitChild(Node.getSubject());
    if (!Node.isValue())
      return;
    const AssignSet Start = Cur;
    std::optional<AssignSet> After;
    for (const auto &Arm : Node.getArms()) {
      std::optional<AssignSet> Matched;
      for (size_t K = 0; K < Arm.Values.size(); ++K) {
        Cur = Start;
        visitChild(Arm.Values[K].get()); // a binding is assigned here
        if (K < Arm.Guards.size() && Arm.Guards[K])
          Cur = evaluate(Arm.Guards[K].get()).True;
        Matched = Matched ? meetAssigned(*Matched, Cur) : Cur;
      }
      Cur = Matched ? *Matched : Start;
      visitChild(Arm.Body.get());
      After = After ? meetAssigned(*After, Cur) : Cur;
    }
    if (After)
      Cur = std::move(*After);
  }

  // The block of a statement is a branch of the statement graph; one inside a
  // condition is a region, entered with what is assigned where the call fails.
  void visitRecoverExpr(RecoverExprAST &Node) override {
    visitChild(Node.getWrapped());
    const AssignSet Succeeded = Cur;
    visitChild(Node.getProduceExpr());
    if (const CFGRegion *Region = Cfg.regionOf(&Node))
      runRegion(*Region);
    Cur = Succeeded;
  }

  // It reads what is assigned where it is written, and runs when its block
  // ends, so what it assigns is not there for the code after it.
  void visitDefer(DeferExprAST &Node) override {
    const AssignSet Before = Cur;
    if (!hasOwnFlow(Node.getStmt()))
      visitChild(Node.getStmt());
    else if (const CFGRegion *Region = Cfg.regionOf(Node.getStmt()))
      runRegion(*Region);
    Cur = Before;
  }

private:
  void either(const Outcomes &O) { Cur = meetAssigned(O.True, O.False); }
};

void runAssignmentDataflow(const CFG &Cfg, const std::vector<TurfBasicBlock *> &Blocks,
                           const AssignSet &Declared, const AssignSet &EntryIn, bool Report,
                           ExitFacts<AssignSet> *Outer) {
  const auto Evaluate = [&](const TurfBasicBlock &BB, const AssignSet &In, bool Reporting) {
    BlockFacts<AssignSet> Out;
    AssignSet Cur = In;
    // Only a local declared in the body can be unassigned; a parameter never is.
    const std::function<void(SourceLocation, const VariableSymbol *)> OnRead =
        [&](SourceLocation Loc, const VariableSymbol *Sym) {
          if (!Reporting || !Declared.count(Sym) || Cur.count(Sym))
            return;
          // Only a struct has a callable `::default()` to suggest (SEM-004).
          DefiniteAssignmentError Err(Loc, Sym->Name, Sym->Type ? Sym->Type->getName() : "",
                                      Sym->Type &&
                                          dynamic_cast<const TurfStructType *>(Sym->Type.get()));
          Err.withRelated({Sym->DeclLoc.Line, Sym->DeclLoc.Col, Loc.Filename}, "declared here");
          Err.raise();
        };
    const std::function<void(SourceLocation, const VariableSymbol *)> OnDef =
        [&](SourceLocation, const VariableSymbol *Sym) { Cur.insert(Sym); };
    const std::function<void(const CFGRegion &)> RunRegion = [&](const CFGRegion &Region) {
      runAssignmentDataflow(Cfg, Region.Blocks, Declared, Cur, Reporting, &Out.Exits);
    };
    AssignmentVisitor Visitor(OnRead, OnDef, Cfg, Cur, RunRegion);
    AssignmentVisitor::Outcomes Last{Cur, Cur};
    for (ExprAST *Stmt : BB.getStatements()) {
      Last = Visitor.evaluate(Stmt);
      Cur = meetAssigned(Last.True, Last.False);
    }
    // A `for`'s step is in no block's statements.
    if (BB.ForStep && BB.ForStep->getStep()) {
      Last = Visitor.evaluate(const_cast<ExprAST *>(BB.ForStep->getStep()));
      Cur = meetAssigned(Last.True, Last.False);
    }
    noteRegionExits(BB, Cur, Out.Exits, meetAssigned);
    Out.Split = endsInTest(BB);
    Out.True = Out.Split ? std::move(Last.True) : Cur;
    Out.False = std::move(Last.False);
    return Out;
  };
  runForwardDataflow(Blocks, EntryIn, Declared, meetAssigned, Evaluate, Report, Outer);
}

} // namespace

void DefiniteAssignmentPass::runOnCFG(CFG &Cfg,
                                      const std::vector<SymbolID> &/*InitialAssigned*/) {
  std::vector<TurfBasicBlock *> Blocks;
  BodyDeclCollector Coll;
  for (const auto &BB : Cfg.getBlocks()) {
    Blocks.push_back(BB.get());
    for (ExprAST *Stmt : BB->getStatements())
      if (Stmt)
        Stmt->accept(Coll);
  }
  runAssignmentDataflow(Cfg, Blocks, Coll.LocalDecls, AssignSet(), /*Report=*/true, nullptr);
}

// ─── LivenessAnalysisPass ─────────────────────────────────────────────────────
//
// Classic backward data-flow liveness analysis.
//
// Notation:
//   Gen[B]     = variables READ before being written in block B (upward exposed uses)
//   Kill[B]    = variables WRITTEN in block B
//   LiveIn[B]  = variables live at the entry of B
//   LiveOut[B] = variables live at the exit of B
//
// Equations:
//   LiveOut[B] = ∪ LiveIn[S]  for each successor S of B
//   LiveIn[B]  = Gen[B] ∪ (LiveOut[B] − Kill[B])
//
// Fixed-point is reached when no LiveIn set changes (worklist convergence).
//
// After convergence, dead stores and unused variables are reported.

void LivenessAnalysisPass::runOnCFG(
    CFG &Cfg,
    const std::unordered_set<const VariableSymbol *> &ParamSymbols) {

  const auto &Blocks = Cfg.getBlocks();
  size_t N = Blocks.size();
  if (N == 0) return;

  // ── Step 0: Identify all body-declared locals ─────────────────────────────
  // Mirrors DefiniteAssignmentPass's AllBodyDeclared. Parameters are excluded
  // so we never warn about an unused parameter.
  AssignSet AllBodyDeclared;
  // The pattern bindings among them (LEC-003): see BodyDeclCollector.
  AssignSet BindingSyms;
  // Also collect the SourceLocation of each VarDecl for the declaration site
  // in UnusedVariableWarning.
  std::unordered_map<const VariableSymbol *, SourceLocation> DeclLocMap;
  for (size_t b = 0; b < N; ++b) {
    for (ExprAST *Stmt : Blocks[b]->getStatements()) {
      BodyDeclCollector Coll;
      if (Stmt) const_cast<ExprAST *>(Stmt)->accept(Coll);
      for (const VariableSymbol *Sym : Coll.LocalDecls) {
        AllBodyDeclared.insert(Sym);
        // With its file: a warning in an imported module was reported
        // against the main file's line of the same number.
        DeclLocMap[Sym] = {Sym->DeclLoc.Line, Sym->DeclLoc.Col, Coll.DeclFiles[Sym]};
      }
      for (const VariableSymbol *Sym : Coll.PatternBindings)
        BindingSyms.insert(Sym);
    }
  }

  // ── Step 1: Compute Gen and Kill per block ────────────────────────────────
  // Walk each block's statements IN ORDER. For each statement:
  //   - A READ of variable V that has NOT yet been written in this block
  //     adds V to Gen[B] (upward-exposed use).
  //   - A WRITE to V adds V to Kill[B].
  // "Written in this block before this point" is tracked via a local set.

  using LiveSet = std::unordered_set<const VariableSymbol *>;
  std::vector<LiveSet> Gen(N), Kill(N);

  // EverRead tracks every variable read ANYWHERE in the function, completely
  // independent of Gen[]. Gen[b] only records upward-exposed reads (a read
  // not preceded by a write to the same variable earlier in the same
  // block) -- that's the correct input for the Step 2 backward dataflow
  // and Step 4's dead-store detection, but it systematically misses the
  // single most common local-variable pattern in the entire language:
  // declare-then-use within the same block (`mut x: int = 5; return x;`).
  // That read is never upward-exposed (the declaration's own write shadows
  // it in WrittenSoFar), so a naive "was this variable ever in some Gen[b]"
  // check -- which Step 3 used to do -- flagged it as unused even though it
  // was read on the very next line. EverRead exists so Step 3 can answer
  // "was this ever read" without disturbing Gen[]'s dataflow semantics.
  LiveSet EverRead;

  const auto addReads = [](const ExprAST *E, LiveSet &Read) {
    collectReadsAndDefs(
        E, [&](SourceLocation, const VariableSymbol *Sym) { Read.insert(Sym); },
        [](SourceLocation, const VariableSymbol *) {});
  };
  // What the deferred statements read when a `try` in Stmt fails: the values
  // there are live, though the code after Stmt may overwrite them (#423).
  const auto readIfTryFails = [&](const ExprAST *Stmt) {
    LiveSet Read;
    if (const TryExit *Exit = Cfg.getTryExit(Stmt))
      for (const ExprAST *Run : Exit->Runs)
        addReads(Run, Read);
    return Read;
  };
  // The same for a block that ends in a condition whose `recover` block leaves,
  // by a `return`, `break` or `continue` or by a `try` of its own (#420).
  std::vector<LiveSet> ReadInTest(N);
  std::unordered_map<const TurfBasicBlock *, size_t> HostIndex;
  for (size_t b = 0; b < N; ++b)
    HostIndex[Blocks[b].get()] = b;
  for (const auto &Region : Cfg.getRegions()) {
    const TurfBasicBlock *Host = Region->Host;
    while (Host->Region)
      Host = Host->Region->Host;
    LiveSet &Read = ReadInTest[HostIndex.at(Host)];
    for (const TurfBasicBlock *BB : Region->Blocks) {
      for (const ExprAST *Run : BB->OuterDeferredRuns)
        addReads(Run, Read);
      for (const ExprAST *Stmt : BB->getStatements())
        for (const VariableSymbol *Sym : readIfTryFails(Stmt))
          Read.insert(Sym);
    }
  }
  // A `for`'s step is in no block's statements. Only what it reads counts: the
  // loop itself reads the variable it steps.
  const auto readByStep = [&](const TurfBasicBlock &BB) {
    LiveSet Read;
    if (BB.ForStep && BB.ForStep->getStep())
      addReads(BB.ForStep->getStep(), Read);
    return Read;
  };

  // A `defer`'s statement counts where it runs, at its scope's exits
  // (getStatementsWithDeferredRuns(), CFGBuilder::emitDeferredRuns()), not
  // where it is written: `mut p = a; defer p = b; return p;` reads the `a`
  // store, which was reported dead while the `defer` counted at its site.
  // The site still marks what the statement reads as read, so a `defer`
  // that never runs (before an endless loop) is not "never used".
  for (size_t b = 0; b < N; ++b) {
    LiveSet WrittenSoFar; // tracks defs seen in this block so far (left to right)
    for (ExprAST *Stmt : Blocks[b]->getStatementsWithDeferredRuns()) {
      if (dynamic_cast<DeferExprAST *>(Stmt)) {
        collectReadsAndDefs(Stmt,
          [&](SourceLocation, const VariableSymbol *Sym) { EverRead.insert(Sym); },
          [](SourceLocation, const VariableSymbol *) {});
        continue;
      }
      LiveSet Leaving = readIfTryFails(Stmt);
      const auto &Own = Blocks[b]->getStatements();
      if (!Own.empty() && Stmt == Own.back())
        Leaving.insert(ReadInTest[b].begin(), ReadInTest[b].end());
      for (const VariableSymbol *Sym : Leaving)
        if (!WrittenSoFar.count(Sym))
          Gen[b].insert(Sym);
      collectReadsAndDefs(Stmt,
        [&](SourceLocation, const VariableSymbol *Sym) {
          EverRead.insert(Sym);
          // Read: if not already written in this block, it's upward-exposed
          if (!WrittenSoFar.count(Sym))
            Gen[b].insert(Sym);
        },
        [&](SourceLocation, const VariableSymbol *Sym) {
          // Write (def)
          Kill[b].insert(Sym);
          WrittenSoFar.insert(Sym);
        });
    }
    for (const VariableSymbol *Sym : readByStep(*Blocks[b])) {
      EverRead.insert(Sym);
      if (!WrittenSoFar.count(Sym))
        Gen[b].insert(Sym);
    }
  }

  // ── Step 2: Backward data-flow fixed-point ────────────────────────────────
  // Build a block-index map for successor lookup.
  std::unordered_map<const TurfBasicBlock *, size_t> IndexOf;
  for (size_t i = 0; i < N; ++i) IndexOf[Blocks[i].get()] = i;

  std::vector<LiveSet> LiveIn(N), LiveOut(N);
  // Initialize LiveIn[B] = Gen[B]
  for (size_t i = 0; i < N; ++i) LiveIn[i] = Gen[i];

  // Worklist: all block indices
  std::vector<bool> InWorklist(N, true);
  // Process in reverse order (approximates reverse postorder for backward DFA)
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t b = N; b-- > 0;) {
      // LiveOut[B] = union of LiveIn of all successors
      LiveSet NewOut;
      for (const TurfBasicBlock *Succ : Blocks[b]->getAllSuccessors()) {
        auto It = IndexOf.find(Succ);
        if (It == IndexOf.end()) continue;
        for (const VariableSymbol *V : LiveIn[It->second])
          NewOut.insert(V);
      }
      // LiveIn[B] = Gen[B] ∪ (LiveOut[B] − Kill[B])
      LiveSet NewIn = Gen[b];
      for (const VariableSymbol *V : NewOut)
        if (!Kill[b].count(V))
          NewIn.insert(V);

      if (NewOut != LiveOut[b] || NewIn != LiveIn[b]) {
        LiveOut[b] = std::move(NewOut);
        LiveIn[b] = std::move(NewIn);
        Changed = true;
      }
    }
  }

  // ── Step 3: Report UnusedVariableWarning ─────────────────────────────────
  // A variable declared in the body that's never in EverRead (collected
  // above, in Step 1) is never read anywhere. Flag it at its declaration site.
  // Emitted in source order: AllBodyDeclared is keyed by pointer, so
  // iterating it directly gave an address-dependent order that changed from
  // one analysis to the next in the same process (turf-fuzz's re-entrancy
  // check; turf-lsp saw it, the CLI hid it by sorting at print time).
  std::vector<std::pair<SourceLocation, const VariableSymbol *>> Unused;
  for (const VariableSymbol *Sym : AllBodyDeclared) {
    // A name starting with '_' says "deliberately unused" -- the convention
    // the warning's own hint recommends, which only became true once `_name`
    // lexed (LEC-003, FREEZE.md §6.17).
    if (!Sym->Name.empty() && Sym->Name[0] == '_')
      continue;
    if (!EverRead.count(Sym) && !ParamSymbols.count(Sym)) {
      auto LocIt = DeclLocMap.find(Sym);
      SourceLocation Loc = (LocIt != DeclLocMap.end()) ? LocIt->second : SourceLocation{0, 0};
      Unused.push_back({Loc, Sym});
    }
  }
  std::sort(Unused.begin(), Unused.end(), [](const auto &A, const auto &B) {
    if (A.first.Line != B.first.Line)
      return A.first.Line < B.first.Line;
    if (A.first.Col != B.first.Col)
      return A.first.Col < B.first.Col;
    return A.second->Name < B.second->Name;
  });
  for (const auto &[Loc, Sym] : Unused)
    UnusedVariableWarning(Loc, Sym->Name).emit();

  // ── Step 4: Report DeadStoreWarning ──────────────────────────────────────
  // Walk each block again, simulating the live set from LiveOut[B] backward.
  // At each write (def) to variable V: if V is NOT in the current live set
  // at that point, the store is dead.
  for (size_t b = 0; b < N; ++b) {
    // current = set of variables live AFTER the current statement
    // We start at the end of the block with LiveOut[b] and walk backward.
    LiveSet Current = LiveOut[b];
    // Same statement list as Step 1: a `defer` at its exits, not its site.
    const auto &Stmts = Blocks[b]->getStatementsWithDeferredRuns();
    // For dead-store detection we need statement-level granularity:
    // re-walk in statement order, maintaining a "live after" set that
    // shrinks when we pass a def and grows when we pass a use.
    LiveSet LiveAfter = LiveOut[b];
    LiveAfter.insert(ReadInTest[b].begin(), ReadInTest[b].end());
    for (const VariableSymbol *Sym : readByStep(*Blocks[b]))
      LiveAfter.insert(Sym);
    for (size_t s = Stmts.size(); s-- > 0;) {
      if (dynamic_cast<DeferExprAST *>(Stmts[s]))
        continue;
      // This statement's reads and defs as ONE ordered event list. They used
      // to be two separate lists applied "reads, then defs", which is wrong
      // exactly for a read-modify-write: `x += 1` reads x and then defines it,
      // so walking backward the def must be applied first (x is not live
      // before it by virtue of the def) and the read after (x IS live before
      // it, because the statement uses the old value). Applying the read
      // first and letting the def erase it made the PREVIOUS store to x look
      // dead -- `mut x: int = 0; x += 1; return x;` warned about `= 0`.
      struct Event { bool IsDef; SourceLocation Loc; const VariableSymbol *Sym; };
      std::vector<Event> Events;
      collectReadsAndDefs(Stmts[s],
        [&](SourceLocation L, const VariableSymbol *S) { Events.push_back({false, L, S}); },
        [&](SourceLocation L, const VariableSymbol *S) { Events.push_back({true, L, S}); });

      for (size_t e = Events.size(); e-- > 0;) {
        const Event &Ev = Events[e];
        if (!Ev.IsDef) {
          LiveAfter.insert(Ev.Sym);
          continue;
        }
        // A def whose target is NOT live after it is a dead store. Only
        // locals (in AllBodyDeclared), not parameters.
        if (AllBodyDeclared.count(Ev.Sym) && !LiveAfter.count(Ev.Sym) &&
            !BindingSyms.count(Ev.Sym) &&
            // A variable that is never read at all is already reported once,
            // by Step 3 ("declared but never used"); a second "assigned but
            // never read" for its initializer is the same finding twice.
            EverRead.count(Ev.Sym) &&
            // `_name`: same "deliberately unused" convention as Step 3.
            !(!Ev.Sym->Name.empty() && Ev.Sym->Name[0] == '_')) {
          // The declaration's own initializer: the variable IS read, so
          // "never read" would misdescribe it. An array declared with no
          // initializer holds its zero-filled storage, which nothing wrote:
          // there is no store to report.
          const VariableSymbol *Declared = nullptr;
          bool HasInitializer = true;
          if (const auto *Vd = dynamic_cast<const VarDeclExprAST *>(Stmts[s])) {
            Declared = sem::getResolvedSymbol(*Vd);
          } else if (const auto *Ad = dynamic_cast<const ArrayDeclExprAST *>(Stmts[s])) {
            Declared = sem::getResolvedSymbol(*Ad);
            HasInitializer = !Ad->getInitList().empty() || Ad->getInitExpr();
          }
          if (Declared != Ev.Sym) {
            DeadStoreWarning(Ev.Loc, Ev.Sym->Name).emit();
          } else if (HasInitializer) {
            // A type holding a reference needs its initializer (E128), so
            // the hint offers no declaration without one.
            std::string TypeName = Ev.Sym->Type ? Ev.Sym->Type->getName() : "";
            if (TypeName.find('&') != std::string::npos)
              TypeName.clear();
            DeadInitializerWarning(Ev.Loc, Ev.Sym->Name, TypeName).emit();
          }
        }
        LiveAfter.erase(Ev.Sym);
      }
      for (const VariableSymbol *Sym : readIfTryFails(Stmts[s]))
        LiveAfter.insert(Sym);
    }
  }
}

// ─── ConstructorFieldAssignmentPass ──────────────────────────────────────────

namespace {

// Walks an expression and fires onFieldDef(fieldName) for every direct
// `self.<field> = expr` / `self.<field> += expr` assignment found -- NOT
// `self.a.b = x` or `self.arr[i] = x` (the LHS must be a FieldAccessExprAST
// directly on `self`, nothing nested further), and NOT through a helper
// function call (`self.setup()`) -- this is intraprocedural only, same
// conservative scope as MutatesSelfField() (Resolver.cpp) already uses for
// the closely-related "does this method mutate self" scan. Mirrors
// AnalysisVisitor's exact traversal shape above (same node types recursed
// into) so every place a `self.field = ...` could legally appear inside a
// constructor body is actually reached.
//
// An ASTChildWalker (LEC-005): overrides only the three forms that DEFINE a
// field and the one container (`recover`) whose children must not all count.
class SelfFieldDefVisitor : public ASTChildWalker {
  std::function<void(const std::string &)> onFieldDef;

  // Returns the field name if LHS is exactly `self.<field>`, else nullptr.
  static const std::string *asSelfFieldName(const ExprAST *LHS) {
    const auto *FA = dynamic_cast<const FieldAccessExprAST *>(LHS);
    if (!FA)
      return nullptr;
    const auto *Base = dynamic_cast<const VariableExprAST *>(FA->getBase());
    if (!Base || Base->getName() != "self")
      return nullptr;
    return &FA->getFieldName();
  }

public:
  explicit SelfFieldDefVisitor(std::function<void(const std::string &)> cb)
      : onFieldDef(std::move(cb)) {}

  void visitAssignment(AssignmentExprAST &Node) override {
    visitChild(Node.getRHS());
    if (const auto *F = asSelfFieldName(Node.getLHS()))
      onFieldDef(*F);
    else
      visitChild(Node.getLHS());
  }

  void visitCompoundAssignment(CompoundAssignmentExprAST &Node) override {
    visitChild(Node.getRHS());
    if (const auto *F = asSelfFieldName(Node.getLHS()))
      onFieldDef(*F);
    else
      visitChild(Node.getLHS());
  }

  void visitPostfixExpr(PostfixExprAST &Node) override {
    // `self.field++`/`--` -- not a realistic constructor pattern, but
    // handled for consistency: it both reads and re-assigns the field,
    // so it counts as a def the same way a compound assignment does.
    if (const auto *F = asSelfFieldName(Node.getOperand()))
      onFieldDef(*F);
    else
      visitChild(Node.getOperand());
  }

  // `g() recover run { self.b = 2; }`: only the WRAPPED expression counts. A
  // `recover run` block must diverge (E066 "Non-diverging 'recover run'"), so a
  // field assigned inside it is not assigned on the path that continues -- the
  // walker's default would walk the block and wrongly count it. This used to
  // be right only by accident (the base class's no-op); now it is a decision.
  void visitRecoverExpr(RecoverExprAST &Node) override {
    visitChild(Node.getWrapped());
  }

  // Everything else -- including a `defer`red `self.field = ...` cleanup line
  // (LANG-003) -- takes ASTChildWalker's recursion.
};

} // namespace

void ConstructorFieldAssignmentPass::runOnCFG(
    CFG &Cfg, const std::string &StructName,
    const std::vector<std::string> &RequiredFields,
    SourceLocation ConstructorLoc) {
  const auto &Blocks = Cfg.getBlocks();
  size_t N = Blocks.size();
  if (N == 0 || RequiredFields.empty())
    return;

  using FieldSet = std::unordered_set<std::string>;
  const FieldSet AllFields(RequiredFields.begin(), RequiredFields.end());

  std::unordered_map<const TurfBasicBlock *, size_t> index;
  for (size_t i = 0; i < N; ++i)
    index[Blocks[i].get()] = i;

  TurfBasicBlock *Entry = Cfg.getEntryBlock();
  size_t entryIdx = Entry && index.count(Entry) ? index[Entry] : 0;

  // ── Dataflow (mirrors DefiniteAssignmentPass exactly) ─────────────────────
  // Transfer : OUT[b] = IN[b] ∪ FieldsAssignedIn(b)
  // Meet     : IN[b]  = ∩ OUT[pred] for all predecessors p
  // Entry IN starts empty (nothing is assigned before the constructor
  // starts); every other block starts at the universal set (AllFields) so
  // intersection with real predecessor data is what narrows it down.
  std::vector<FieldSet> IN(N), OUT(N);
  for (size_t i = 0; i < N; ++i)
    if (i != entryIdx)
      IN[i] = AllFields;

  auto computeOUT = [&](size_t b) {
    FieldSet cur = IN[b];
    for (ExprAST *Stmt : Blocks[b]->getStatements()) {
      SelfFieldDefVisitor V([&](const std::string &Field) { cur.insert(Field); });
      if (Stmt)
        const_cast<ExprAST *>(static_cast<const ExprAST *>(Stmt))->accept(V);
    }
    return cur;
  };
  for (size_t i = 0; i < N; ++i)
    OUT[i] = computeOUT(i);

  bool changed = true;
  while (changed) {
    changed = false;
    for (size_t b = 0; b < N; ++b) {
      if (b == entryIdx)
        continue;

      FieldSet newIN = AllFields;
      bool hasPred = false;
      for (size_t p = 0; p < N; ++p) {
        bool isPred = false;
        for (const auto *succ : Blocks[p]->getSuccessors()) {
          if (index.count(succ) && index.at(succ) == b) {
            isPred = true;
            break;
          }
        }
        if (!isPred)
          continue;
        hasPred = true;
        FieldSet intersected;
        for (const auto &f : newIN)
          if (OUT[p].count(f))
            intersected.insert(f);
        newIN = std::move(intersected);
      }
      if (!hasPred)
        continue;

      if (newIN != IN[b]) {
        IN[b] = newIN;
        OUT[b] = computeOUT(b);
        changed = true;
      }
    }
  }

  // ── Check: is every field assigned on every path to the CFG's exit? ──────
  // Cfg.getExitBlock() is the single virtual sink every return AND the
  // natural fall-through end of the function already target (CFGBuilder::
  // buildCFG links a terminator-less final block to it too) -- its fixed-
  // point IN set is exactly "assigned on every path from entry to the end
  // of the constructor". A totally unreachable exit (e.g. an infinite loop
  // with no return -- already reported separately by InfiniteLoopWarning/
  // MissingReturnError) leaves IN at its initial universal value, which
  // conservatively reports no missing fields rather than a confusing
  // second diagnostic for the same root cause.
  TurfBasicBlock *ExitBB = Cfg.getExitBlock();
  FieldSet AssignedOnEveryPath = AllFields;
  if (ExitBB && index.count(ExitBB))
    AssignedOnEveryPath = IN[index.at(ExitBB)];

  std::vector<std::string> Missing;
  for (const auto &Field : RequiredFields)
    if (!AssignedOnEveryPath.count(Field))
      Missing.push_back(Field);

  if (!Missing.empty())
    IncompleteConstructorError(ConstructorLoc, StructName, Missing).raise();
}

// ─── NullabilityPass (LANG-002) ──────────────────────────────────────────────
// See src/analysis/Analysis.h's class doc comment for the overall shape (a
// DefiniteAssignmentPass-style forward dataflow, but two-state: a symbol is
// either in the current NonNullSet ("proven non-null here") or it isn't
// ("not proven" -- covers both "still nullable" and "just compared null").

// What is proven non-null at a program point: `&?T` (and, with E188 on,
// raw-pointer) variables by symbol, and since AN-4 field paths
// (`h.next`, NullablePlace::fieldPathKey()). A field path's fact is
// forgotten at every call (a callee may write any field it can reach), at
// an assignment to any field of the same name (another reference may name
// the same struct), at a write to an element or a whole struct value, and
// when its root variable is assigned. AllPaths is the lattice top a block
// starts from before the dataflow reaches it: every path proven.
struct NonNullSet {
  std::unordered_set<const VariableSymbol *> Vars;
  std::unordered_set<std::string> Paths;
  bool AllPaths = false;

  NonNullSet() = default;
  /// The top: every one of @p Vars, and every path.
  template <class It>
  NonNullSet(It B, It E) : Vars(B, E), AllPaths(true) {}

  size_t count(const VariableSymbol *S) const { return Vars.count(S); }
  void insert(const VariableSymbol *S) { Vars.insert(S); }
  void erase(const VariableSymbol *S) { Vars.erase(S); }

  bool hasPath(const std::string &K) const { return AllPaths || Paths.count(K); }
  void addPath(const std::string &K) {
    if (!AllPaths)
      Paths.insert(K);
  }
  // At the top nothing is removed: the top only stands for a block the
  // dataflow has not reached yet, and a reached one starts below it.
  void erasePath(const std::string &K) { Paths.erase(K); }
  void clearPaths() {
    AllPaths = false;
    Paths.clear();
  }
  /// Every path that names field @p Field at any depth (`.next`).
  void erasePathsWithField(const std::string &Field) {
    const std::string Seg = "." + Field;
    for (auto It = Paths.begin(); It != Paths.end();) {
      const size_t At = It->find(Seg);
      bool Hit = false;
      for (size_t P = At; P != std::string::npos; P = It->find(Seg, P + 1))
        if (P + Seg.size() == It->size() || (*It)[P + Seg.size()] == '.') {
          Hit = true;
          break;
        }
      It = Hit ? Paths.erase(It) : std::next(It);
    }
  }
  /// Every path through root @p Root (`<root>.`).
  void erasePathsFrom(const std::string &Root) {
    const std::string Prefix = Root + ".";
    for (auto It = Paths.begin(); It != Paths.end();)
      It = It->compare(0, Prefix.size(), Prefix) == 0 ? Paths.erase(It) : std::next(It);
  }
  /// Adds every fact of @p O.
  void addAll(const NonNullSet &O) {
    Vars.insert(O.Vars.begin(), O.Vars.end());
    AllPaths |= O.AllPaths;
    if (AllPaths)
      Paths.clear();
    else
      Paths.insert(O.Paths.begin(), O.Paths.end());
  }
  /// Takes the path facts of @p O, keeping these variables.
  void takePaths(const NonNullSet &O) {
    Paths = O.Paths;
    AllPaths = O.AllPaths;
  }

  bool operator==(const NonNullSet &O) const {
    return Vars == O.Vars && AllPaths == O.AllPaths && (AllPaths || Paths == O.Paths);
  }
  bool operator!=(const NonNullSet &O) const { return !(*this == O); }
};

namespace {

// Set intersection -- the meet operation at a CFG merge point. A symbol
// proven non-null along only ONE of two incoming paths is NOT proven
// non-null at the merge (FREEZE-adjacent §8 LANG-002 wording: "meet =
// join-to-Nullable on disagreement" -- absence from the intersection IS
// that join, under this pass's two-state simplification). The same for
// field paths, where the top (AllPaths) meets to the other side.
NonNullSet meetNonNull(const NonNullSet &A, const NonNullSet &B) {
  NonNullSet R;
  for (const VariableSymbol *S : A.Vars)
    if (B.Vars.count(S))
      R.Vars.insert(S);
  if (A.AllPaths && B.AllPaths)
    R.AllPaths = true;
  else if (A.AllPaths)
    R.Paths = B.Paths;
  else if (B.AllPaths)
    R.Paths = A.Paths;
  else
    for (const auto &K : A.Paths)
      if (B.Paths.count(K))
        R.Paths.insert(K);
  return R;
}

// AN-4: every node the TypeChecker marked (AnalysisFacts::NeedsNonNull) that the
// reporting walk checked. A marked node it never reached (one inside a
// `defer`, which runs at the scope's exits) is reported afterwards, so no
// mark goes unchecked.
thread_local std::unordered_set<const ExprAST *> *CheckedMarks = nullptr;

// The CFG NullabilityPass is analysing, for the regions it holds.
thread_local const CFG *AnalysedCFG = nullptr;

// Where a region in the block being evaluated records what holds as it leaves;
// null in a deferred statement, which leaves for no block of its own.
thread_local ExitFacts<NonNullSet> *RegionExits = nullptr;

// A call the visitor does not see in evaluation order: an overloaded
// operator, `[]` or `[]=`, or a `for ... in` loop's iteration. A statement
// with one is evaluated with no field facts and forgets them after; a plain
// call (FuncCall, MethodCall) forgets them where it is evaluated.
class HiddenCallFinder : public ASTChildWalker {
public:
  bool Hidden = false;
  bool Call = false;
  bool Assigns = false;
  void visitFuncCall(FuncCallExprAST &N) override {
    Call = true;
    ASTChildWalker::visitFuncCall(N);
  }
  void visitAssignment(AssignmentExprAST &N) override {
    Assigns = true;
    ASTChildWalker::visitAssignment(N);
  }
  void visitMethodCall(MethodCallExprAST &N) override {
    Call = true;
    ASTChildWalker::visitMethodCall(N);
  }
  void visitBinary(BinaryExprAST &N) override {
    Hidden |= sem::operatorTarget(N) || sem::notOperatorTarget(N);
    ASTChildWalker::visitBinary(N);
  }
  void visitUnary(UnaryExprAST &N) override {
    Hidden |= sem::operatorTarget(N) != nullptr;
    ASTChildWalker::visitUnary(N);
  }
  void visitCompoundAssignment(CompoundAssignmentExprAST &N) override {
    Hidden |= sem::operatorTarget(N) != nullptr;
    ASTChildWalker::visitCompoundAssignment(N);
  }
  void visitPostfixExpr(PostfixExprAST &N) override {
    Hidden |= sem::operatorTarget(N) != nullptr;
    ASTChildWalker::visitPostfixExpr(N);
  }
  void visitArrayAccess(ArrayAccessExprAST &N) override {
    Hidden |= sem::indexGetTarget(N) || sem::indexSetTarget(N);
    ASTChildWalker::visitArrayAccess(N);
  }
  void visitForEach(ForEachExprAST &N) override {
    Hidden = true;
    ASTChildWalker::visitForEach(N);
  }
};

// Set while a deferred statement is checked at one of the exits of its block
// (runDeferred()), with the place of that exit when it is a statement.
thread_local bool InDeferredRun = false;
thread_local SourceLocation DeferredRunAt{};

// A check around the `defer` may not hold where its statement runs.
void hintInDefer(PossibleNullDereferenceError &Err, const std::string &Name) {
  if (InDeferredRun)
    Err.withHint("Check it inside the deferred statement, which runs when the block ends: "
                 "`defer if " + Name + " != null { ... };`.");
}

// The tracked variables assigned so far in the statement being evaluated.
thread_local std::vector<const VariableSymbol *> Reassigned;

// Reports a marked node no reporting walk reached.
class UncheckedMarkFinder : public ASTChildWalker {
public:
  void check(const ExprAST &N) {
    if (!needsNonNull(N.getNodeID()) || (CheckedMarks && CheckedMarks->count(&N)))
      return;
    const std::string Name = NullablePlace::spelling(&N);
    UnnarrowedNullableCastError(NullablePlace::location(&N), Name.empty() ? "this value" : Name,
                                UnnarrowedNullableCastError::Use::Deferred, nonNullSpelling(&N))
        .raise();
  }
  // `&Node` for a `&?Node` variable or field path; empty when its type is not known here.
  static std::string nonNullSpelling(const ExprAST *E) {
    const TurfType *T = placeType(E);
    if (!T || !T->isNullableReference())
      return "";
    const auto *P = dynamic_cast<const TurfPointerType *>(T);
    const TurfType *Pointee = P ? P->getPointee().get() : nullptr;
    if (!Pointee)
      return "";
    return Pointee->isArray() ? "&(" + Pointee->getName() + ")" : "&" + Pointee->getName();
  }
  static const TurfType *placeType(const ExprAST *E) {
    if (const auto *V = dynamic_cast<const VariableExprAST *>(E)) {
      const auto &Sym = sem::resolvedSymbol(*V);
      return Sym ? Sym->Type.get() : nullptr;
    }
    if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E)) {
      const TurfType *Base = placeType(FA->getBase());
      if (const auto *P = dynamic_cast<const TurfPointerType *>(Base))
        Base = P->getPointee().get();
      const TurfStructType *ST = escapeStructOf(Base);
      TurfTypePtr FieldTy = ST ? ST->getFieldType(FA->getFieldName()) : nullptr;
      return FieldTy.get();
    }
    return nullptr;
  }
  void visitVariable(VariableExprAST &N) override { check(N); }
  void visitFieldAccess(FieldAccessExprAST &N) override {
    check(N);
    ASTChildWalker::visitFieldAccess(N);
  }
};

bool isTrackedNullableRef(const VariableSymbol *Sym) {
  return Sym && Sym->Type && Sym->Type->isNullableReference();
}

// AN-1 (E188): a raw-pointer variable (`T*`, `ptr`). Tracked like a `&?T`
// when E188 is on, but an unproven dereference through it is a warning: a
// raw pointer is unchecked by design. `self` is never null and never tracked.
bool isTrackedRawPointer(const VariableSymbol *Sym) {
  return Sym && Sym->Type && Sym->Type->isPointer() && !Sym->Type->isReference() &&
         !Sym->Type->isNullableReference() && Sym->Name != "self" &&
         LintLevels::levelOf("E188") != LintLevels::Level::Allow;
}

// A dereference of tracked `Sym` (named `Name`) at `Loc` that the NonNullSet
// does not cover: E087's error for a `&?T`, E188's warning for a raw pointer.
void reportUnprovenDereference(const VariableSymbol *Sym, const std::string &Name,
                               const std::string &Member, SourceLocation Loc,
                               PossibleNullDereferenceError::Member Kind) {
  if (isTrackedNullableRef(Sym)) {
    PossibleNullDereferenceError Err(Loc, Name, Member, Kind);
    hintInDefer(Err, Name);
    if (InDeferredRun && DeferredRunAt.Line)
      Err.withRelated(DeferredRunAt, "the deferred statement runs when this leaves its block, and `" +
                                         Name + "` may be `null` then");
    else
      Err.withRelated({Sym->DeclLoc.Line, Sym->DeclLoc.Col, Loc.Filename}, "declared here");
    Err.raise();
    return;
  }
  if (IsLibStdWarningLocation(Loc.Filename))
    return;
  RawPointerMaybeNullWarning W(Loc, Name);
  W.withRelated({Sym->DeclLoc.Line, Sym->DeclLoc.Col, Loc.Filename}, "declared here");
  W.emit();
}

// Collects every &?T-typed VariableSymbol* touched anywhere in the function
// -- both body-declared locals (VarDeclExprAST) and PARAMETERS, discovered
// the same way AnalysisVisitor discovers parameter reads elsewhere in this
// file: a parameter never gets its own VarDeclExprAST in the body, but any
// VariableExprAST read of it still carries a Resolver-attached
// ResolvedSymbol, so scanning reads finds it too. A &?T parameter that is
// never read anywhere has nothing to narrow or check, so missing it here is
// harmless by construction.
//
// An ASTChildWalker (LEC-005): a symbol touched only where this visitor did
// not look (inside a `recover`) was never Tracked, and an empty Tracked set
// makes NullabilityPass skip the whole function.
class NullableRefCollector : public ASTChildWalker {
  void addIfTracked(const VariableSymbol *Sym) {
    if (isTrackedNullableRef(Sym) || isTrackedRawPointer(Sym))
      Tracked.insert(Sym);
  }

public:
  std::unordered_set<const VariableSymbol *> Tracked;
  /// AN-4: some node is marked AnalysisFacts::NeedsNonNull.
  bool HasMarks = false;

  void visitVariable(VariableExprAST &Node) override {
    HasMarks |= needsNonNull(Node.getNodeID());
    addIfTracked(sem::getResolvedSymbol(Node));
  }
  void visitFieldAccess(FieldAccessExprAST &Node) override {
    HasMarks |= needsNonNull(Node.getNodeID());
    ASTChildWalker::visitFieldAccess(Node);
  }
  void visitVarDecl(VarDeclExprAST &Node) override {
    addIfTracked(sem::getResolvedSymbol(Node));
    visitChild(Node.getInitializer());
  }
  // Every other node kind -- `defer` (LANG-003: a symbol only ever touched
  // inside one must still be Tracked or the whole pass skips it), `recover`,
  // `unsafe`, loops, calls, patterns -- takes ASTChildWalker's recursion.
};

// If exactly one of LHS/RHS is a literal `null` and the other is a bare,
// TRACKED variable reference, returns that variable's symbol -- the only
// shape this pass narrows on (direct comparison), per LANG-002's own
// "deliberately intraprocedural... narrowing from direct comparisons only"
// scoping (§8's Risks paragraph). Anything else (a field access compared to
// null, a function call's result, two variables compared to each other)
// returns nullptr -- correctly falls through to "no narrowing", never a
// false claim of safety.
const VariableSymbol *nullNarrowCandidate(
    const ExprAST *LHS, const ExprAST *RHS,
    const std::unordered_set<const VariableSymbol *> &Tracked) {
  const ExprAST *VarSide = nullptr;
  if (dynamic_cast<const NullExprAST *>(RHS))
    VarSide = LHS;
  else if (dynamic_cast<const NullExprAST *>(LHS))
    VarSide = RHS;
  else
    return nullptr;
  const auto *VE = dynamic_cast<const VariableExprAST *>(VarSide);
  if (!VE)
    return nullptr;
  const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
  if (!Sym || !Tracked.count(Sym))
    return nullptr;
  return Sym;
}

// Is `RHS`'s VALUE provably non-null, given the CURRENT NonNullSet `In`, for
// the purpose of updating a tracked &?T variable's own state at a
// VarDecl/Assignment? Three shapes are recognized -- anything else is
// conservatively Nullable:
//   - a literal `null`                          -> never non-null
//   - `&expr` (AddressOfExprAST)                 -> always non-null (&T)
//   - a bare variable reference, either another
//     TRACKED &?T (copy its current state) or a
//     plain `&T` (always non-null, widening in)  -> as described
// A function call, field access, or any other expression shape defaults to
// Nullable -- this pass only ever tracks VARIABLE state (DESIGN_NOTES.md
// §1's own framing), never a general expression's provenance.
bool classifyRHSNonNull(const ExprAST *RHS, const NonNullSet &In,
                        const std::unordered_set<const VariableSymbol *> &Tracked) {
  if (!RHS)
    return false;
  if (dynamic_cast<const NullExprAST *>(RHS))
    return false;
  if (dynamic_cast<const AddressOfExprAST *>(RHS))
    return true;
  // A conversion keeps whether its operand can be null (`mem::alloc(n) to
  // int*`, `&x to int*`).
  if (const auto *C = dynamic_cast<const CastExprAST *>(RHS))
    return classifyRHSNonNull(C->getOperand(), In, Tracked);
  // An enum's VALUES / NAMES table is a static array, never null.
  if (dynamic_cast<const ScopeAccessExprAST *>(RHS))
    return true;
  // The garbage-collected allocators panic when memory runs out.
  if (const auto *FC = dynamic_cast<const FuncCallExprAST *>(RHS))
    if (const auto *Callee = dynamic_cast<const VariableExprAST *>(FC->getCallee()))
      if (!sem::getResolvedCallTarget(*FC) &&
          (Callee->getName() == "gc_alloc" || Callee->getName() == "gc_alloc_zeroed" ||
           Callee->getName() == "gc_realloc"))
        return true;
  // An allocation written in Turf (`mem::alloc`) panics instead of returning
  // null; an `extern` one (`malloc`) may return null.
  if (const ResolverFunctionSymbol *F = OwnershipAnnotation::calledFunction(*RHS))
    return OwnershipAnnotation::acquires(*F) && !F->IsExtern;
  // AN-4: a field path proven non-null here.
  if (auto Key = NullablePlace::fieldPathKey(RHS))
    return In.hasPath(*Key);
  if (const auto *VE = dynamic_cast<const VariableExprAST *>(RHS)) {
    if (VE->getName() == "self")
      return true;
    const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
    if (!Sym)
      return false;
    if (Tracked.count(Sym))
      return In.count(Sym) != 0;
    if (Sym->Type && Sym->Type->isReference() && !Sym->Type->isNullableReference())
      return true; // a plain &T widening in is always non-null
    return false;
  }
  return false;
}

// The dataflow over the blocks of a function or of one region of it. Defined after
// NarrowingVisitor, which also runs it on a `recover run` block.
void runNullabilityDataflow(const std::vector<TurfBasicBlock *> &Blocks,
                            const std::unordered_set<const VariableSymbol *> &Tracked,
                            const NonNullSet &EntryIn, bool Report = true,
                            ExitFacts<NonNullSet> *Outer = nullptr);

/**
 * @brief Evaluates ONE statement/expression against an incoming NonNullSet,
 *        both (a) computing the narrowed sets that hold when it evaluates
 *        true/false (only meaningful for a genuine branch CONDITION -- every
 *        other statement kind sets OnTrue == OnFalse == its own single
 *        resulting map) and (b) -- when DoReport is true -- raising
 *        PossibleNullDereferenceError/UnnarrowedNullableCastError for any
 *        unguarded `&?T` use found along the way.
 *
 * Mirrors AnalysisVisitor's own shape exactly (a plain ASTVisitor subclass,
 * one instance per sub-expression, recursing via `Node.accept(*this)`) --
 * NOT the dynamic_cast-chain style CFG.cpp itself uses -- so this reuses the
 * codebase's existing tree-walking idiom for a pass instead of introducing
 * a second one. `checkOnly()` is the recursion helper for an operand that
 * ISN'T itself a condition (an ordinary sub-expression, e.g. a function
 * call's arguments): it still needs full recursive checking, but its own
 * narrowing outcome is irrelevant to the caller and discarded.
 *
 * DoReport is threaded through so this SAME logic can run twice per block,
 * exactly like DefiniteAssignmentPass's own two-step shape (Analysis.cpp,
 * `runOnCFG` above): once silently, during fixed-point dataflow (an
 * intermediate, not-yet-converged IN set must never raise a real user-
 * facing diagnostic), and once for real after convergence, using the final
 * fixed-point IN sets.
 */
class NarrowingVisitor : public ASTVisitor {
  const std::unordered_set<const VariableSymbol *> &Tracked;
  bool DoReport;

  // Evaluates sub-expression @p E (not itself a condition here): checks
  // it, and keeps what it does to the field facts (a call in it forgets
  // them; a `&&`/`||` inside it holds either outcome, so the meet). What it
  // tests of a variable is not kept, what it assigns is.
  void sub(const ExprAST *E) {
    if (!E)
      return;
    const size_t From = Reassigned.size();
    NarrowingVisitor V(OnTrue, Tracked, DoReport);
    const_cast<ExprAST *>(E)->accept(V);
    keepEffects(meetNonNull(V.OnTrue, V.OnFalse), From);
  }

  // What evaluating a sub-expression, from @p From on in Reassigned, leaves:
  // the field facts @p After has, and no fact of a variable it assigned that
  // After lacks (`(q = p) == null`, #420).
  void keepEffects(const NonNullSet &After, size_t From) {
    OnTrue.takePaths(After);
    OnFalse.takePaths(After);
    for (size_t I = From; I < Reassigned.size(); ++I)
      if (!After.count(Reassigned[I])) {
        OnTrue.erase(Reassigned[I]);
        OnFalse.erase(Reassigned[I]);
      }
  }

  // What is proven here and stays true however @p E evaluates: only an
  // assignment changes a variable, and only one or a call changes a field. A
  // null test inside E loses a fact on the side that found null (`p == null
  // give 0 otherwise 1`, with `p` proven before), where it still holds.
  NonNullSet keptAcross(ExprAST &E) const {
    HiddenCallFinder Changes;
    E.accept(Changes);
    if (Changes.Assigns)
      return NonNullSet();
    NonNullSet Kept = OnTrue;
    if (Changes.Call || Changes.Hidden)
      Kept.clearPaths();
    return Kept;
  }

  // A call may write any field it can reach.
  void forgetPaths() {
    OnTrue.clearPaths();
    OnFalse.clearPaths();
  }

  void markChecked(const ExprAST *E) {
    if (DoReport && CheckedMarks)
      CheckedMarks->insert(E);
  }

  // AN-4: @p Base, a marked field path, is read through (`.member`).
  void requireDeref(const ExprAST *Base, const std::string &Member,
                    PossibleNullDereferenceError::Member Kind, SourceLocation Loc) {
    if (!Base || !needsNonNull(Base->getNodeID()))
      return;
    auto Key = NullablePlace::fieldPathKey(Base);
    if (!Key)
      return;
    markChecked(Base);
    if (DoReport && !OnTrue.hasPath(*Key)) {
      PossibleNullDereferenceError Err(Loc, NullablePlace::spelling(Base), Member, Kind);
      hintInDefer(Err, NullablePlace::spelling(Base));
      Err.raise();
    }
  }

  // AN-4: @p E, a marked variable or field path, is used as a `&T`.
  void requireConverted(const ExprAST &E) {
    if (!needsNonNull(E.getNodeID()) || (CheckedMarks && CheckedMarks->count(&E)))
      return;
    markChecked(&E);
    if (!DoReport)
      return;
    bool Proven = false;
    if (auto Key = NullablePlace::fieldPathKey(&E))
      Proven = OnTrue.hasPath(*Key);
    else if (const auto *V = dynamic_cast<const VariableExprAST *>(&E))
      Proven = !sem::getResolvedSymbol(*V) || !Tracked.count(sem::getResolvedSymbol(*V)) ||
               OnTrue.count(sem::getResolvedSymbol(*V));
    if (!Proven)
      UnnarrowedNullableCastError(NullablePlace::location(&E), NullablePlace::spelling(&E),
                                  InDeferredRun ? UnnarrowedNullableCastError::Use::Deferred
                                                : UnnarrowedNullableCastError::Use::Converted,
                                  UncheckedMarkFinder::nonNullSpelling(&E))
          .raise();
  }

public:
  NonNullSet OnTrue, OnFalse;

  NarrowingVisitor(const NonNullSet &In,
                   const std::unordered_set<const VariableSymbol *> &Tracked,
                   bool DoReport)
      : Tracked(Tracked), DoReport(DoReport), OnTrue(In), OnFalse(In) {}

  void visitBinary(BinaryExprAST &Node) override {
    if (Node.getOp() == TOK_AND) {
      NarrowingVisitor L(OnTrue, Tracked, DoReport);
      const_cast<ExprAST *>(Node.getLHS())->accept(L);
      NarrowingVisitor R(L.OnTrue, Tracked, DoReport); // RHS runs only if LHS true
      const_cast<ExprAST *>(Node.getRHS())->accept(R);
      OnTrue = R.OnTrue;
      OnFalse = meetNonNull(L.OnFalse, R.OnFalse);
      return;
    }
    if (Node.getOp() == TOK_OR) {
      NarrowingVisitor L(OnTrue, Tracked, DoReport);
      const_cast<ExprAST *>(Node.getLHS())->accept(L);
      NarrowingVisitor R(L.OnFalse, Tracked, DoReport); // RHS runs only if LHS false
      const_cast<ExprAST *>(Node.getRHS())->accept(R);
      OnFalse = R.OnFalse;
      OnTrue = meetNonNull(L.OnTrue, R.OnTrue);
      return;
    }
    // `!x` (parsed as `x != true`) proves what x does, the other way round.
    if (Node.IsDesugaredNot && !sem::notOperatorTarget(Node)) {
      const NonNullSet Kept = keptAcross(Node);
      NarrowingVisitor X(OnTrue, Tracked, DoReport);
      const_cast<ExprAST *>(Node.getLHS())->accept(X);
      OnTrue = X.OnFalse;
      OnFalse = X.OnTrue;
      OnTrue.addAll(Kept);
      OnFalse.addAll(Kept);
      return;
    }
    if (Node.getOp() == TOK_EQ || Node.getOp() == TOK_NEQ) {
      // AN-4: `h.next != null` narrows the field path.
      const ExprAST *PathSide = dynamic_cast<const NullExprAST *>(Node.getRHS())
                                    ? Node.getLHS()
                                    : dynamic_cast<const NullExprAST *>(Node.getLHS())
                                          ? Node.getRHS()
                                          : nullptr;
      if (auto Key = PathSide ? NullablePlace::fieldPathKey(PathSide) : std::nullopt) {
        sub(PathSide);
        NonNullSet T = OnTrue, F = OnTrue;
        if (Node.getOp() == TOK_NEQ) { T.addPath(*Key); F.erasePath(*Key); }
        else                          { T.erasePath(*Key); F.addPath(*Key); }
        OnTrue = std::move(T);
        OnFalse = std::move(F);
        return;
      }
      if (const VariableSymbol *Sym =
              nullNarrowCandidate(Node.getLHS(), Node.getRHS(), Tracked)) {
        NonNullSet T = OnTrue, F = OnTrue;
        if (Node.getOp() == TOK_NEQ) { T.insert(Sym); F.erase(Sym); }
        else                          { T.erase(Sym);  F.insert(Sym); }
        OnTrue = std::move(T);
        OnFalse = std::move(F);
        return;
      }
    }
    sub(Node.getLHS());
    sub(Node.getRHS());
  }

  void visitVariable(VariableExprAST &Node) override { requireConverted(Node); }

  void visitFieldAccess(FieldAccessExprAST &Node) override {
    // The receiver is what may be null, so the diagnostic points at it.
    requireDeref(Node.getBase(), Node.getFieldName(),
                 PossibleNullDereferenceError::Member::Field,
                 NullablePlace::location(Node.getBase()));
    sub(Node.getBase());
    requireConverted(Node);
    if (const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase())) {
      const VariableSymbol *Sym = sem::getResolvedSymbol(*BaseVar);
      if (Sym && Tracked.count(Sym) && !OnTrue.count(Sym) && DoReport)
        reportUnprovenDereference(Sym, BaseVar->getName(), Node.getFieldName(),
                                  BaseVar->getLoc(), PossibleNullDereferenceError::Member::Field);
    }
  }

  void visitCast(CastExprAST &Node) override {
    const TurfTypePtr DestTy = sem::destType(Node);
    const TurfType *Dest = DestTy.get();
    // `r to &T` makes a non-null reference; `r to T` (any other destination
    // of a tracked `&?T`) copies the value out. Both read through r.
    const bool ToValue = Dest && !dynamic_cast<const TurfPointerType *>(Dest) &&
                         Dest->getName() != "ptr" && Dest->getName() != "string";
    // AN-4: `h.next to &Node` / `h.next to Node`, the field path marked by
    // the TypeChecker, is proven like a variable operand.
    if (const ExprAST *Op = Node.getOperand(); Op && needsNonNull(Op->getNodeID())) {
      if (auto Key = NullablePlace::fieldPathKey(Op)) {
        markChecked(Op);
        if (DoReport && !OnTrue.hasPath(*Key))
          UnnarrowedNullableCastError(NullablePlace::location(Op), NullablePlace::spelling(Op), ToValue, Dest ? Dest->getName() : "")
              .raise();
      }
    }
    sub(Node.getOperand());
    if (Dest && ((Dest->isReference() && !Dest->isNullableReference()) || ToValue)) {
      if (const auto *BaseVar =
              dynamic_cast<const VariableExprAST *>(Node.getOperand())) {
        const VariableSymbol *Sym = sem::getResolvedSymbol(*BaseVar);
        if (Sym && isTrackedNullableRef(Sym) && Tracked.count(Sym) && !OnTrue.count(Sym) &&
            DoReport)
          UnnarrowedNullableCastError(NullablePlace::location(BaseVar), BaseVar->getName(), ToValue, Dest->getName())
              .raise();
      }
    }
  }

  void visitVarDecl(VarDeclExprAST &Node) override {
    sub(Node.getInitializer());
    const VariableSymbol *Sym = sem::getResolvedSymbol(Node);
    if (Sym) {
      const std::string Root = std::to_string(reinterpret_cast<std::uintptr_t>(Sym));
      OnTrue.erasePathsFrom(Root);
      OnFalse.erasePathsFrom(Root);
    }
    if (Sym && Tracked.count(Sym) && Node.getInitializer()) {
      NonNullSet Updated = OnTrue;
      if (classifyRHSNonNull(Node.getInitializer(), OnTrue, Tracked))
        Updated.insert(Sym);
      else
        Updated.erase(Sym);
      OnTrue = OnFalse = std::move(Updated);
    }
  }

  void visitAssignment(AssignmentExprAST &Node) override {
    sub(Node.getRHS());
    // AN-4: what the write does to the field facts. A rebound reference or
    // pointer moves only the paths through it; a struct or array value
    // written whole may be what another reference points at, as may an
    // element; a field write may land in any struct with that field.
    const bool StoredNonNull = classifyRHSNonNull(Node.getRHS(), OnTrue, Tracked);
    if (const auto *LV = dynamic_cast<const VariableExprAST *>(Node.getLHS())) {
      const VariableSymbol *LSym = sem::getResolvedSymbol(*LV);
      if (LSym && LSym->Type && LSym->Type->isPointer()) {
        if (auto Root = NullablePlace::rootKey(LV)) {
          OnTrue.erasePathsFrom(*Root);
          OnFalse.erasePathsFrom(*Root);
        }
      } else {
        forgetPaths();
      }
    } else if (const auto *LF = dynamic_cast<const FieldAccessExprAST *>(Node.getLHS())) {
      sub(LF); // the write reads through its base first
      OnTrue.erasePathsWithField(LF->getFieldName());
      OnFalse.erasePathsWithField(LF->getFieldName());
      if (auto Key = NullablePlace::fieldPathKey(LF); Key && StoredNonNull) {
        OnTrue.addPath(*Key);
        OnFalse.addPath(*Key);
      }
      return;
    } else {
      forgetPaths();
    }
    if (const auto *LV = dynamic_cast<const VariableExprAST *>(Node.getLHS())) {
      const VariableSymbol *Sym = sem::getResolvedSymbol(*LV);
      if (Sym && Tracked.count(Sym)) {
        Reassigned.push_back(Sym);
        NonNullSet Updated = OnTrue;
        if (classifyRHSNonNull(Node.getRHS(), OnTrue, Tracked))
          Updated.insert(Sym);
        else
          Updated.erase(Sym);
        OnTrue = OnFalse = std::move(Updated);
        return;
      }
    }
    sub(Node.getLHS());
  }

  void visitCompoundAssignment(CompoundAssignmentExprAST &Node) override {
    sub(Node.getRHS()); // runs first, as in a plain assignment (codegen)
    sub(Node.getLHS());
  }
  void visitPostfixExpr(PostfixExprAST &Node) override {
    sub(Node.getOperand());
  }
  void visitUnary(UnaryExprAST &Node) override {
    sub(Node.getOperand());
  }
  void visitTry(TryExprAST &Node) override { // LEC-004
    sub(Node.getOperand());
  }
  void visitAddressOf(AddressOfExprAST &Node) override {
    sub(Node.getOperand());
  }
  void visitReturn(ReturnExprAST &Node) override {
    sub(Node.getVal());
  }
  void visitFuncCall(FuncCallExprAST &Node) override {
    sub(Node.getCallee());
    for (const auto &A : Node.getArgs())
      sub(A.get());
    forgetPaths();
  }
  void visitMethodCall(MethodCallExprAST &Node) override {
    requireDeref(Node.getBase(), Node.getMethod(),
                 PossibleNullDereferenceError::Member::Method,
                 NullablePlace::location(Node.getBase()));
    sub(Node.getBase());
    // `q.bump()` dereferences `q` as surely as `q.val` does: the receiver is
    // the callee's `self`. Only the field form was checked at first, so a
    // method call on a null `&?T` compiled and faulted. A UFCS call hands the
    // receiver over as an ordinary first argument (`fn total(p: &?Node)`
    // called as `q.total()`), which reads nothing here, unless the callee
    // takes the struct by value and Codegen loads it (ufcsLoadsReceiver()).
    if (sem::getResolvedCallTarget(Node) &&
        (!sem::resolvedViaUFCS(Node) || sem::ufcsLoadsReceiver(Node))) {
      if (const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase())) {
        const VariableSymbol *Sym = sem::getResolvedSymbol(*BaseVar);
        if (Sym && Tracked.count(Sym) && !OnTrue.count(Sym) && DoReport)
          reportUnprovenDereference(Sym, BaseVar->getName(), Node.getMethod(),
                                    BaseVar->getLoc(), PossibleNullDereferenceError::Member::Method);
      }
    }
    for (const auto &A : Node.getArgs())
      sub(A.get());
    forgetPaths();
  }
  void visitArrayAccess(ArrayAccessExprAST &Node) override {
    sub(Node.getBase());
    sub(Node.getIndex());
    // Indexing through a raw pointer reads or writes what it points to.
    if (const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase())) {
      const VariableSymbol *Sym = sem::getResolvedSymbol(*BaseVar);
      if (Sym && isTrackedRawPointer(Sym) && Tracked.count(Sym) && !OnTrue.count(Sym) &&
          DoReport)
        reportUnprovenDereference(Sym, BaseVar->getName(), "", BaseVar->getLoc(),
                                  PossibleNullDereferenceError::Member::Field);
    }
  }
  void visitSlice(SliceExprAST &Node) override { // #418
    sub(Node.getBase());
    sub(Node.getStart());
    sub(Node.getEnd());
  }
  void visitArrayLiteral(ArrayLiteralExprAST &Node) override {
    for (const auto &E : Node.getElements())
      sub(E.get());
  }
  void visitArrayDecl(ArrayDeclExprAST &Node) override {
    for (const auto &I : Node.getInitList())
      sub(I.get());
    if (Node.getInitExpr())
      sub(Node.getInitExpr().get());
  }
  // `c give a otherwise b`. An `if` statement never reaches here, its branches
  // are blocks of the CFG; a ternary is inside a statement, so each value is
  // checked here with what the condition proves on the way to it. Before this,
  // the base class's empty visitIf() left both unchecked, and
  // `b give p.v otherwise 0` read through a null `p` (#415).
  void visitIf(IfExprAST &Node) override {
    const NonNullSet Kept = keptAcross(Node);
    NonNullSet Next = OnTrue;
    std::optional<NonNullSet> True, False;
    auto Value = [&](const ExprAST *E, const NonNullSet &In) {
      NarrowingVisitor V(In, Tracked, DoReport);
      if (E)
        const_cast<ExprAST *>(E)->accept(V);
      True = True ? meetNonNull(*True, V.OnTrue) : V.OnTrue;
      False = False ? meetNonNull(*False, V.OnFalse) : V.OnFalse;
    };
    for (const auto &Branch : Node.getBranches()) {
      NarrowingVisitor Cond(Next, Tracked, DoReport);
      Branch.Cond->accept(Cond);
      Cond.OnTrue.addAll(Kept);
      Cond.OnFalse.addAll(Kept);
      Value(Branch.Body.get(), Cond.OnTrue);
      Next = Cond.OnFalse;
    }
    Value(Node.getElse(), Next);
    OnTrue = std::move(*True);
    OnFalse = std::move(*False);
    OnTrue.addAll(Kept);
    OnFalse.addAll(Kept);
  }
  // The CFG holds a `compare` statement's arms on edges of their own. One used
  // as a value is inside a statement, so its arms are walked here: each starts
  // from what holds when the headers above it did not match, and its value from
  // what its guards proved.
  void visitCompare(CompareExprAST &Node) override {
    sub(Node.getSubject());
    if (!Node.isValue())
      return;
    const size_t From = Reassigned.size();
    NonNullSet Next = OnTrue;
    std::optional<NonNullSet> After;
    for (const auto &Arm : Node.getArms()) {
      std::optional<NonNullSet> Matched;
      for (size_t K = 0; K < Arm.Values.size(); ++K) {
        NarrowingVisitor Pattern(Next, Tracked, DoReport);
        if (!dynamic_cast<const StructPatternExprAST *>(Arm.Values[K].get()))
          Arm.Values[K]->accept(Pattern);
        NonNullSet Here = meetNonNull(Pattern.OnTrue, Pattern.OnFalse);
        if (K < Arm.Guards.size() && Arm.Guards[K]) {
          NarrowingVisitor Guard(Here, Tracked, DoReport);
          Arm.Guards[K]->accept(Guard);
          Next = meetNonNull(Next, Guard.OnFalse);
          Here = Guard.OnTrue;
        }
        Matched = Matched ? meetNonNull(*Matched, Here) : Here;
      }
      NarrowingVisitor Body(Matched ? *Matched : Next, Tracked, DoReport);
      Arm.Body->accept(Body);
      const NonNullSet Out = meetNonNull(Body.OnTrue, Body.OnFalse);
      After = After ? meetNonNull(*After, Out) : Out;
    }
    if (After)
      keepEffects(*After, From);
  }

  // `if (g() recover run { return p.val; })`: the block is inside a condition,
  // so its statements are a region of the CFG (CFGRegion), entered with the
  // facts that hold where the wrapped expression failed. A `recover run`
  // block must diverge (E066), so nothing it does reaches the code after it:
  // OnTrue/OnFalse stay those of the wrapped expression's success path. A
  // `break` or `continue` in it does reach other blocks, with what holds there
  // (RegionExits), so it is analysed in the silent rounds too (#421).
  //
  // The block of a statement (recoverBlockInCFG()) is a branch of the
  // statement graph and is analysed there.
  void visitRecoverExpr(RecoverExprAST &Node) override {
    sub(Node.getWrapped());
    sub(Node.getProduceExpr());
    if (!Node.getBlock() || recoverBlockInCFG(Node.getNodeID()) || (!DoReport && !RegionExits))
      return;
    const CFGRegion *Region = AnalysedCFG->regionOf(&Node);
    if (!Region)
      llvm::report_fatal_error("Internal error: a `recover ... run` block in a condition has no "
                               "region in its function's CFG.");
    for (uint64_t Id : Region->RecoverBlocks)
      markRecoverBlockInCFG(Id);
    runNullabilityDataflow(Region->Blocks, Tracked, OnTrue, DoReport, RegionExits);
  }
};

struct NarrowedStatement {
  NonNullSet OnTrue, OnFalse;
};

NarrowedStatement evalStatement(const ExprAST *Stmt, const NonNullSet &In,
                                const std::unordered_set<const VariableSymbol *> &Tracked,
                                bool DoReport) {
  if (!Stmt)
    return {In, In};
  HiddenCallFinder Calls;
  const_cast<ExprAST *>(Stmt)->accept(Calls);
  NonNullSet Start = In;
  if (Calls.Hidden)
    Start.clearPaths();
  // A `recover` block's own statements are evaluated inside this one.
  auto Outer = std::exchange(Reassigned, {});
  NarrowingVisitor V(Start, Tracked, DoReport);
  const_cast<ExprAST *>(Stmt)->accept(V);
  Reassigned = std::move(Outer);
  if (Calls.Hidden) {
    V.OnTrue.clearPaths();
    V.OnFalse.clearPaths();
  }
  return {V.OnTrue, V.OnFalse};
}

// `for x in l` reads through a `&?` collection once, on the way in.
void checkIterated(const ExprAST *E, const NonNullSet &In) {
  const TurfTypePtr T = E ? ReadModel().typeOf(E->getNodeID()) : nullptr;
  if (!T || !T->isNullableReference())
    return;
  bool Proven = false;
  if (auto Key = NullablePlace::fieldPathKey(E))
    Proven = In.hasPath(*Key);
  else if (const auto *V = dynamic_cast<const VariableExprAST *>(E))
    Proven = In.count(sem::getResolvedSymbol(*V)) != 0;
  if (Proven)
    return;
  PossibleNullDereferenceError Err(E->hasSpan() ? E->getSpan() : NullablePlace::location(E),
                                   PossibleNullDereferenceError::Iterated{},
                                   NullablePlace::isPlace(E) ? NullablePlace::spelling(E) : "",
                                   T->getName());
  if (NullablePlace::isPlace(E))
    hintInDefer(Err, NullablePlace::spelling(E));
  Err.raise();
}

// The variables a statement assigns, at any depth.
class AssignedVariables : public ASTChildWalker {
public:
  std::unordered_set<const VariableSymbol *> Found;
  void visitAssignment(AssignmentExprAST &N) override {
    if (const auto *V = dynamic_cast<const VariableExprAST *>(N.getLHS()))
      Found.insert(sem::getResolvedSymbol(*V));
    ASTChildWalker::visitAssignment(N);
  }
};

// What of @p In holds after @p Stmt however it was evaluated: a variable it does
// not assign, and a field when nothing in it can write one.
NonNullSet keptBy(ExprAST *Stmt, const NonNullSet &In) {
  NonNullSet Kept = In;
  AssignedVariables Assigned;
  Stmt->accept(Assigned);
  for (const VariableSymbol *Sym : Assigned.Found)
    Kept.erase(Sym);
  HiddenCallFinder Changes;
  Stmt->accept(Changes);
  if (Changes.Assigns || Changes.Call || Changes.Hidden)
    Kept.clearPaths();
  return Kept;
}

// What a statement did by the time it failed: the call its `recover ... run { }`
// wraps, or (OfTry) the operand of a `try`. The `recover` block itself has not
// run, and neither has an assignment of the result (`p = next(p) recover run {
// p.val; ... }` still has the old `p`).
class EffectsBeforeFailure : public HiddenCallFinder {
  const bool OfTry;
  size_t Handlers = 0;

public:
  explicit EffectsBeforeFailure(bool OfTry) : OfTry(OfTry) {}
  std::vector<const VariableSymbol *> Assigned;
  void visitTry(TryExprAST &N) override {
    HiddenCallFinder::visitTry(N);
    Handlers += OfTry;
  }
  void visitRecoverExpr(RecoverExprAST &N) override {
    visitChild(N.getWrapped());
    visitChild(N.getProduceExpr());
    Handlers += !OfTry && N.getBlock();
  }
  void visitAssignment(AssignmentExprAST &N) override {
    const size_t Before = Handlers;
    visitChild(N.getRHS());
    if (Handlers == Before) {
      Assigns = true;
      if (const auto *V = dynamic_cast<const VariableExprAST *>(N.getLHS()))
        Assigned.push_back(sem::getResolvedSymbol(*V));
    }
    visitChild(N.getLHS());
  }
};

// A `defer`'s statement, run at one exit of its block with @p In proven there;
// returns what is proven after it (#418). A field proven before it does not
// count inside it (FREEZE.md 6.6).
NonNullSet runDeferred(ExprAST *Stmt, const NonNullSet &In,
                       const std::unordered_set<const VariableSymbol *> &Tracked, bool DoReport,
                       SourceLocation At) {
  const bool OwnFlow = hasOwnFlow(Stmt);
  struct SetExits {
    ExitFacts<NonNullSet> *Saved = std::exchange(RegionExits, nullptr);
    ~SetExits() { RegionExits = Saved; }
  } NoExits;
  if (DoReport) {
    // It is checked again at each exit, so what an earlier one marked as
    // checked does not count here. The blocks this marks as held by a CFG are
    // held by one only this function sees.
    std::unordered_set<const ExprAST *> Fresh;
    auto *SavedMarks = std::exchange(CheckedMarks, &Fresh);
    const bool SavedRun = std::exchange(InDeferredRun, true);
    const SourceLocation SavedAt = std::exchange(DeferredRunAt, At);
    AnalysisFacts *F = Facts();
    const auto SavedBlocks = F ? F->RecoverBlockInCFG : std::unordered_set<uint64_t>();
    struct Restore {
      std::function<void()> Do;
      ~Restore() { Do(); }
    } OnExit{[&] {
      if (F)
        F->RecoverBlockInCFG = SavedBlocks;
      DeferredRunAt = SavedAt;
      InDeferredRun = SavedRun;
      CheckedMarks = SavedMarks;
      if (SavedMarks)
        SavedMarks->insert(Fresh.begin(), Fresh.end());
    }};
    NonNullSet Inside = In;
    Inside.clearPaths();
    if (OwnFlow) {
      const CFGRegion *Region = AnalysedCFG->regionOf(Stmt); // the same at each exit
      for (uint64_t Id : Region->RecoverBlocks)
        markRecoverBlockInCFG(Id);
      runNullabilityDataflow(Region->Blocks, Tracked, Inside);
    } else {
      evalStatement(Stmt, Inside, Tracked, true);
    }
  }
  if (OwnFlow)
    return keptBy(Stmt, In);
  const NarrowedStatement After = evalStatement(Stmt, In, Tracked, false);
  return meetNonNull(After.OnTrue, After.OnFalse);
}

void runNullabilityDataflow(const std::vector<TurfBasicBlock *> &Blocks,
                            const std::unordered_set<const VariableSymbol *> &Tracked,
                            const NonNullSet &EntryIn, bool Report,
                            ExitFacts<NonNullSet> *Outer) {
  const auto Evaluate = [&](const TurfBasicBlock &BB, const NonNullSet &In, bool DoReport) {
    BlockFacts<NonNullSet> Out;
    struct SetExits {
      ExitFacts<NonNullSet> *Saved;
      ~SetExits() { RegionExits = Saved; }
    } Restore{std::exchange(RegionExits, &Out.Exits)};

    NonNullSet Cur = In;
    const auto WhereItFails = [&](const ExprAST *Stmt, bool OfTry) {
      NonNullSet Left = Cur;
      EffectsBeforeFailure Failed(OfTry);
      const_cast<ExprAST *>(Stmt)->accept(Failed);
      for (const VariableSymbol *Sym : Failed.Assigned)
        Left.erase(Sym);
      if (Failed.Assigns || Failed.Call || Failed.Hidden)
        Left.clearPaths();
      return Left;
    };
    if (BB.FailedStatement)
      Cur = WhereItFails(BB.FailedStatement, false);
    // Each statement, and each deferred one where it runs: at the exits of its
    // block, with what is proven there.
    const auto &Stmts = BB.getStatements();
    NarrowedStatement Last{Cur, Cur};
    SourceLocation At{};
    size_t Next = 0;
    const auto Evaluate = [&](ExprAST *Stmt) {
      if (const TryExit *Exit = DoReport ? AnalysedCFG->getTryExit(Stmt) : nullptr) {
        NonNullSet Leaving = WhereItFails(Stmt, true);
        for (ExprAST *Run : Exit->Runs)
          Leaving = runDeferred(Run, Leaving, Tracked, true, Exit->Loc);
      }
      Last = evalStatement(Stmt, Cur, Tracked, DoReport);
      if (Last.OnTrue == Last.OnFalse) {
        Cur = Last.OnTrue;
        return;
      }
      // A condition decides nothing for the statement after it: `p != null &&
      // yes();` goes on with a null `p` too (#421).
      const NonNullSet Kept = Stmt ? keptBy(Stmt, Cur) : Cur;
      Cur = meetNonNull(Last.OnTrue, Last.OnFalse);
      Cur.addAll(Kept);
    };
    for (ExprAST *Stmt : BB.getStatementsWithDeferredRuns()) {
      if (Next < Stmts.size() && Stmts[Next] == Stmt) {
        ++Next;
        if (dynamic_cast<const DeferExprAST *>(Stmt))
          continue;
        Evaluate(Stmt);
        if (const auto *Ret = dynamic_cast<const ReturnExprAST *>(Stmt))
          At = Ret->getLoc();
      } else if (Stmt) {
        Cur = runDeferred(Stmt, Cur, Tracked, DoReport, At);
      }
    }
    // A `for`'s step is in no block's statements.
    if (const ForExprAST *For = BB.ForStep; For && For->getStep())
      Evaluate(const_cast<ExprAST *>(For->getStep()));
    if (BB.Region) {
      NonNullSet Leaving = Cur;
      for (ExprAST *Run : BB.OuterDeferredRuns)
        Leaving = runDeferred(Run, Leaving, Tracked, DoReport, BB.getTerminatorLoc());
      noteRegionExits(BB, Leaving, Out.Exits, meetNonNull);
    }
    if (const ForEachExprAST *Loop = DoReport ? BB.ForEachEntered : nullptr)
      checkIterated(Loop->getIterable(), Cur);
    // The two edges of a test start from its two outcomes. A `compare` header is
    // one too: its guard is the block's last statement.
    Out.Split = endsInTest(BB);
    Out.True = Out.Split ? std::move(Last.OnTrue) : std::move(Cur);
    Out.False = std::move(Last.OnFalse);
    return Out;
  };
  runForwardDataflow(Blocks, EntryIn, NonNullSet(Tracked.begin(), Tracked.end()), meetNonNull,
                     Evaluate, Report, Outer);
}

} // namespace

void NullabilityPass::runOnCFG(CFG &Cfg) {
  // Discover every &?T-typed symbol the function touches at all, across
  // every block -- the SAME approach DefiniteAssignmentPass uses for its own
  // "AllBodyDeclared" set (Step 0 above), just keyed on type instead of "was
  // this declared here" (see NullableRefCollector's own doc comment).
  NullableRefCollector Collector;
  auto collectNullable = [](const TurfBasicBlock &BB, NullableRefCollector &Into) {
    for (ExprAST *Stmt : BB.getStatements())
      if (Stmt) Stmt->accept(Into);
    if (BB.ForStep && BB.ForStep->getStep())
      const_cast<ExprAST *>(BB.ForStep->getStep())->accept(Into);
  };
  for (const auto &BB : Cfg.getBlocks())
    collectNullable(*BB, Collector);
  if (Collector.Tracked.empty() && !Collector.HasMarks)
    return; // nothing this pass could possibly flag -- skip the walk entirely
  std::unordered_set<const ExprAST *> Checked;
  CheckedMarks = &Checked;
  AnalysedCFG = &Cfg;
  struct Reset {
    ~Reset() {
      CheckedMarks = nullptr;
      AnalysedCFG = nullptr;
    }
  } ResetOnExit;
  std::vector<TurfBasicBlock *> Blocks;
  for (const auto &BB : Cfg.getBlocks())
    Blocks.push_back(BB.get());
  runNullabilityDataflow(Blocks, Collector.Tracked, NonNullSet());
  // AN-4: a mark the walk never reached, such as one inside a `defer`.
  if (Collector.HasMarks) {
    UncheckedMarkFinder Unchecked;
    for (const auto &BB : Cfg.getBlocks())
      for (ExprAST *Stmt : BB->getStatements())
        if (Stmt) Stmt->accept(Unchecked);
  }
}

// ═════════════════════════════════════════════════════════════════════════
// FDN-002 -- EscapePass (docs/development/changes/FDN-002.md, FREEZE.md
// §6.13/F-MEM-5). See EscapePass's own class doc comment, Analysis.h, for
// the rule; this is the implementation.
// ═════════════════════════════════════════════════════════════════════════
namespace {

// A place this pass tracks: a variable itself (Path "") or a reference
// stored at a fixed path inside a value variable -- `.head` in a struct
// local, `[0].next` in an array local. A path segment is `.field`, `[k]` for
// a constant index, or `[*]` for an index known only at run time. A key whose
// Path ends in `#` is a region marker: everything under that path was
// overwritten in this frame, so a parameter's implicit default no longer
// applies below it.
struct PlaceKey {
  const VariableSymbol *Sym;
  std::string Path;
  bool operator<(const PlaceKey &O) const {
    return Sym != O.Sym ? std::less<const VariableSymbol *>()(Sym, O.Sym) : Path < O.Path;
  }
  bool operator==(const PlaceKey &O) const { return Sym == O.Sym && Path == O.Path; }
};
using ProvMap = std::map<PlaceKey, RefProvenance>;

// A parameter (including `self`) or unsized-array (`T[]`) parameter is the
// only kind of symbol this pass ever gives an IMPLICIT provenance to (Param)
// when it has no explicit entry in the current map -- everything else
// (an ordinary local that hasn't been assigned yet on this path) is
// genuinely Unknown until something assigns it. `Type->isPointer()` covers
// &T/&?T (TurfReferenceType/TurfNullableReferenceType both derive from
// TurfPointerType) and `self`/raw T* (plain TurfPointerType) uniformly --
// see TurfReferenceType's own doc comment, Types.h, for why that hierarchy
// exists.
bool isUnsizedArrayParam(const VariableSymbol *Sym) {
  if (!Sym || !Sym->IsParameter)
    return false;
  const auto *AT = dynamic_cast<const ArrayType *>(Sym->Type.get());
  return AT && AT->isBorrowedView();
}

void collectRefPaths(const TurfType *T, const std::string &Prefix,
                     std::vector<std::string> &Out, int Depth);

// A `Slice<T>` whose elements are, or hold, references. The view itself never
// dangles, but its elements can refer into this frame, so it is followed as a
// handle: Stack when it may hold such an element.
bool isStoredViewOfRefs(const TurfType *T) {
  const auto *AT = dynamic_cast<const ArrayType *>(T);
  if (!AT || !AT->isStoredView())
    return false;
  std::vector<std::string> Refs;
  collectRefPaths(AT->getElementType(), "", Refs, 0);
  return !Refs.empty() || isStoredViewOfRefs(AT->getElementType());
}

bool isTrackableHandle(const VariableSymbol *Sym) {
  if (!Sym || !Sym->Type)
    return false;
  if (Sym->Type->isPointer())
    return true; // &T, &?T, self, raw T*
  return isUnsizedArrayParam(Sym) || isStoredViewOfRefs(Sym->Type.get());
}

// A cast destination that "loses" the type system's memory of where a
// pointer aliases -- `ptr` itself, or a raw `T*` (FREEZE.md §6.6 groups
// both in the same "raw-and-gated" row). Never true for &T/&?T, which stay
// tracked through a widening cast.
bool isRawPointerDest(const TurfType *T) {
  return T && T->isPointer() && !T->isReference() && !T->isNullableReference();
}

// ── Types along a path ──────────────────────────────────────────────────────
// A struct's fields, by the registered layout (what ConstructorFieldAssignment-
// Pass and codegen's default construction use). Null when unknown, which every
// caller below treats as "can't say" -- never as a reason to flag.
const TurfStructType *escapeStructOf(const TurfType *T) {
  if (const auto *ST = dynamic_cast<const TurfStructType *>(T))
    return ST;
  if (!T || !Symbols())
    return nullptr;
  TurfTypePtr Registered;
  if (dynamic_cast<const NamedType *>(T))
    Registered = Symbols()->LookupType(T->getName());
  else if (const auto *GT = dynamic_cast<const GenericType *>(T))
    Registered = Symbols()->LookupType(
        Monomorphize::instantiatedDeclName(GT->getBaseName(), GT->getTypeArgs()));
  return dynamic_cast<const TurfStructType *>(Registered.get());
}

bool isRefType(const TurfType *T) {
  return T && (T->isReference() || T->isNullableReference());
}

// A value aggregate: a struct or a sized array, whose storage is the
// variable's own (not a view, not a pointer).
bool isValueAggregate(const TurfType *T) {
  if (!T)
    return false;
  if (const auto *AT = dynamic_cast<const ArrayType *>(T))
    return AT->getSize() >= 0;
  return escapeStructOf(T) != nullptr;
}

// The type one segment below T: `.f` of a struct, `[k]`/`[*]` of a sized
// array. Null for anything else (a pointer would be a dereference: the
// result is no longer inside the variable's own storage).
const TurfType *stepType(const TurfType *T, const std::string &Seg) {
  if (!T || Seg.empty())
    return nullptr;
  if (Seg[0] == '[') {
    const auto *AT = dynamic_cast<const ArrayType *>(T);
    return AT && AT->getSize() >= 0 ? AT->getElementType() : nullptr;
  }
  if (const TurfStructType *ST = escapeStructOf(T))
    for (const auto &F : ST->getFields())
      if ("." + F.Name == Seg)
        return F.Type.get();
  return nullptr;
}

// Splits a path into its segments: ".own.next" -> {".own", ".next"}.
std::vector<std::string> pathSegments(const std::string &Path) {
  std::vector<std::string> Out;
  for (size_t I = 0; I < Path.size();) {
    size_t J = I + 1;
    while (J < Path.size() && Path[J] != '.' && Path[J] != '[')
      ++J;
    Out.push_back(Path.substr(I, J - I));
    I = J;
  }
  return Out;
}

const TurfType *typeAtPath(const VariableSymbol *Sym, const std::string &Path) {
  const TurfType *T = Sym ? Sym->Type.get() : nullptr;
  for (const auto &Seg : pathSegments(Path))
    T = stepType(T, Seg);
  return T;
}

// Every path, below a value of type T, at which a reference is stored by
// value: `.head`, `.inner.r`, `[0]`, `[1].next`. Capped: an aggregate
// bigger than this is simply not enumerated past the cap.
void collectRefPaths(const TurfType *T, const std::string &Prefix,
                     std::vector<std::string> &Out, int Depth = 0) {
  if (!T || Out.size() >= 256 || Depth > 16)
    return;
  if (isRefType(T)) {
    Out.push_back(Prefix);
    return;
  }
  if (const auto *AT = dynamic_cast<const ArrayType *>(T)) {
    if (AT->getSize() < 0)
      return;
    for (int I = 0; I < AT->getSize() && Out.size() < 256; ++I)
      collectRefPaths(AT->getElementType(), Prefix + "[" + std::to_string(I) + "]",
                      Out, Depth + 1);
    return;
  }
  if (const TurfStructType *ST = escapeStructOf(T))
    for (const auto &F : ST->getFields())
      collectRefPaths(F.Type.get(), Prefix + "." + F.Name, Out, Depth + 1);
}

// ── Reading a place ─────────────────────────────────────────────────────────
// What a place holds when the map has no entry for it: a parameter handle,
// and a reference inside a by-value parameter, hold what the caller gave
// (Param); everything else is Unknown until assigned.
RefProvenance implicitProv(const PlaceKey &K) {
  if (!K.Sym || !K.Sym->IsParameter)
    return RefProvenance::Unknown;
  if (K.Path.empty())
    return isTrackableHandle(K.Sym) ? RefProvenance::Param : RefProvenance::Unknown;
  if (K.Path.find("[*]") != std::string::npos)
    return RefProvenance::Unknown;
  return isRefType(typeAtPath(K.Sym, K.Path)) ? RefProvenance::Param
                                              : RefProvenance::Unknown;
}

RefProvenance getPlace(const ProvMap &Map, const PlaceKey &K) {
  auto It = Map.find(K);
  if (It != Map.end())
    return It->second;
  // A region marker on this path or above it: overwritten in this frame.
  for (size_t Cut = 0; Cut <= K.Path.size(); ++Cut) {
    if (Cut < K.Path.size() && Cut != 0 && K.Path[Cut] != '.' && K.Path[Cut] != '[')
      continue;
    if (Map.count({K.Sym, K.Path.substr(0, Cut) + "#"}))
      return RefProvenance::Unknown;
  }
  return implicitProv(K);
}

// Stack on some path reaching here: flagged at every sink.
bool isStackish(std::optional<RefProvenance> P) {
  return P == RefProvenance::Stack || P == RefProvenance::MayStack;
}

// Two paths' provenance for one place, merged: equal stays, a Stack on
// either side makes MayStack, any other disagreement is Unknown.
RefProvenance mergeProv(RefProvenance A, RefProvenance B) {
  if (A == B)
    return A;
  if (isStackish(A) || isStackish(B))
    return RefProvenance::MayStack;
  return RefProvenance::Unknown;
}

std::optional<RefProvenance> known(RefProvenance P) {
  if (P == RefProvenance::Unknown)
    return std::nullopt;
  return P;
}

std::optional<RefProvenance> lookupProv(const VariableSymbol *Sym,
                                        const ProvMap &Map) {
  if (!Sym)
    return std::nullopt;
  return known(getPlace(Map, {Sym, ""}));
}

// The place inside a value variable that E names -- `h`, `h.head`,
// `a[0].next`, `a[i]` (Exact false) -- with its type. nullopt when E is not
// inside one variable's own storage: rooted at a reference or a view,
// passing through a pointer, an `operator []`, or anything but a variable.
struct ValuePlace {
  const VariableSymbol *Sym;
  std::string Path;
  bool Exact;
  const TurfType *Type;
};

std::optional<ValuePlace> valuePlaceOf(const ExprAST *E) {
  if (const auto *VE = dynamic_cast<const VariableExprAST *>(E)) {
    const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
    if (!Sym || !Sym->Type || isTrackableHandle(Sym) || !isValueAggregate(Sym->Type.get()))
      return std::nullopt;
    return ValuePlace{Sym, "", true, Sym->Type.get()};
  }
  std::optional<ValuePlace> Base;
  std::string Seg;
  bool Exact = true;
  if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E)) {
    Base = valuePlaceOf(FA->getBase());
    Seg = "." + FA->getFieldName();
  } else if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(E)) {
    if (sem::indexGetTarget(*AA) || sem::indexSetTarget(*AA))
      return std::nullopt;
    Base = valuePlaceOf(AA->getBase());
    const auto *Num = dynamic_cast<const NumberExprAST *>(AA->getIndex());
    if (Num && Num->isInteger() && Num->getIntVal() >= 0) {
      Seg = "[" + std::to_string(Num->getIntVal()) + "]";
    } else {
      Seg = "[*]";
      Exact = false;
    }
  } else {
    return std::nullopt;
  }
  if (!Base)
    return std::nullopt;
  const TurfType *T = stepType(Base->Type, Seg);
  if (!T)
    return std::nullopt;
  return ValuePlace{Base->Sym, Base->Path + Seg, Base->Exact && Exact, T};
}

std::optional<RefProvenance> classifyProvenance(const ExprAST *E, const ProvMap &Map);

bool isCollectionCall(const ResolverFunctionSymbol *Target);

// Whether a value of type T can hold an address at all: a positive list
// (scalars, `string`, an enum, and structs/sized arrays made only of those).
// A pointer, a reference, a view, a generic parameter, or a type whose layout
// is not registered can, so they answer false. With ExceptRefs, a `&T`/`&?T`
// inside counts as no address (the caller checks those itself).
bool typeHoldsNoAddress(const TurfType *T, bool ExceptRefs = false, int Depth = 0) {
  if (!T || Depth > 16)
    return false;
  if (T->isInt() || T->isInt32() || T->isDouble() || T->isBool() ||
      T->isNamed("char") || T->isNamed("string"))
    return true;
  if (ExceptRefs && isRefType(T))
    return true;
  if (T->isPointer())
    return false;
  if (dynamic_cast<const TurfEnumType *>(T))
    return true;
  if ((dynamic_cast<const NamedType *>(T) || T->isPayloadEnum()) && Symbols()) {
    const TurfTypePtr Registered = Symbols()->LookupType(T->getName());
    if (dynamic_cast<const TurfEnumType *>(Registered.get()))
      return true;
    if (const auto *PE = dynamic_cast<const TurfPayloadEnumType *>(Registered.get())) {
      for (const auto &V : PE->getVariantInfos())
        for (const auto &F : V.Fields)
          if (F.Type->getName() != T->getName() && // a tree of itself adds none
              !typeHoldsNoAddress(F.Type.get(), ExceptRefs, Depth + 1))
            return false;
      return true;
    }
  }
  if (const auto *AT = dynamic_cast<const ArrayType *>(T))
    return AT->getSize() >= 0 &&
           typeHoldsNoAddress(AT->getElementType(), ExceptRefs, Depth + 1);
  if (const TurfStructType *ST = escapeStructOf(T)) {
    for (const auto &F : ST->getFields())
      if (!typeHoldsNoAddress(F.Type.get(), ExceptRefs, Depth + 1))
        return false;
    return true;
  }
  return false;
}

// Whether argument Arg, passed for a parameter of type ParamTy, gives the
// callee no way into this frame: its type holds no address, or it is a
// reference this pass knows outlives the frame (Param/Heap), or a struct or
// array value whose every reference is one.
bool argOutlivesFrame(const ExprAST *Arg, const TurfType *ParamTy, const ProvMap &Map) {
  if (typeHoldsNoAddress(ParamTy))
    return true;
  auto P = classifyProvenance(Arg, Map);
  if (P == RefProvenance::Param || P == RefProvenance::Heap)
    return true;
  auto Place = valuePlaceOf(Arg);
  if (!Place || !Place->Exact || !ParamTy || ParamTy->isPointer())
    return false;
  std::vector<std::string> Refs;
  collectRefPaths(Place->Type, "", Refs);
  for (const auto &S : Refs) {
    RefProvenance R = getPlace(Map, {Place->Sym, Place->Path + S});
    if (R != RefProvenance::Param && R != RefProvenance::Heap)
      return false;
  }
  // Every reference is accounted for; nothing else in it may be an address
  // (a raw pointer field, a view).
  return typeHoldsNoAddress(Place->Type, /*ExceptRefs=*/true);
}

// Whether a call's reference result outlives this frame. A callee cannot
// return its own locals (E086 there), so its result can point into THIS
// frame only through an argument: when no argument can, the result is
// long-lived, and storing `&local` into it is an escape (owner decision
// 2026-10-12, found by turf-fuzz: `mut h: &N = mk(); h.next = &n;` compiled).
// Receiver is the method-call base, or null for a plain call.
bool callOutlivesFrame(const ResolverFunctionSymbol *T, const ExprAST *Receiver,
                       const std::vector<std::unique_ptr<ExprAST>> &Args,
                       const ProvMap &Map) {
  if (!T)
    return false;
  size_t First = 0;
  if (Receiver) {
    if (T->Params.empty() || !argOutlivesFrame(Receiver, T->Params[0].Type.get(), Map))
      return false;
    First = 1;
  }
  for (size_t I = 0; I < Args.size(); ++I) {
    const TurfType *PT =
        First + I < T->Params.size() ? T->Params[First + I].Type.get() : nullptr;
    if (!argOutlivesFrame(Args[I].get(), PT, Map))
      return false;
  }
  return true;
}

std::optional<RefProvenance> classifyAddressOfProvenance(const ExprAST *E,
                                                          const ProvMap &Map);

// Where the object a callee's reference parameter refers to lives, for the
// argument Arg: what a pointer argument points to, and for a value (a method's
// receiver, a `T[N]` passed as `T[]`) the value's own storage. A value that is
// no place at all, like a call's result, is a temporary of this frame.
std::optional<RefProvenance> referentProvenance(const ExprAST *Arg, const ProvMap &Map) {
  if (const auto *SE = dynamic_cast<const SliceExprAST *>(Arg))
    return referentProvenance(SE->getBase(), Map);
  const TurfTypePtr Ty = Arg ? ReadModel().typeOf(Arg->getNodeID()) : nullptr;
  if (!Ty || Ty->isPointer())
    return classifyProvenance(Arg, Map);
  // A `Slice<T>` handed on as a `T[]` refers to elements on the GC heap.
  if (const auto *AT = dynamic_cast<const ArrayType *>(Ty.get()); AT && AT->isStoredView())
    return RefProvenance::Heap;
  const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(Arg);
  if (dynamic_cast<const VariableExprAST *>(Arg) ||
      dynamic_cast<const FieldAccessExprAST *>(Arg) ||
      (AA && !sem::indexGetTarget(*AA)))
    return classifyAddressOfProvenance(Arg, Map);
  if ((dynamic_cast<const FuncCallExprAST *>(Arg) ||
       dynamic_cast<const MethodCallExprAST *>(Arg)) &&
      isValueAggregate(Ty.get()))
    return RefProvenance::Stack;
  return std::nullopt;
}

// ── What a callee returns ───────────────────────────────────────────────────
// The definitions a function's `return`s are read through: its return values,
// and the one value of each handle variable that is given one only once.
class ReturnScan : public ASTChildWalker {
public:
  std::vector<const ExprAST *> Returns;
  std::unordered_map<const VariableSymbol *, const ExprAST *> OneValue;
  std::unordered_set<const VariableSymbol *> Assigned;
  // Every value a variable is given, for a question about any of them.
  std::unordered_map<const VariableSymbol *, std::vector<const ExprAST *>> Values;
  bool BareReturn = false;

  void define(const VariableSymbol *Sym, const ExprAST *Value) {
    if (Sym && Value)
      Values[Sym].push_back(Value);
    if (Sym && Value && !OneValue.emplace(Sym, Value).second)
      Assigned.insert(Sym);
  }
  // A function declared inside this one has its own returns.
  void visitFuncDef(FuncDefExprAST &) override {}
  void visitReturn(ReturnExprAST &Node) override {
    if (Node.getVal())
      Returns.push_back(Node.getVal());
    else
      BareReturn = true;
    ASTChildWalker::visitReturn(Node);
  }
  void visitVarDecl(VarDeclExprAST &Node) override {
    define(sem::getResolvedSymbol(Node), Node.getInitializer());
    ASTChildWalker::visitVarDecl(Node);
  }
  void visitArrayDecl(ArrayDeclExprAST &Node) override {
    define(sem::resolvedSymbol(Node).get(), Node.getInitExpr().get());
    ASTChildWalker::visitArrayDecl(Node);
  }
  void visitAssignment(AssignmentExprAST &Node) override {
    if (const auto *VE = dynamic_cast<const VariableExprAST *>(Node.getLHS())) {
      Assigned.insert(sem::getResolvedSymbol(*VE));
      Values[sem::getResolvedSymbol(*VE)].push_back(Node.getRHS());
    } else if (auto Place = valuePlaceOf(Node.getLHS())) {
      Assigned.insert(Place->Sym);
    }
    ASTChildWalker::visitAssignment(Node);
  }
  // `for p in b` binds `p` to `seq.get(i)`, and `seq` to `b` (F-2).
  void visitForEach(ForEachExprAST &Node) override {
    const auto *Get = dynamic_cast<const MethodCallExprAST *>(Node.GetCall.get());
    const auto *Keys = dynamic_cast<const MethodCallExprAST *>(Node.KeysCall.get());
    if (Get && sem::getResolvedCallTarget(*Get) &&
        !(Keys && sem::getResolvedCallTarget(*Keys))) {
      define(sem::getResolvedValueVar(Node), Get);
      if (const auto *Seq = dynamic_cast<const VariableExprAST *>(Get->getBase()))
        define(sem::getResolvedSymbol(*Seq), Node.getIterable());
    }
    ASTChildWalker::visitForEach(Node);
  }
};

const ReturnedFrom &returnedFrom(const FuncDefExprAST *Decl);

// The parameter E's value refers into, and where, reading E in the function
// Scan describes: `p`, `&p.f`, a value place `p.f` handed on as a receiver, a
// variable or a call that comes down to one of these. False for anything else.
bool originOf(const ExprAST *E, const ReturnScan &Scan, ReturnedFrom &Out, int Depth = 0) {
  if (!E || Depth > 32)
    return false;
  std::string Path;
  while (true) {
    if (const auto *AO = dynamic_cast<const AddressOfExprAST *>(E)) {
      E = AO->getOperand();
      if (dynamic_cast<const VariableExprAST *>(E))
        return false; // the variable's own slot
    } else if (const auto *CE = dynamic_cast<const CastExprAST *>(E)) {
      if (!isRefType(sem::destType(*CE).get()))
        return false;
      E = CE->getOperand();
    } else if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E)) {
      Path = "." + FA->getFieldName() + Path;
      E = FA->getBase();
    } else if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(E)) {
      if (sem::indexGetTarget(*AA) || sem::indexSetTarget(*AA))
        return false;
      Path = "[*]" + Path;
      E = AA->getBase();
    } else if (const auto *SE = dynamic_cast<const SliceExprAST *>(E)) {
      E = SE->getBase(); // a view of the same elements
    } else {
      break;
    }
  }
  ReturnedFrom Base;
  if (const auto *VE = dynamic_cast<const VariableExprAST *>(E)) {
    const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
    if (!Sym || Scan.Assigned.count(Sym) || !isTrackableHandle(Sym))
      return false;
    if (Sym->IsParameter) {
      Base.Param = VE->getName();
      Base.Paths.insert("");
    } else {
      auto It = Scan.OneValue.find(Sym);
      if (It == Scan.OneValue.end() || !originOf(It->second, Scan, Base, Depth + 1))
        return false;
    }
  } else {
    // A call: what the callee returns, below the argument it comes from.
    const ResolverFunctionSymbol *T = nullptr;
    const ExprAST *Receiver = nullptr;
    const std::vector<std::unique_ptr<ExprAST>> *Args = nullptr;
    if (const auto *FC = dynamic_cast<const FuncCallExprAST *>(E)) {
      T = sem::getResolvedCallTarget(*FC);
      Args = &FC->getArgs();
    } else if (const auto *MC = dynamic_cast<const MethodCallExprAST *>(E)) {
      T = sem::getResolvedCallTarget(*MC);
      Receiver = MC->getBase();
      Args = &MC->getArgs();
    }
    if (!T || !T->Decl || !isRefType(T->ReturnType.get()))
      return false;
    const ReturnedFrom Callee = returnedFrom(T->Decl);
    size_t I = 0;
    while (I < T->Params.size() && T->Params[I].Name != Callee.Param)
      ++I;
    if (Callee.Param.empty() || I == T->Params.size())
      return false;
    const size_t First = Receiver ? 1 : 0;
    const ExprAST *Arg = I < First                        ? Receiver
                         : I - First < Args->size() ? (*Args)[I - First].get()
                                                          : nullptr;
    ReturnedFrom At;
    if (!originOf(Arg, Scan, At, Depth + 1))
      return false;
    Base.Param = At.Param;
    for (const auto &P : At.Paths)
      for (const auto &Q : Callee.Paths)
        Base.Paths.insert(P + Q);
  }
  if (!Out.Param.empty() && Out.Param != Base.Param)
    return false;
  Out.Param = Base.Param;
  for (const auto &P : Base.Paths)
    Out.Paths.insert(P + Path);
  return Out.Paths.size() <= 64;
}

// A function that calls itself has no fact while it is being looked at, so a
// recursive `return` gives none.
const ReturnedFrom &returnedFrom(const FuncDefExprAST *Decl) {
  static const ReturnedFrom None;
  AnalysisFacts *F = Facts();
  if (!F || !Decl || !Decl->getBody())
    return None;
  auto [It, New] = F->Returned.emplace(Decl, ReturnedFrom());
  if (!New)
    return It->second;
  ReturnScan Scan;
  Scan.visitChild(const_cast<ExprAST *>(static_cast<const ExprAST *>(Decl->getBody())));
  ReturnedFrom R;
  bool Known = !Scan.BareReturn;
  for (const ExprAST *V : Scan.Returns)
    // `null` points nowhere: the other returns decide.
    Known = Known && (dynamic_cast<const NullExprAST *>(V) || originOf(V, Scan, R));
  if (!Known)
    R = ReturnedFrom();
  return F->Returned[Decl] = std::move(R);
}

// Whether every path of R, below a parameter of type ParamTy, is an address
// inside the object that parameter refers to. Every path has to step through
// value storage only: one across a reference (`&p.next.val`) leaves the object,
// and one whose types are not known is not trusted. A raw pointer parameter
// other than `self` is `unsafe` code's own.
bool staysInObject(const TurfType *ParamTy, const ReturnedFrom &R) {
  const auto *View = dynamic_cast<const ArrayType *>(ParamTy);
  const auto *Ptr = dynamic_cast<const TurfPointerType *>(ParamTy);
  if (!isRefType(ParamTy) && !(Ptr && R.Param == "self") && !(View && View->isBorrowedView()))
    return false;
  for (const std::string &Path : R.Paths) {
    if (Path.empty())
      continue;
    std::vector<std::string> Segs = pathSegments(Path);
    size_t I = 0;
    const TurfType *Ty = Ptr ? Ptr->getPointee().get() : nullptr;
    if (View && Segs[0][0] == '[') {
      Ty = View->getElementType();
      I = 1;
    }
    for (; Ty && I < Segs.size(); ++I)
      Ty = stepType(Ty, Segs[I]);
    // A reference read out of the object points wherever it was set to.
    if (!Ty || Ty->isPointer())
      return false;
  }
  return true;
}

// The parameter of T a call's result points into, or nullopt: the callee
// returns it, or an address inside the object it refers to (staysInObject()).
// A callee whose result is a value (`return self.v;` of an `int`) returns a
// copy, which points nowhere.
std::optional<size_t> returnsIntoParam(const ResolverFunctionSymbol &T) {
  if (!isRefType(T.ReturnType.get()))
    return std::nullopt;
  const ReturnedFrom &R = returnedFrom(T.Decl);
  size_t Index = 0;
  while (Index < T.Params.size() && T.Params[Index].Name != R.Param)
    ++Index;
  if (R.Param.empty() || Index == T.Params.size() ||
      !staysInObject(T.Params[Index].Type.get(), R))
    return std::nullopt;
  return Index;
}

// ── What a callee stores ────────────────────────────────────────────────────
const char *const KeptPath = ".(kept)"; // inside a collection
const char *const SomewherePath = ".?"; // an unknown number of steps further
const char *const ErrorPath = ".(error)"; // in an error's payload (Into is empty)

const StoredFrom &storedFrom(const ResolverFunctionSymbol &T);
bool isCollectionMutatorCall(const MethodCallExprAST &Node);

// A call's target and operands, a method's receiver being its parameter 0.
struct CallParts {
  const ResolverFunctionSymbol *Target = nullptr;
  std::string Name; // as written at the call
  const ExprAST *Receiver = nullptr;
  const std::vector<std::unique_ptr<ExprAST>> *Args = nullptr;

  explicit CallParts(const FuncCallExprAST &C)
      : Target(sem::getResolvedCallTarget(C)), Args(&C.getArgs()) {
    if (Target)
      Name = Target->Decl ? Target->Decl->getSourceName() : Target->BaseName;
  }
  explicit CallParts(const MethodCallExprAST &C)
      : Target(sem::getResolvedCallTarget(C)), Name(C.getMethod()),
        Receiver(C.getBase()), Args(&C.getArgs()) {}

  // The operand passed for the parameter called Param, and its type.
  const ExprAST *operand(const std::string &Param, const TurfType **Ty = nullptr) const {
    const size_t First = Receiver ? 1 : 0;
    for (size_t I = 0; I < Target->Params.size(); ++I)
      if (Target->Params[I].Name == Param) {
        if (Ty)
          *Ty = Target->Params[I].Type.get();
        return I < First                    ? Receiver
               : I - First < Args->size() ? (*Args)[I - First].get()
                                            : nullptr;
      }
    return nullptr;
  }
};

// Whether a `recover as err run { ... }` block lets the error, or a reference
// unpacked from its payload, out of the block: `return err;`, `matches
// E::Bad(p): kept.next = p;`. Reading through one (`p.val`) and matching or
// comparing it do not. A use this does not know counts as letting it out.
class HandlerLetsOut : public ASTChildWalker {
  std::unordered_set<std::string> Held; // `err`, and the names its patterns bind

  bool holds(const ExprAST *E) const {
    const auto *VE = dynamic_cast<const VariableExprAST *>(E);
    return VE && Held.count(VE->getName());
  }
  static bool isPlain(const TurfType *T) {
    return T && !T->isPointer() &&
           (T->isNumeric() || T->isBool() || T->isChar() || T->isString() || T->isVoid() ||
            (T->isEnum() && !T->isPayloadEnum()));
  }
  static bool isPlain(const ExprAST &E) {
    return isPlain(ReadModel().typeOf(E.getNodeID()).get());
  }
  // An operand handed to a call, whose own body says what it stores.
  void call(const CallParts &C) {
    const bool Known = C.Target && isPlain(C.Target->ReturnType.get());
    auto Operand = [&](const ExprAST *E) {
      if (!E)
        return;
      if (!holds(E) || !Known) {
        visitChild(const_cast<ExprAST *>(E));
        return;
      }
      if (C.Target->Decl)
        for (const auto &S : storedFrom(*C.Target).Stores)
          Found = Found || C.operand(S.From) == E;
    };
    Operand(C.Receiver);
    for (const auto &A : *C.Args)
      Operand(A.get());
  }

public:
  bool Found = false;

  explicit HandlerLetsOut(const std::string &Err) { Held.insert(Err); }

  void visitVariable(VariableExprAST &Node) override {
    const VariableSymbol *Sym = sem::getResolvedSymbol(Node);
    if (holds(&Node) && !(Sym && isPlain(Sym->Type.get())))
      Found = true;
  }
  void visitFieldAccess(FieldAccessExprAST &Node) override {
    if (!holds(Node.getBase()) || !isPlain(Node))
      ASTChildWalker::visitFieldAccess(Node);
  }
  void visitBinary(BinaryExprAST &Node) override {
    if (Node.getOp() != TOK_EQ && Node.getOp() != TOK_NEQ) {
      ASTChildWalker::visitBinary(Node);
      return;
    }
    for (const ExprAST *Side : {Node.getLHS(), Node.getRHS()})
      if (!holds(Side))
        visitChild(const_cast<ExprAST *>(Side));
  }
  void visitCompare(CompareExprAST &Node) override {
    if (!holds(Node.getSubject())) {
      ASTChildWalker::visitCompare(Node);
      return;
    }
    InPattern = true;
    for (auto &Arm : Node.getArmsMut())
      for (auto &V : Arm.Values)
        visitChild(V.get());
    InPattern = false;
    for (auto &Arm : Node.getArmsMut()) {
      for (auto &G : Arm.Guards)
        visitChild(G.get());
      visitChild(Arm.Body.get());
    }
    visitChild(Node.getOtherBodyMut());
  }
  void visitBindingPattern(BindingPatternExprAST &Node) override {
    if (InPattern)
      Held.insert(Node.getName());
  }
  void visitFuncCall(FuncCallExprAST &Node) override { call(CallParts(Node)); }
  void visitMethodCall(MethodCallExprAST &Node) override { call(CallParts(Node)); }

private:
  bool InPattern = false;
};

// Finds what a function stores of its parameters into its parameters. The
// question is about any path through it: a store under an `if` counts, as one
// does at a merge in the caller (MayStack). A place whose origin is not known
// for certain gives no fact, so a miss is possible and an invented store is not.
class StoreScan : public ASTChildWalker {
  using Origins = std::set<std::pair<std::string, std::string>>;
  // Where the payload of an enum or an error is: a heap block no parameter
  // leads to, which goes wherever the program sends the value.
  const std::pair<std::string, std::string> InPayload{"", ""};
  struct Source {
    std::string Param, Path;
    bool ByValue;
  };
  const ReturnScan &Scan;
  const std::vector<FunctionParam> &Params;
  std::unordered_set<const ExprAST *> TopLevel;
  std::unordered_set<const ExprAST *> Handled; // calls whose error stays here
  std::vector<int> ExitsAt; // for each store, how many exits came before it
  int Exits = 0;

  const TurfType *paramType(const std::string &Name) const {
    for (const auto &P : Params)
      if (P.Name == Name)
        return P.Type.get();
    return nullptr;
  }

  // The places reached from parameters that E names, across any references.
  // False when E may also be, or lead to, something else.
  bool reach(const ExprAST *E, Origins &Out, std::set<const VariableSymbol *> &Busy,
             int Depth = 0) {
    std::string Path;
    while (true) {
      if (!E || Depth > 32 || Out.size() > 32)
        return false;
      if (const auto *AO = dynamic_cast<const AddressOfExprAST *>(E)) {
        E = AO->getOperand();
      } else if (const auto *CE = dynamic_cast<const CastExprAST *>(E)) {
        if (!isRefType(sem::destType(*CE).get()))
          return false;
        E = CE->getOperand();
      } else if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E)) {
        Path = "." + FA->getFieldName() + Path;
        E = FA->getBase();
      } else if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(E)) {
        const bool Overloaded = sem::indexGetTarget(*AA) || sem::indexSetTarget(*AA);
        if (Overloaded && !isCollectionCall(sem::indexGetTarget(*AA).get()))
          return false;
        Path = (Overloaded ? SomewherePath : "[*]") + Path;
        E = AA->getBase();
      } else if (const auto *SE = dynamic_cast<const SliceExprAST *>(E)) {
        E = SE->getBase();
      } else {
        break;
      }
    }
    Origins Found;
    if (dynamic_cast<const NullExprAST *>(E))
      return true;
    if (const auto *VE = dynamic_cast<const VariableExprAST *>(E)) {
      const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
      if (!Sym || !isTrackableHandle(Sym))
        return false;
      auto It = Scan.Values.find(Sym);
      const size_t Given = It == Scan.Values.end() ? 0 : It->second.size();
      if (Sym->IsParameter) {
        const TurfType *Ty = Sym->Type.get();
        if (!isRefType(Ty) && VE->getName() != "self" && !isUnsizedArrayParam(Sym))
          return false;
        Found.insert({VE->getName(), ""});
      } else if (Given == 0) {
        return false;
      }
      if (Given && Busy.insert(Sym).second) {
        Origins Each;
        for (const ExprAST *V : It->second)
          if (!reach(V, Each, Busy, Depth + 1))
            return false;
        Busy.erase(Sym);
        // Given more than one value, it may have walked on from any of them.
        const bool Walks = Given + (Sym->IsParameter ? 1 : 0) > 1;
        for (const auto &O : Each) {
          Found.insert(O);
          if (Walks)
            Found.insert({O.first, O.second + SomewherePath});
        }
      }
    } else if (const auto *IE = dynamic_cast<const IfExprAST *>(E)) {
      if (IE->getBranches().size() != 1 || !IE->getElse() ||
          !reach(IE->getThen(), Found, Busy, Depth + 1) ||
          !reach(IE->getElse(), Found, Busy, Depth + 1))
        return false;
    } else if (const auto *Cmp = dynamic_cast<const CompareExprAST *>(E)) {
      if (!Cmp->isValue())
        return false;
      for (const auto &Arm : Cmp->getArms())
        if (!reach(Arm.Body.get(), Found, Busy, Depth + 1))
          return false;
    } else if (dynamic_cast<const FuncCallExprAST *>(E) ||
               dynamic_cast<const MethodCallExprAST *>(E)) {
      const auto *FC = dynamic_cast<const FuncCallExprAST *>(E);
      const CallParts C =
          FC ? CallParts(*FC) : CallParts(*static_cast<const MethodCallExprAST *>(E));
      if (!C.Target)
        return false;
      if (C.Receiver && isCollectionCall(C.Target)) {
        Origins At;
        if (!reach(C.Receiver, At, Busy, Depth + 1))
          return false;
        for (const auto &O : At)
          Found.insert({O.first, O.second + SomewherePath});
      } else {
        const ReturnedFrom R = returnedFrom(C.Target->Decl);
        Origins At;
        if (R.Param.empty() || !isRefType(C.Target->ReturnType.get()) ||
            !reach(C.operand(R.Param), At, Busy, Depth + 1))
          return false;
        for (const auto &O : At)
          for (const auto &P : R.Paths)
            Found.insert({O.first, O.second + P});
      }
    } else {
      return false;
    }
    for (const auto &O : Found)
      Out.insert({O.first, O.second + Path});
    return true;
  }
  Origins reached(const ExprAST *E) {
    Origins Out;
    std::set<const VariableSymbol *> Busy;
    if (!reach(E, Out, Busy))
      Out.clear();
    return Out;
  }

  // The parameter whose object the operand E is, or is an address inside; the
  // address asked about is Below that.
  void objectSource(const ExprAST *E, const std::string &Below, std::vector<Source> &Out) {
    ReturnedFrom R, At;
    if (!originOf(E, Scan, R))
      return;
    At.Param = R.Param;
    for (const auto &P : R.Paths)
      At.Paths.insert(P + Below);
    if (staysInObject(paramType(At.Param), At))
      for (const auto &P : At.Paths)
        Out.push_back({At.Param, P, false});
  }
  // The references a by-value parameter brings in, at Below in the place E.
  void valueSource(const ExprAST *E, const std::string &Below, std::vector<Source> &Out) {
    const auto Place = valuePlaceOf(E);
    if (!Place || !Place->Exact || !Place->Sym->IsParameter ||
        Scan.Assigned.count(Place->Sym))
      return;
    std::vector<std::string> Refs;
    collectRefPaths(Place->Type, "", Refs);
    if (!Refs.empty())
      Out.push_back({Place->Sym->Name, Place->Path + Below, true});
  }
  // The parameters whose reference the value E is, or holds.
  void sources(const ExprAST *E, std::vector<Source> &Out) {
    if (const auto *IE = dynamic_cast<const IfExprAST *>(E)) {
      if (IE->getBranches().size() == 1 && IE->getElse()) {
        sources(IE->getThen(), Out);
        sources(IE->getElse(), Out);
      }
      return;
    }
    if (const auto *Cmp = dynamic_cast<const CompareExprAST *>(E)) {
      if (Cmp->isValue())
        for (const auto &Arm : Cmp->getArms())
          sources(Arm.Body.get(), Out);
      return;
    }
    if (!E)
      return;
    if (valuePlaceOf(E))
      valueSource(E, "", Out);
    else if (isRefType(ReadModel().typeOf(E->getNodeID()).get()))
      objectSource(E, "", Out);
  }

  void record(const Origins &Into, const std::string &Below, const std::vector<Source> &From,
              const SourceLocation &Loc) {
    for (const auto &D : Into)
      for (const auto &S : From)
        if (Result.Stores.size() < 64) {
          Result.Stores.push_back(
              {S.Param, S.Path, S.ByValue, D.first, D.second + Below, Loc});
          ExitsAt.push_back(Exits);
        }
  }

  // The calls whose result the value E is.
  void handled(const ExprAST *E) {
    if (const auto *IE = dynamic_cast<const IfExprAST *>(E)) {
      for (const auto &B : IE->getBranches())
        handled(B.Body.get());
      handled(IE->getElse());
    } else if (const auto *Cmp = dynamic_cast<const CompareExprAST *>(E)) {
      if (Cmp->isValue())
        for (const auto &Arm : Cmp->getArms())
          handled(Arm.Body.get());
    } else if (E) {
      Handled.insert(E);
    }
  }

  void call(const CallParts &C, const SourceLocation &Loc, const ExprAST &Node) {
    if (!C.Target || !C.Target->Decl || isCollectionCall(C.Target))
      return;
    const StoredFrom Callee = storedFrom(*C.Target);
    for (const auto &S : Callee.Stores) {
      if (S.IntoPath == ErrorPath && Handled.count(&Node))
        continue;
      const ExprAST *Into = C.operand(S.Into), *From = C.operand(S.From);
      if (!From || (!Into && !S.Into.empty()))
        continue;
      std::vector<Source> Src;
      if (S.ByValue)
        valueSource(From, S.FromPath, Src);
      else
        objectSource(From, S.FromPath, Src);
      if (!Src.empty())
        record(Into ? reached(Into) : Origins{InPayload}, S.IntoPath, Src, Loc);
    }
  }

public:
  StoredFrom Result;

  StoreScan(const ReturnScan &Scan, const std::vector<FunctionParam> &Params,
            const ExprAST *Body)
      : Scan(Scan), Params(Params) {
    if (const auto *B = dynamic_cast<const BlockExprAST *>(Body))
      for (const auto &S : B->getExpressions())
        TopLevel.insert(S.get());
  }
  void visitFuncDef(FuncDefExprAST &) override {}
  void visitReturn(ReturnExprAST &Node) override {
    ASTChildWalker::visitReturn(Node);
    ++Exits;
  }
  void visitTry(TryExprAST &Node) override {
    ASTChildWalker::visitTry(Node);
    ++Exits;
  }
  // An error this function handles goes no further, unless the handler passes
  // it on. Only the recovered call's own error: one a `try` inside it lets
  // through still leaves the function.
  void visitRecoverExpr(RecoverExprAST &Node) override {
    bool LetsOut = false;
    if (Node.getKind() == RecoverKind::AsRun && Node.getBlock()) {
      HandlerLetsOut Handler(Node.getBoundName());
      Node.getBlock()->accept(Handler);
      LetsOut = Handler.Found;
    }
    if (!LetsOut)
      handled(Node.getWrapped());
    ASTChildWalker::visitRecoverExpr(Node);
  }
  void visitAssignment(AssignmentExprAST &Node) override {
    ASTChildWalker::visitAssignment(Node);
    const ExprAST *LHS = Node.getLHS();
    const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(LHS);
    if (!AA && !dynamic_cast<const FieldAccessExprAST *>(LHS))
      return;
    const bool Overloaded = AA && sem::indexSetTarget(*AA);
    if (Overloaded && !isCollectionCall(sem::indexSetTarget(*AA).get()))
      return;
    const Origins Into = reached(Overloaded ? AA->getBase() : LHS);
    // A store every call makes last undoes the ones before it, unless the
    // function may already have left.
    if (!Overloaded && TopLevel.count(&Node) && Into.size() == 1 &&
        Into.begin()->second.find_first_of("?[(") == std::string::npos) {
      const auto &Place = *Into.begin();
      for (size_t I = Result.Stores.size(); I-- > 0;)
        if (ExitsAt[I] == Exits && Result.Stores[I].Into == Place.first &&
            Result.Stores[I].IntoPath == Place.second) {
          Result.Stores.erase(Result.Stores.begin() + I);
          ExitsAt.erase(ExitsAt.begin() + I);
        }
      if (Exits == 0)
        Result.Cleared.insert(Place);
    }
    std::vector<Source> From;
    sources(Node.getRHS(), From);
    record(Into, Overloaded ? KeptPath : "", From, Node.getLoc());
  }
  void visitFuncCall(FuncCallExprAST &Node) override {
    ASTChildWalker::visitFuncCall(Node);
    const auto *SC = dynamic_cast<const ScopeAccessExprAST *>(Node.getCallee());
    const bool Error =
        SC && sem::resolvedKind(*SC) == ScopeAccessKind::ErrorVariantConstruct;
    if (Error || (SC && sem::resolvedKind(*SC) == ScopeAccessKind::PayloadEnumConstruct)) {
      std::vector<Source> From;
      for (const auto &A : Node.getArgs())
        sources(A.get(), From);
      record({InPayload}, Error ? ErrorPath : "", From, Node.getLoc());
      return;
    }
    call(CallParts(Node), Node.getLoc(), Node);
  }
  void visitMethodCall(MethodCallExprAST &Node) override {
    ASTChildWalker::visitMethodCall(Node);
    if (!isCollectionMutatorCall(Node)) {
      call(CallParts(Node), Node.getLoc(), Node);
      return;
    }
    std::vector<Source> From;
    for (const auto &A : Node.getArgs())
      sources(A.get(), From);
    if (!From.empty())
      record(reached(Node.getBase()), KeptPath, From, Node.getLoc());
  }
};

// A function that calls itself has no fact while it is being looked at: the
// recursive call adds nothing, and the stores it makes itself still count.
const StoredFrom &storedFrom(const ResolverFunctionSymbol &T) {
  static const StoredFrom None;
  const FuncDefExprAST *Decl = T.Decl;
  AnalysisFacts *F = Facts();
  if (!F || !Decl || !Decl->getBody())
    return None;
  auto [It, New] = F->Stored.emplace(Decl, StoredFrom());
  if (!New)
    return It->second;
  auto *Body = const_cast<ExprAST *>(static_cast<const ExprAST *>(Decl->getBody()));
  ReturnScan Scan;
  Scan.visitChild(Body);
  StoreScan Stores(Scan, T.Params, Body);
  Stores.visitChild(Body);
  return F->Stored[Decl] = std::move(Stores.Result);
}

// The operand of `&expr`, where `expr` is a (possibly nested) field access
// chain rooted at a plain variable. Two genuinely different cases:
//   - the ROOT variable is itself a handle (&T/&?T/self/T[] param): the
//     address lands inside whatever THAT handle already points to, so the
//     result is the handle's OWN provenance (tracked, or its implicit
//     Param default) -- `&param.field` through a `param: &Node` never
//     touches this frame's storage at all.
//   - the ROOT variable is a plain value (a local, or a BY-VALUE parameter
//     with no `&`): its storage IS this frame's own stack slot, so `&`
//     anything reached through it -- the variable itself, or one of its
//     fields -- is Stack, full stop.
// Anything whose root isn't a plain variable at all (e.g. `&f().field`) is
// Unknown: this pass never chases through a call's return value.
//
// (History, superseded by the 2026-10-12 note below.) Deliberately did NOT
// recurse through ArrayAccessExprAST (`&expr[i]`),
// unlike the FieldAccessExprAST case just above -- verified live while
// sweeping lib/std/showcase for regressions (FDN-002.md's own account):
// `&l.data[1]` (tests/41_gc/03_interior_pointer_retention.tr) indexes
// `l.data`, a raw `T*` that is ALWAYS itself heap-allocated (every stdlib
// collection's backing buffer) -- the '[i]' there is pointer arithmetic
// through an already-dereferenced handle, not an address inside the ROOT
// variable `l`'s own stack storage, but this pass has no per-field type
// information to tell that apart from a genuine `&fixedArr[i]` on a plain
// local `T[N]`. Rather than guess, `&expr[i]` for ANY base is Unknown --
// the documented residual gap (INV-MEM-3): a dangling `&localFixedArr[i]`
// returned directly is NOT caught by this milestone.
//
// 2026-10-12 (item 14): with field types available, the `&expr[i]` case is
// decided by the array's type instead. Anything inside a value variable's own
// storage -- `&a[i]` of a local `T[N]`, `&h.arr[0]`, `&h.inner.x` -- is Stack
// (valuePlaceOf() never steps through a pointer, so `&l.data[1]` is not one of
// them); `&p.field` and `&xs[i]` with `p`/`xs` a reference or a view take the
// provenance of what the base points to.
std::optional<RefProvenance> classifyAddressOfProvenance(const ExprAST *E,
                                                          const ProvMap &Map) {
  if (valuePlaceOf(E))
    return RefProvenance::Stack;
  if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E)) {
    // Without a registered layout for the root's struct, valuePlaceOf() can't
    // walk it; a field chain rooted at a plain value variable is then taken
    // as that variable's storage, as before field types were consulted. With
    // a layout, valuePlaceOf() failing means the chain went through a
    // reference (`&h.own.val`), and the address is wherever that points.
    const ExprAST *Root = FA->getBase();
    while (const auto *Inner = dynamic_cast<const FieldAccessExprAST *>(Root))
      Root = Inner->getBase();
    if (const auto *RV = dynamic_cast<const VariableExprAST *>(Root)) {
      const VariableSymbol *RS = sem::getResolvedSymbol(*RV);
      if (RS && !isTrackableHandle(RS) && RS->Type && !isValueAggregate(RS->Type.get()))
        return RefProvenance::Stack;
    }
    return classifyProvenance(FA->getBase(), Map);
  }
  if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(E)) {
    if (sem::indexGetTarget(*AA) || sem::indexSetTarget(*AA))
      return std::nullopt;
    return classifyProvenance(AA->getBase(), Map);
  }
  if (const auto *VE = dynamic_cast<const VariableExprAST *>(E)) {
    const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
    if (!Sym)
      return std::nullopt;
    if (isTrackableHandle(Sym))
      return lookupProv(Sym, Map);
    return RefProvenance::Stack; // a plain value var's OWN storage is this frame's
  }
  return std::nullopt;
}

const TurfType *typeOfExpr(const ExprAST *E) {
  return E ? ReadModel().typeOf(E->getNodeID()).get() : nullptr;
}

// Whether an element of the array E (a variable or field, or part of one) is
// known to be, or to hold, a reference into this frame.
bool arrayHoldsStack(const ExprAST *E, const ProvMap &Map) {
  while (const auto *SE = dynamic_cast<const SliceExprAST *>(E))
    E = SE->getBase();
  if (const auto *AL = dynamic_cast<const ArrayLiteralExprAST *>(E)) {
    for (const auto &El : AL->getElements())
      if (isStackish(classifyProvenance(El.get(), Map)) || arrayHoldsStack(El.get(), Map))
        return true;
    return false;
  }
  const auto Place = valuePlaceOf(E);
  if (!Place)
    return isStoredViewOfRefs(typeOfExpr(E)) &&
           isStackish(classifyProvenance(E, Map));
  if (!Place->Exact)
    return false;
  for (auto It = Map.lower_bound({Place->Sym, Place->Path});
       It != Map.end() && It->first.Sym == Place->Sym &&
       It->first.Path.compare(0, Place->Path.size(), Place->Path) == 0;
       ++It)
    if (isStackish(It->second))
      return true;
  return false;
}

// Classifies the provenance of an arbitrary expression's VALUE, when that
// value is itself reference-shaped (an &T/&?T/raw-pointer result, or an
// unsized-array-to-ptr cast). Deliberately a small, closed set of shapes --
// see EscapePass's class doc comment (Analysis.h) and FDN-002.md's "Known
// pitfalls": anything not listed here is Unknown, on purpose, never a false
// positive.
std::optional<RefProvenance> classifyProvenance(const ExprAST *E,
                                                 const ProvMap &Map) {
  if (!E)
    return std::nullopt;

  if (const auto *AO = dynamic_cast<const AddressOfExprAST *>(E))
    return classifyAddressOfProvenance(AO->getOperand(), Map);

  if (const auto *VE = dynamic_cast<const VariableExprAST *>(E))
    return lookupProv(sem::getResolvedSymbol(*VE), Map);

  if (const auto *FC = dynamic_cast<const FuncCallExprAST *>(E)) {
    if (sem::isIntrinsic(*FC, BareIntrinsic::Heap))
      return RefProvenance::Heap; // FDN-001: always a fresh GC-heap block
    // A function that returns one of its reference parameters, or an address
    // inside what it refers to (returnsIntoParam()): the result lives where
    // that argument's object does. Otherwise it is long-lived when no argument reaches this frame
    // (callOutlivesFrame()), else Unknown.
    const ResolverFunctionSymbol *T = sem::getResolvedCallTarget(*FC);
    if (const auto P = T ? returnsIntoParam(*T) : std::nullopt;
        P && *P < FC->getArgs().size())
      return referentProvenance(FC->getArgs()[*P].get(), Map);
    if (callOutlivesFrame(T, nullptr, FC->getArgs(), Map))
      return RefProvenance::Heap;
    return std::nullopt;
  }

  if (const auto *MC = dynamic_cast<const MethodCallExprAST *>(E)) {
    // Same summary; the receiver is the target's parameter 0 (`self`, or a
    // UFCS function's first parameter), the call's arguments the rest.
    const ResolverFunctionSymbol *T = sem::getResolvedCallTarget(*MC);
    if (!T)
      // `arr.copy()` is a new array on the GC heap, holding what `arr` holds.
      return MC->getMethod() == "copy" && arrayHoldsStack(MC->getBase(), Map)
                 ? std::optional<RefProvenance>(RefProvenance::Stack)
                 : std::nullopt;
    if (const auto P = returnsIntoParam(*T)) {
      if (*P == 0)
        return referentProvenance(MC->getBase(), Map);
      if (*P - 1 < MC->getArgs().size())
        return referentProvenance(MC->getArgs()[*P - 1].get(), Map);
      return std::nullopt;
    }
    // A stdlib collection returns an element, which lives in its heap
    // buffer and was checked on the way in (the push/set/`[]=` sinks); no
    // collection method returns an address inside the collection value.
    if (isCollectionCall(T) || callOutlivesFrame(T, MC->getBase(), MC->getArgs(), Map))
      return RefProvenance::Heap;
    return std::nullopt;
  }

  // A field or element read. Inside a value variable's own storage it is
  // what that place holds (`h.head` after `h.head = &n` is Stack; a by-value
  // parameter's `&` field is the caller's). Read through a reference instead
  // (`p.next`, `h.own.next`, `xs[i]` of a `(&N)[]` parameter), the value
  // lives in the object the base refers to: if that object outlives this
  // frame, so does what is stored in it -- storing a Stack reference there is
  // itself an escape this pass reports.
  if (dynamic_cast<const FieldAccessExprAST *>(E) ||
      dynamic_cast<const ArrayAccessExprAST *>(E)) {
    if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(E))
      if (sem::indexGetTarget(*AA) || sem::indexSetTarget(*AA))
        // `l[0]` of a stdlib collection: an element, as for its methods above.
        return isCollectionCall(sem::indexGetTarget(*AA).get())
                   ? std::optional<RefProvenance>(RefProvenance::Heap)
                   : std::nullopt;
    if (auto Place = valuePlaceOf(E))
      return Place->Exact ? known(getPlace(Map, {Place->Sym, Place->Path}))
                          : std::nullopt;
    const ExprAST *Base = nullptr;
    if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E))
      Base = FA->getBase();
    else
      Base = static_cast<const ArrayAccessExprAST *>(E)->getBase();
    auto BaseProv = classifyProvenance(Base, Map);
    if (BaseProv == RefProvenance::Param || BaseProv == RefProvenance::Heap)
      return BaseProv;
    return std::nullopt;
  }

  // Part of a `Slice<&T>` holds the elements the whole one does.
  if (const auto *SE = dynamic_cast<const SliceExprAST *>(E))
    return isStoredViewOfRefs(typeOfExpr(SE->getBase()))
               ? classifyProvenance(SE->getBase(), Map)
               : std::nullopt;

  if (const auto *CE = dynamic_cast<const CastExprAST *>(E)) {
    std::optional<RefProvenance> Inner = classifyProvenance(CE->getOperand(), Map);
    bool ToRawPtr = isRawPointerDest(sem::destType(*CE).get());
    // D23 (§27, absorbed into FDN-002): casting an unsized T[] parameter to
    // a raw pointer loses the type system's only memory of where it
    // aliases -- treat the CAST's own result as Stack (unsafe to let
    // escape) even though the operand itself was Param. The one exception
    // carved out of the "raw-pointer casts exit tracking" rule just below,
    // because THIS conversion is exactly what erases the array's aliasing
    // information in the first place.
    if (ToRawPtr && Inner == RefProvenance::Param) {
      if (const auto *InnerVE = dynamic_cast<const VariableExprAST *>(CE->getOperand()))
        if (isUnsizedArrayParam(sem::getResolvedSymbol(*InnerVE)))
          return RefProvenance::Stack;
    }
    // Every other cast INTO the raw/unsafe-gated pointer world (`to ptr`,
    // `to T*`) exits this pass's tracking entirely, regardless of the
    // operand's own provenance -- `unsafe` is the user's own explicit
    // opt-out of the compiler's safety net (FREEZE.md §6.6's raw-pointer
    // row is a separate, ungoverned category), not a hole for EscapePass
    // to keep policing. Verified live: without this,
    // `tests/38_monomorphization/05_struct_multi_instantiation.tr`'s
    // `ptrs.push(&pt1 to Point*)` (inside `unsafe { }`, pt1 and ptrs both
    // local to and fully consumed within the SAME frame) false-positived --
    // a real regression this fix removes. An ordinary &T -> &?T widening
    // (never raw) keeps the operand's real provenance via `return Inner`.
    if (ToRawPtr)
      return std::nullopt;
    return Inner;
  }

  // `(c give a otherwise b)` parses as a one-branch IfExprAST whose bodies are
  // the two value expressions. Its value is a's or b's, so when both have the
  // same provenance it has that one: `return (c give &x otherwise &y);` is a
  // Stack value returned, and compiled clean while this was Unknown. Branches
  // that disagree merge like paths at a CFG merge (mergeProv()): one Stack
  // branch makes the whole `give` MayStack.
  if (const auto *IE = dynamic_cast<const IfExprAST *>(E)) {
    if (IE->getBranches().size() == 1 && IE->getElse()) {
      auto A = classifyProvenance(IE->getThen(), Map);
      auto B = classifyProvenance(IE->getElse(), Map);
      return known(mergeProv(A.value_or(RefProvenance::Unknown),
                             B.value_or(RefProvenance::Unknown)));
    }
    return std::nullopt;
  }
  // `compare x { 0 => &a, _ => &b }`: its value is one of the arms' values.
  if (const auto *Cmp = dynamic_cast<const CompareExprAST *>(E)) {
    if (!Cmp->isValue() || Cmp->getArms().empty())
      return std::nullopt;
    std::optional<RefProvenance> All;
    for (const auto &Arm : Cmp->getArms()) {
      const RefProvenance P =
          classifyProvenance(Arm.Body.get(), Map).value_or(RefProvenance::Unknown);
      All = All ? mergeProv(*All, P) : P;
    }
    return known(*All);
  }

  return std::nullopt;
}

// The fixed, curated allowlist FDN-002.md's "Known pitfalls" warns about --
// a new stdlib collection or a new mutator on an existing one needs an
// entry added here BY HAND, or this pass silently won't check it. Matched
// by (receiver's struct/generic base name, method name), not SourceModule
// -- verified live while writing this: struct-bound method calls (as
// opposed to a UFCS free-function call) resolve through a per-type method
// table that never populates ResolverFunctionSymbol::SourceModule at all
// (it stays "" regardless of which module declared the method), so that
// field is USELESS for this check. The self parameter's type IS reliable:
// `fn<T> List.push(item: T)`'s `self` is always synthesized as a raw
// pointer to the receiver's own type (self's own exemption, FREEZE.md
// §6.6), and FDN-003 module-scoped identity means its GenericType's
// BaseName is qualified ("list::List<&Node>*" for `lst.push(&local)` in
// this pass's own test, confirmed by direct inspection) -- stripping the
// "module::" prefix leaves exactly the receiver's bare struct name, stable
// across ordinary calls AND monomorphized generic clones alike (the clone
// keeps the same GenericType wrapper, just with concrete type arguments).
std::string stripModuleQualifier(const std::string &Name) {
  size_t Pos = Name.rfind("::");
  return Pos == std::string::npos ? Name : Name.substr(Pos + 2);
}

bool isCollectionMutatorCall(const MethodCallExprAST &Node) {
  static const std::unordered_set<std::string> MutatorNames = {
      "push", "set", "put", "add", "enqueue"};
  return MutatorNames.count(Node.getMethod()) &&
         isCollectionCall(sem::getResolvedCallTarget(Node));
}

// Whether Target is a method or operator of a stdlib collection: its first
// parameter (`self`, or an operator's collection operand) is one.
bool isCollectionCall(const ResolverFunctionSymbol *Target) {
  if (!Target || Target->Params.empty() || !Target->Params[0].Type)
    return false;
  const TurfType *SelfTy = Target->Params[0].Type.get();
  if (const auto *PtrTy = dynamic_cast<const TurfPointerType *>(SelfTy))
    SelfTy = PtrTy->getPointee().get();
  const auto *GT = dynamic_cast<const GenericType *>(SelfTy);
  if (!GT)
    return false;

  static const std::unordered_set<std::string> CollectionStructs = {
      "List", "Map", "Set", "Stack", "Queue"};
  return CollectionStructs.count(stripModuleQualifier(GT->getBaseName()));
}

// Walks every statement, both TRANSFERRING provenance (VarDecl/plain-
// variable Assignment) and, when DoReport, checking every sink FDN-002.md
// lists. A recursive ASTVisitor over one statement at a time -- same shape
// NarrowingVisitor (LANG-002, above in this file) already uses for the
// identical reason: this codebase's existing tree-walking idiom for a CFG
// pass, not the dynamic_cast-chain style CFG.cpp itself uses.
//
// An ASTChildWalker (LEC-005, INV-LINT-1): this enforces F-MEM-5, so a node it
// skips is a dangling-reference hole, not a missed warning. The CFG hands it
// one statement at a time. A `recover run { ... }` block in an ordinary
// statement or a `return` is CFG blocks of its own (CFGBuilder::
// branchToRecoverBlocks()); one anywhere else (a loop condition), and a
// `defer`'s statement, arrive inside one statement that this visitor walks
// itself (`mut v: int = g() recover run { return &local; };` must be
// E086). Nodes without a branch below take the walker's plain recursion.
ProvMap meetProv(const ProvMap &A, const ProvMap &B);

class EscapeCheckVisitor : public ASTChildWalker {
  ProvMap &Map;
  bool DoReport;
  // Analyses the `recover` block of a condition, entered with Map; false when
  // the block is no region of the CFG.
  const std::function<bool(const RecoverExprAST &, const ProvMap &)> *RunRegion;

  void recurse(const ExprAST *E) {
    if (!E)
      return;
    const_cast<ExprAST *>(E)->accept(*this);
  }

  // Whether E's value is, or contains, a Stack reference: a reference
  // classified Stack, a struct or array place holding one at a tracked path
  // (`h` after `h.head = &n`), or an array literal with such an element. An
  // element at a run-time index (`a[i]`) is not looked into.
  bool holdsStack(const ExprAST *E) {
    if (!E)
      return false;
    if (isStackish(classifyProvenance(E, Map)))
      return true;
    if (const auto *AL = dynamic_cast<const ArrayLiteralExprAST *>(E)) {
      for (const auto &El : AL->getElements())
        if (holdsStack(El.get()))
          return true;
      return false;
    }
    auto Place = valuePlaceOf(E);
    if (!Place || !Place->Exact)
      return false;
    for (auto It = Map.lower_bound({Place->Sym, Place->Path});
         It != Map.end() && It->first.Sym == Place->Sym; ++It) {
      const std::string &K = It->first.Path;
      if (K.compare(0, Place->Path.size(), Place->Path) != 0)
        break;
      if (!K.empty() && K.back() == '#')
        continue;
      if (isStackish(It->second))
        return true;
    }
    return false;
  }

  void flagIfStack(const ExprAST *ValueExpr, SourceLocation Loc,
                   const std::string &SinkDescription) {
    if (!DoReport)
      return;
    // The value that escapes is the mistake, not the statement it escapes by.
    if (ValueExpr && ValueExpr->hasSpan())
      Loc = ValueExpr->getSpan();
    if (isStackish(classifyProvenance(ValueExpr, Map)))
      DanglingReferenceEscapeError(Loc, SinkDescription).raise();
    if (holdsStack(ValueExpr))
      DanglingReferenceEscapeError(
          Loc, SinkDescription + " inside a struct or array").raise();
  }

  // A reference to a longer-lived object in which a call stored one into this
  // frame, leaving by a `return` or into an object the caller has.
  void flagIfObjectHoldsStack(const ExprAST *E, SourceLocation Loc,
                              const std::string &SinkDescription) {
    if (DoReport && objectHoldsStack(E))
      DanglingReferenceEscapeError(E->hasSpan() ? E->getSpan() : Loc,
                                   SinkDescription + " inside an object it was stored in")
          .raise();
  }

  // What a value of type T, computed by RHS, stores at each reference path
  // below it: {"", P} for a reference itself, {".head", P} for a struct...
  // Empty when nothing is known (a call's result, a default).
  void collectFacts(const TurfType *T, const ExprAST *RHS, const std::string &Prefix,
                    std::vector<std::pair<std::string, RefProvenance>> &Out) {
    if (isRefType(T)) {
      Out.push_back({Prefix, classifyProvenance(RHS, Map).value_or(RefProvenance::Unknown)});
      return;
    }
    if (const auto *AL = dynamic_cast<const ArrayLiteralExprAST *>(RHS)) {
      const auto *AT = dynamic_cast<const ArrayType *>(T);
      const auto &Els = AL->getElements();
      for (size_t I = 0; I < Els.size(); ++I)
        collectFacts(AT ? AT->getElementType() : nullptr, Els[I].get(),
                     Prefix + "[" + std::to_string(I) + "]", Out);
      return;
    }
    auto Src = valuePlaceOf(RHS);
    if (!Src || !Src->Exact)
      return;
    std::vector<std::string> Refs;
    collectRefPaths(T, "", Refs);
    for (const auto &S : Refs)
      Out.push_back({Prefix + S, getPlace(Map, {Src->Sym, Src->Path + S})});
  }

  // Forget everything known at or below Path in Sym, and mark the region
  // overwritten (a parameter's implicit default no longer applies there).
  void killUnder(const VariableSymbol *Sym, const std::string &Path) {
    for (auto It = Map.lower_bound({Sym, Path});
         It != Map.end() && It->first.Sym == Sym;) {
      if (It->first.Path.compare(0, Path.size(), Path) != 0)
        break;
      It = Map.erase(It);
    }
    Map[{Sym, Path + "#"}] = RefProvenance::Unknown;
  }

  // A store of RHS into a place inside a value variable -- TRANSFER, not a
  // sink: the variable is this frame's own storage.
  void storeIntoPlace(const ValuePlace &Place, const ExprAST *RHS) {
    if (!Place.Exact) {
      // `a[i] = x`: some element changed; nothing known about the array's
      // elements survives.
      killUnder(Place.Sym, Place.Path.substr(0, Place.Path.find("[*]")));
      return;
    }
    std::vector<std::pair<std::string, RefProvenance>> Facts;
    collectFacts(Place.Type, RHS, "", Facts);
    killUnder(Place.Sym, Place.Path);
    for (const auto &F : Facts)
      Map[{Place.Sym, Place.Path + F.first}] = F.second;
  }

  void setHandle(const VariableSymbol *Sym, const ExprAST *RHS) {
    const RefProvenance P = classifyProvenance(RHS, Map).value_or(RefProvenance::Unknown);
    // What calls stored in the object goes with the reference to it.
    std::vector<std::pair<std::string, RefProvenance>> Held;
    if (const VariableSymbol *From = handleOf(RHS))
      for (auto It = Map.upper_bound({From, ""}); It != Map.end() && It->first.Sym == From; ++It)
        Held.push_back({It->first.Path, It->second});
    forget(Sym, ".");
    forget(Sym, "[");
    Map[{Sym, ""}] = P;
    for (const auto &H : Held)
      Map[{Sym, H.first}] = H.second;
  }

  // ── What a call stores (StoredFrom) ──
  // A callee's store into an object of this frame, or into one on the heap
  // that only this frame may know, is not an escape yet. It is kept as a place
  // of the variable, below a handle as well as inside a value, and is one when
  // that variable leaves.
  static const VariableSymbol *handleOf(const ExprAST *E) {
    while (const auto *CE = dynamic_cast<const CastExprAST *>(E))
      E = CE->getOperand();
    const auto *VE = dynamic_cast<const VariableExprAST *>(E);
    const VariableSymbol *Sym = VE ? sem::getResolvedSymbol(*VE) : nullptr;
    return isTrackableHandle(Sym) && isRefType(Sym->Type.get()) ? Sym : nullptr;
  }
  void forget(const VariableSymbol *Sym, const std::string &Path) {
    for (auto It = Map.lower_bound({Sym, Path});
         It != Map.end() && It->first.Sym == Sym &&
         It->first.Path.compare(0, Path.size(), Path) == 0;)
      It = Map.erase(It);
  }
  bool objectHoldsStack(const ExprAST *E) {
    if (const VariableSymbol *Sym = handleOf(E))
      for (auto It = Map.upper_bound({Sym, ""}); It != Map.end() && It->first.Sym == Sym; ++It)
        if (isStackish(It->second))
          return true;
    return false;
  }

  // Where Path below the object the operand E refers to is: a place of the
  // variable E names, as exactly as the types allow. Across is set when the
  // path goes on through a reference stored at that place.
  std::optional<PlaceKey> placeBelow(const ExprAST *E, const std::string &Path, bool &Across) {
    Across = false;
    if (const auto *AO = dynamic_cast<const AddressOfExprAST *>(E))
      E = AO->getOperand();
    PlaceKey K{nullptr, ""};
    const TurfType *T = nullptr;
    if (auto Place = valuePlaceOf(E)) {
      if (!Place->Exact)
        return std::nullopt;
      K = {Place->Sym, Place->Path};
      T = Place->Type;
    } else if (const VariableSymbol *Sym = handleOf(E)) {
      K.Sym = Sym;
      T = static_cast<const TurfPointerType *>(Sym->Type.get())->getPointee().get();
    } else {
      return std::nullopt;
    }
    for (const auto &Seg : pathSegments(Path)) {
      if (isRefType(T)) {
        Across = true;
        return K;
      }
      T = stepType(T, Seg);
      if (!T || Seg == "[*]") {
        K.Path += KeptPath;
        return K;
      }
      K.Path += Seg;
    }
    return K;
  }

  void applyStores(const CallParts &C, SourceLocation Loc) {
    if (!C.Target || !C.Target->Decl || isCollectionCall(C.Target))
      return;
    const StoredFrom Callee = storedFrom(*C.Target);
    bool Across = false;
    // Read before anything changes: the arguments are what the call was given.
    std::vector<const StoredParam *> Local;
    for (const auto &S : Callee.Stores) {
      const ExprAST *From = C.operand(S.From);
      if (!From)
        continue;
      bool Stack = false;
      if (S.ByValue) {
        if (auto Place = valuePlaceOf(From); Place && Place->Exact)
          for (auto It = Map.lower_bound({Place->Sym, Place->Path + S.FromPath});
               It != Map.end() && It->first.Sym == Place->Sym &&
               It->first.Path.compare(0, Place->Path.size() + S.FromPath.size(),
                                      Place->Path + S.FromPath) == 0;
               ++It)
            Stack = Stack || isStackish(It->second);
      } else {
        Stack = isStackish(referentProvenance(From, Map));
      }
      if (Stack)
        Local.push_back(&S);
    }
    for (const auto &Place : Callee.Cleared)
      if (auto K = placeBelow(C.operand(Place.first), Place.second, Across); K && !Across)
        forget(K->Sym, K->Path);
    for (const StoredParam *S : Local) {
      if (S->Into.empty()) {
        const ExprAST *From = C.operand(S->From);
        if (DoReport)
          DanglingReferenceEscapeError(From->hasSpan() ? From->getSpan() : Loc,
                                       "stored by `" + C.Name + "` in an " +
                                           (S->IntoPath == ErrorPath ? "error payload"
                                                                     : "enum's payload"))
              .withRelated(S->Loc, "stored here")
              .raise();
        continue;
      }
      const ExprAST *Into = C.operand(S->Into);
      auto Where = referentProvenance(Into, Map);
      auto K = placeBelow(Into, S->IntoPath, Across);
      if (Where != RefProvenance::Param && K && Across) {
        // Stored in what a reference inside a value of this frame refers to.
        if (isStackish(Where))
          Where = getPlace(Map, *K);
        K->Path += KeptPath;
        if (Where != RefProvenance::Param && Where != RefProvenance::Heap)
          continue;
      }
      if (Where == RefProvenance::Param) {
        if (!DoReport)
          continue;
        const ExprAST *From = C.operand(S->From);
        DanglingReferenceEscapeError(From->hasSpan() ? From->getSpan() : Loc,
                                     "stored by `" + C.Name +
                                         "` in an object that outlives this function")
            .withRelated(S->Loc, "stored here")
            .raise();
      } else if (K && (Where == RefProvenance::Heap || isStackish(Where))) {
        Map[*K] = RefProvenance::MayStack;
      }
    }
  }

public:
  EscapeCheckVisitor(
      ProvMap &Map, bool DoReport,
      const std::function<bool(const RecoverExprAST &, const ProvMap &)> *RunRegion = nullptr)
      : Map(Map), DoReport(DoReport), RunRegion(RunRegion) {}

  // A loop over a collection reads it through a hidden reference, taken once
  // on the way in (`seq`, F-2): it refers to the iterable, or to a temporary
  // of this frame when the loop walks a call's result or a map's `keys()`.
  void enterForEach(const ForEachExprAST &Node) {
    const auto *Get = dynamic_cast<const MethodCallExprAST *>(Node.GetCall.get());
    if (!Get || !sem::getResolvedCallTarget(*Get))
      return; // an array or a string
    const auto *Seq = dynamic_cast<const VariableExprAST *>(Get->getBase());
    const auto *Keys = dynamic_cast<const MethodCallExprAST *>(Node.KeysCall.get());
    const bool ByKey = Keys && sem::getResolvedCallTarget(*Keys);
    if (const VariableSymbol *Sym = Seq ? sem::getResolvedSymbol(*Seq) : nullptr)
      Map[{Sym, ""}] = referentProvenance(ByKey ? Keys : Node.getIterable(), Map)
                           .value_or(RefProvenance::Unknown);
  }
  // Each pass starts with `value = seq.get(i)`.
  void bindForEach(const ForEachExprAST &Node) {
    const auto *Get = dynamic_cast<const MethodCallExprAST *>(Node.GetCall.get());
    const VariableSymbol *Sym = sem::resolvedValueVar(Node).get();
    if (Get && sem::getResolvedCallTarget(*Get) && isTrackableHandle(Sym))
      setHandle(Sym, Get);
  }

  void visitVarDecl(VarDeclExprAST &Node) override {
    recurse(Node.getInitializer());
    const VariableSymbol *Sym = sem::getResolvedSymbol(Node);
    if (!Sym || !Node.getInitializer())
      return;
    if (isTrackableHandle(Sym))
      setHandle(Sym, Node.getInitializer());
    else if (Sym->Type && isValueAggregate(Sym->Type.get()))
      storeIntoPlace({Sym, "", true, Sym->Type.get()}, Node.getInitializer());
  }
  void visitArrayDecl(ArrayDeclExprAST &Node) override {
    for (const auto &I : Node.getInitList())
      recurse(I.get());
    if (Node.getInitExpr())
      recurse(Node.getInitExpr().get());
    const VariableSymbol *Sym = sem::resolvedSymbol(Node).get();
    if (!Sym || !Sym->Type || !isValueAggregate(Sym->Type.get()))
      return;
    if (Node.getInitExpr()) {
      storeIntoPlace({Sym, "", true, Sym->Type.get()}, Node.getInitExpr().get());
      return;
    }
    std::vector<std::pair<std::string, RefProvenance>> Facts;
    const auto *AT = dynamic_cast<const ArrayType *>(Sym->Type.get());
    const auto &Init = Node.getInitList();
    for (size_t I = 0; I < Init.size(); ++I)
      collectFacts(AT ? AT->getElementType() : nullptr, Init[I].get(),
                   "[" + std::to_string(I) + "]", Facts);
    killUnder(Sym, "");
    for (const auto &F : Facts)
      Map[{Sym, F.first}] = F.second;
  }
  void visitAssignment(AssignmentExprAST &Node) override {
    recurse(Node.getLHS());
    recurse(Node.getRHS());

    if (auto Place = valuePlaceOf(Node.getLHS())) {
      storeIntoPlace(*Place, Node.getRHS());
      return;
    }

    if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(Node.getLHS())) {
      // Sink: storing a Stack-provenance value (or a value holding one) into
      // a field reached through a Param- or Heap-provenance base, however
      // many hops deep (classifyProvenance() reads a field through a
      // long-lived base as long-lived). A base this pass can't classify
      // (Unknown, e.g. a call result's field) is NOT flagged.
      auto BaseProv = classifyProvenance(FA->getBase(), Map);
      if (BaseProv == RefProvenance::Param || BaseProv == RefProvenance::Heap)
        flagIfStack(Node.getRHS(), Node.getLoc(),
                    "stored into a field that outlives this function");
      if (BaseProv == RefProvenance::Param)
        flagIfObjectHoldsStack(Node.getRHS(), Node.getLoc(),
                               "stored into a field that outlives this function");
      // The field no longer holds what a call stored there.
      std::string Path;
      const ExprAST *Root = FA;
      for (; const auto *F = dynamic_cast<const FieldAccessExprAST *>(Root); Root = F->getBase())
        Path = "." + F->getFieldName() + Path;
      if (const VariableSymbol *Sym = handleOf(Root))
        forget(Sym, Path);
      return;
    }
    if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(Node.getLHS())) {
      // Sink: a real `operator[]=` dispatch (LANG-001) -- unconditional,
      // regardless of the collection's OWN provenance, for the same reason
      // isCollectionMutatorCall() below is unconditional (its backing
      // storage always outlives this one expression). An ordinary built-in
      // array/fixed-array write (no indexSetTarget()) is NOT a sink:
      // a stack array that never itself escapes is not made unsafe by
      // storing a same-frame reference into it.
      if (sem::indexSetTarget(*AA)) {
        flagIfStack(Node.getRHS(), Node.getLoc(), "pushed into a collection");
        return;
      }
      // Sink: an element of an array that is not this frame's own -- a
      // `(&N)[]` parameter views the caller's array -- same rule as a field
      // store above. Possible since arrays of references, `(&N)[2]`, exist
      // (2026-10-12); `xs[0] = &local` used to compile and leave the caller
      // a dangling element.
      auto BaseProv = classifyProvenance(AA->getBase(), Map);
      if (BaseProv == RefProvenance::Param || BaseProv == RefProvenance::Heap)
        flagIfStack(Node.getRHS(), Node.getLoc(),
                    "stored into an array that outlives this function");
      // A local `Slice<&T>` given a reference into this frame holds one from
      // here on: returning or storing the slice is then the escape.
      else if (const auto *VE = dynamic_cast<const VariableExprAST *>(AA->getBase()))
        if (const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
            Sym && isStoredViewOfRefs(Sym->Type.get()) && holdsStack(Node.getRHS()))
          Map[{Sym, ""}] = RefProvenance::Stack;
      return;
    }
    if (const auto *VE = dynamic_cast<const VariableExprAST *>(Node.getLHS())) {
      // Ordinary reassignment -- TRANSFER, not a sink. (A value variable's
      // whole reassignment is a place store, handled above.)
      const VariableSymbol *Sym = sem::getResolvedSymbol(*VE);
      if (Sym && isTrackableHandle(Sym))
        setHandle(Sym, Node.getRHS());
    }
  }
  void visitCompoundAssignment(CompoundAssignmentExprAST &Node) override {
    recurse(Node.getLHS());
    recurse(Node.getRHS());
  }
  void visitReturn(ReturnExprAST &Node) override {
    recurse(Node.getVal());
    if (Node.getVal()) {
      flagIfStack(Node.getVal(), Node.getLoc(), "returned");
      flagIfObjectHoldsStack(Node.getVal(), Node.getLoc(), "returned");
    }
  }
  void visitFuncCall(FuncCallExprAST &Node) override {
    recurse(Node.getCallee());
    for (const auto &A : Node.getArgs())
      recurse(A.get());
    applyStores(CallParts(Node), Node.getLoc());
    // Sink: heap()'s own operand -- a Stack reference (heap(&local)), or a
    // struct or array value holding one at a tracked path (`heap(m)` after
    // `m.next = &n`; flagIfStack() looks inside, 2026-10-12).
    if (DoReport) {
      if (sem::isIntrinsic(Node, BareIntrinsic::Heap) && !Node.getArgs().empty())
        flagIfStack(Node.getArgs()[0].get(), Node.getLoc(), "boxed with heap()");
      // Sink: an error value's payload (`E1::P(&n)`). Codegen copies the
      // fields into a heap block (CodegenErrorVariantConstruct()), which is
      // what lets the error travel out through a `return`, so this is the
      // same unconditional sink as heap()'s operand (owner decision
      // 2026-10-12, found by turf-fuzz: the reference was read back after
      // the frame died).
      const auto *SC = dynamic_cast<const ScopeAccessExprAST *>(Node.getCallee());
      if (SC && sem::resolvedKind(*SC) == ScopeAccessKind::ErrorVariantConstruct)
        for (const auto &A : Node.getArgs())
          flagIfStack(A.get(), Node.getLoc(), "stored in an error payload");
      // An enum's payload is a heap block too, and the value goes wherever
      // the program sends it (F-14b).
      if (SC && sem::resolvedKind(*SC) == ScopeAccessKind::PayloadEnumConstruct)
        for (const auto &A : Node.getArgs())
          flagIfStack(A.get(), Node.getLoc(), "stored in an enum's payload");
    }
  }
  void visitMethodCall(MethodCallExprAST &Node) override {
    recurse(Node.getBase());
    for (const auto &A : Node.getArgs())
      recurse(A.get());
    if (DoReport && isCollectionMutatorCall(Node)) {
      for (const auto &A : Node.getArgs())
        flagIfStack(A.get(), Node.getLoc(), "pushed into a collection");
    }
    applyStores(CallParts(Node), Node.getLoc());
  }
  // A `defer` nested inside one CFG statement (a `recover run { }` block's
  // own): the CFG does not split that statement, so where the deferred
  // statement runs is not modelled. Both before and after it are possible
  // states from here on, merged -- a Stack on either side stays flagged.
  // A `defer` that is a CFG statement itself never reaches here: EscapePass
  // runs its statement at the scope's exits instead.
  void visitDefer(DeferExprAST &Node) override {
    ProvMap Before = Map;
    recurse(Node.getStmt());
    Map = meetProv(Before, Map);
  }
  // A run block the CFG holds (RecoverExprAST::BlockInCFG) is checked there,
  // on its own path. One it does not (in a loop condition, say) is walked
  // here; it diverges, so what it stores never reaches the code after it.
  void visitRecoverExpr(RecoverExprAST &Node) override {
    recurse(Node.getWrapped());
    recurse(Node.getProduceExpr());
    if (Node.getBlock() && !recoverBlockInCFG(Node.getNodeID()) &&
        !(RunRegion && (*RunRegion)(Node, Map))) {
      ProvMap Before = Map;
      recurse(Node.getBlock());
      Map = Before;
    }
  }
  // Sink (F-1 phase 2, #368): a lambda's environment is a GC-heap block the
  // function value can carry past this frame, so a capture is a store into a
  // longer-lived object -- E199, its own code, rather than E086.
  void visitVariable(VariableExprAST &Node) override {
    if (!DoReport)
      return;
    for (const auto &Read : Node.CaptureReads) {
      if (!isStackish(classifyProvenance(Read.get(), Map)) && !holdsStack(Read.get()))
        continue;
      SourceLocation Loc = Node.hasSpan() ? Node.getSpan() : Node.getLoc();
      StackReferenceCaptureError(Loc, Read->getName())
          .withRelated(toSourceLocation(sem::getResolvedSymbol(*Read)->DeclLoc), "declared here")
          .raise();
    }
  }
  void visitPostfixExpr(PostfixExprAST &Node) override { recurse(Node.getOperand()); }
  void visitUnary(UnaryExprAST &Node) override { recurse(Node.getOperand()); }
  void visitTry(TryExprAST &Node) override { recurse(Node.getOperand()); } // LEC-004
  void visitAddressOf(AddressOfExprAST &Node) override { recurse(Node.getOperand()); }
  void visitCast(CastExprAST &Node) override { recurse(Node.getOperand()); }
  void visitBinary(BinaryExprAST &Node) override {
    recurse(Node.getLHS());
    recurse(Node.getRHS());
  }
  void visitFieldAccess(FieldAccessExprAST &Node) override { recurse(Node.getBase()); }
  void visitArrayAccess(ArrayAccessExprAST &Node) override {
    recurse(Node.getBase());
    recurse(Node.getIndex());
  }
  void visitArrayLiteral(ArrayLiteralExprAST &Node) override {
    for (const auto &E : Node.getElements())
      recurse(E.get());
  }
  void visitCompare(CompareExprAST &Node) override {
    recurse(Node.getSubject());
    for (const auto &Arm : Node.getArms()) {
      for (const auto &V : Arm.Values)
        recurse(V.get());
      // A guard is an ordinary expression and can hold anything an `if`
      // condition can -- including a call that takes `&local`.
      for (const auto &G : Arm.Guards)
        recurse(G.get());
      recurse(Arm.Body.get());
    }
    recurse(Node.getOtherBody());
  }
};

// The meet at a merge: a place keeps a provenance only where both paths
// agree on it -- comparing what each path READS there, implicit defaults
// included, so a parameter overwritten on one path only is Unknown after the
// merge -- except that Stack on either path makes MayStack (mergeProv()), and
// a region marker from either path survives (an overwrite on any path means
// the parameter's default no longer holds).
ProvMap meetProv(const ProvMap &A, const ProvMap &B) {
  ProvMap R;
  auto Take = [&](const PlaceKey &K) {
    if (R.count(K))
      return;
    if (!K.Path.empty() && K.Path.back() == '#') {
      R[K] = RefProvenance::Unknown;
      return;
    }
    RefProvenance PA = getPlace(A, K), PB = getPlace(B, K);
    R[K] = mergeProv(PA, PB);
  };
  for (const auto &KV : A)
    Take(KV.first);
  for (const auto &KV : B)
    Take(KV.first);
  return R;
}

// Nothing for a block no path has reached yet. Meeting one as an empty map would
// turn what a loop's back edge brings into Unknown, which is never flagged.
using ReachedProv = std::optional<ProvMap>;

ReachedProv meetReached(const ReachedProv &A, const ReachedProv &B) {
  if (!A || !B)
    return A ? A : B;
  return meetProv(*A, *B);
}

struct EscapeContext {
  const CFG &Cfg;
  // The `recover` blocks of statements that are blocks of a region.
  std::unordered_set<uint64_t> InRegion;
};

void runEscapeDataflow(EscapeContext &Ctx, const std::vector<TurfBasicBlock *> &Blocks,
                       const ReachedProv &EntryIn, bool Report, ExitFacts<ReachedProv> *Outer) {
  const auto Evaluate = [&](const TurfBasicBlock &BB, const ReachedProv &In, bool DoReport) {
    BlockFacts<ReachedProv> Out;
    if (!In && !DoReport)
      return Out;
    ProvMap Cur = In ? *In : ProvMap();

    const auto Walk = [&](const ExprAST *E, ProvMap &Map, bool Reporting) {
      const std::function<bool(const RecoverExprAST &, const ProvMap &)> RunRegion =
          [&](const RecoverExprAST &Node, const ProvMap &At) {
            if (Ctx.InRegion.count(Node.getNodeID()))
              return true;
            const CFGRegion *Region = Ctx.Cfg.regionOf(&Node);
            if (!Region)
              return false;
            Ctx.InRegion.insert(Region->RecoverBlocks.begin(), Region->RecoverBlocks.end());
            runEscapeDataflow(Ctx, Region->Blocks, At, Reporting, &Out.Exits);
            return true;
          };
      EscapeCheckVisitor V(Map, Reporting, &RunRegion);
      const_cast<ExprAST *>(E)->accept(V);
    };
    // A deferred statement, where it runs. One with branches of its own is
    // checked along them.
    const auto RunDeferred = [&](const ExprAST *Run, ProvMap &Map) {
      const CFGRegion *Region = hasOwnFlow(Run) ? Ctx.Cfg.regionOf(Run) : nullptr;
      if (Region && DoReport) {
        Ctx.InRegion.insert(Region->RecoverBlocks.begin(), Region->RecoverBlocks.end());
        runEscapeDataflow(Ctx, Region->Blocks, Map, true, nullptr);
      }
      Walk(Run, Map, DoReport && !Region);
    };
    // What holds where Stmt fails: what it stored and assigned by then may be
    // there, but not an assignment of its own result.
    const auto WhereItFails = [&](const ExprAST *Stmt, bool OfTry) {
      EffectsBeforeFailure Failed(OfTry);
      const_cast<ExprAST *>(Stmt)->accept(Failed);
      if (!Failed.Assigns && !Failed.Call && !Failed.Hidden)
        return Cur;
      if (const auto *A = dynamic_cast<const AssignmentExprAST *>(Stmt))
        Stmt = A->getRHS();
      ProvMap After = Cur;
      Walk(Stmt, After, false);
      return meetProv(Cur, After);
    };
    const auto Run = [&](const ExprAST *Stmt) {
      if (const TryExit *Exit = DoReport ? Ctx.Cfg.getTryExit(Stmt) : nullptr) {
        ProvMap Leaving = WhereItFails(Stmt, true);
        for (const ExprAST *Deferred : Exit->Runs)
          RunDeferred(Deferred, Leaving);
      }
      Walk(Stmt, Cur, DoReport);
    };

    if (BB.FailedStatement)
      Cur = WhereItFails(BB.FailedStatement, false);
    if (const ForEachExprAST *Loop = BB.ForEachBound)
      EscapeCheckVisitor(Cur, DoReport).bindForEach(*Loop);
    // The block's statements, with each `defer`'s statement where it runs, at the
    // exits of its scope (CFGBuilder::emitDeferredRuns()); the `defer` itself,
    // where it is written, does nothing yet.
    const auto &Stmts = BB.getStatements();
    size_t Next = 0;
    for (const ExprAST *Stmt : BB.getStatementsWithDeferredRuns()) {
      const bool Own = Next < Stmts.size() && Stmts[Next] == Stmt;
      Next += Own;
      if (!Stmt || (Own && dynamic_cast<const DeferExprAST *>(Stmt)))
        continue;
      if (Own)
        Run(Stmt);
      else
        RunDeferred(Stmt, Cur);
    }
    // A `for`'s step is in no block's statements.
    if (BB.ForStep && BB.ForStep->getStep())
      Run(BB.ForStep->getStep());
    if (const ForEachExprAST *Loop = BB.ForEachEntered)
      EscapeCheckVisitor(Cur, DoReport).enterForEach(*Loop);
    if (BB.Region) {
      ProvMap Leaving = Cur;
      for (const ExprAST *Deferred : BB.OuterDeferredRuns)
        RunDeferred(Deferred, Leaving);
      noteRegionExits(BB, ReachedProv(std::move(Leaving)), Out.Exits, meetReached);
    }
    Out.True = std::move(Cur);
    return Out;
  };
  runForwardDataflow(Blocks, EntryIn, ReachedProv(), meetReached, Evaluate, Report, Outer);
}

} // namespace

void EscapePass::runOnCFG(CFG &Cfg) {
  std::vector<TurfBasicBlock *> Blocks;
  for (const auto &BB : Cfg.getBlocks())
    Blocks.push_back(BB.get());
  EscapeContext Ctx{Cfg, {}};
  runEscapeDataflow(Ctx, Blocks, ProvMap(), /*Report=*/true, nullptr);
}

// ── The per-function flow sequence ──────────────────────────────────────────
// Moved here from FuncDefExprAST::codegen() so the query facade runs the same
// passes in the same order (Analysis.h).
void runFunctionFlowPasses(CFG &Cfg, const std::string &Name, SourceLocation Loc,
                           const std::vector<SymbolID> &ParamIDs) {
  // Missing returns in a non-void function (raises), unreachable code.
  Cfg.reportFlowDiagnostics();

  // CFG Phase 1 (Issue #185): Cyclomatic complexity check.
  // M = E - N + 2P; threshold 15. Warning only — does not stop compilation.
  int M = Cfg.calculateCyclomaticComplexity();
  if (M > 15)
    CyclomaticComplexityWarning(Loc, Name, M).emit();

  // CFG Phase 1 (Issue #185): Infinite loop detection.
  // A back-edge cycle with no Break/Return terminator AND no outside-cycle
  // successor means the loop can never exit. Warning only.
  if (Cfg.hasUnbreakableLoop())
    InfiniteLoopWarning(Loc, Name).emit();

  // Definite assignment (parameters are considered assigned).
  DefiniteAssignmentPass().runOnCFG(Cfg, ParamIDs);

  // Value-range (constant) propagation.
  ValueRangePass().runOnCFG(Cfg, ParamIDs);

  // Alias/lifetime analysis (use-after-free, double-free).
  AliasAnalysisPass().runOnCFG(Cfg, ParamIDs);

  // LANG-002: nullable-reference (&?T) dereference/narrowing analysis. The
  // TypeChecker has already validated the STATIC shape of every &?T use
  // (typesCompatible()'s rules, Types.cpp); this pass verifies the
  // FLOW-sensitive half: was a `p != null`/`p == null` check actually proven
  // on the path reaching each `.field` access or `to &T` cast.
  NullabilityPass().runOnCFG(Cfg);

  // FDN-002 (docs/development/changes/FDN-002.md; FREEZE.md §6.13, F-MEM-5):
  // reference/array escape analysis -- a Stack-provenance reference (points
  // into THIS frame) can't reach a return, a field of a longer-lived object,
  // a collection mutator/operator[]=, or heap()'s own operand.
  EscapePass().runOnCFG(Cfg);

  // CFG Phase 2 (Issue #186): Liveness analysis (dead stores & unused vars).
  // Parameters never appear as VarDeclExprAST nodes in the body, so the
  // excluded-symbol set can stay empty.
  LivenessAnalysisPass().runOnCFG(Cfg, {});

  // CFG Phase 2 (Issue #186): Infinite recursion detection.
  // Check if every path from entry to exit passes through a self-call.
  // This is a fatal error — infinite recursion guarantees a stack overflow.
  if (Cfg.allPathsRecurse())
    RecursionWithoutBaseError(Loc, Name).raise();

  // Constructor field-assignment analysis: `fn StructName.new(...): void`
  // must assign every field of StructName on every path (see
  // ConstructorFieldAssignmentPass). The internal name suffix ".new"
  // unambiguously identifies a real constructor here -- Resolver::
  // visitFuncDef already guarantees 'new' can never be declared 'static' and
  // 'default' can never be declared by hand at all, so nothing else can
  // produce this exact suffix on a struct-bound method.
  size_t Dot = Name.rfind('.');
  if (Dot != std::string::npos && Name.substr(Dot + 1) == "new") {
    std::string CtorStructName = Name.substr(0, Dot);
    TurfTypePtr CtorStructT =
        Symbols() ? Symbols()->LookupType(CtorStructName) : nullptr;
    if (auto *CtorSType = dynamic_cast<TurfStructType *>(CtorStructT.get())) {
      std::vector<std::string> FieldNames;
      for (const auto &F : CtorSType->getFields())
        FieldNames.push_back(F.Name);
      ConstructorFieldAssignmentPass().runOnCFG(Cfg, CtorStructName, FieldNames, Loc);
    }
  }
}

namespace {
// Every function runProgramFlowPasses() analyses, in source order.
class FlowPhaseWalker : public ASTChildWalker {
public:
  std::vector<FuncDefExprAST *> Functions;
  void visitFuncDef(FuncDefExprAST &Node) override {
    if (!Node.getTypeParams().empty())
      return; // a template: only its clones are compiled
    if (!TestAnnotation::isCompileErrorTest(Node) && !sem::fact(Node, SemanticModel::Fact::TestBodyFailed) &&
        Node.getBodyMut() && sem::getResolvedDef(Node))
      Functions.push_back(&Node);
    ASTChildWalker::visitFuncDef(Node);
  }
  void visitModuleImport(ModuleImportExprAST &Node) override { visitChild(Node.getBody()); }
};
} // namespace


namespace {
// E152 (F-S4a: before Codegen, so `--check` sees it): a `mut`/`immut` that
// shadows a variable of an enclosing scope. The scopes are Codegen's own
// (Symbols()->EnterScope()): a function's parameters, every block, a range
// `for` or `for each` and its variables, a `recover ... as` binding, a
// `compare` arm's bindings; a function declared inside another sees the
// outer one's variables. Each declaration checked here is recorded in
// AnalysisFacts::ShadowChecked, and VarDeclExprAST::codegen() warns only for
// one it was not.
class ShadowWalker : public ASTChildWalker {
  std::vector<std::unordered_map<std::string, SourceLocation>> Scopes;

  void declare(const std::string &Name, SourceLocation Loc) {
    if (!Scopes.empty() && !Name.empty()) Scopes.back().emplace(Name, Loc);
  }
  struct Scope {
    ShadowWalker &W;
    explicit Scope(ShadowWalker &W) : W(W) { W.Scopes.emplace_back(); }
    ~Scope() { W.Scopes.pop_back(); }
  };

public:
  void visitFuncDef(FuncDefExprAST &Node) override {
    // What Codegen never generates a body for declares nothing either.
    if (!Node.getTypeParams().empty() || TestAnnotation::isCompileErrorTest(Node) ||
        sem::fact(Node, SemanticModel::Fact::TestBodyFailed) ||
        (sem::getResolvedDef(Node) && sem::getResolvedDef(Node)->Lowering != LoweredFunction::None))
      return;
    Scope S(*this);
    for (const auto &P : sem::params(Node)) declare(P.Name, Node.getLoc());
    visitChild(Node.getBody());
  }
  void visitBlock(BlockExprAST &Node) override {
    Scope S(*this);
    ASTChildWalker::visitBlock(Node);
  }
  void visitFor(ForExprAST &Node) override {
    visitChild(Node.getStart());
    Scope S(*this);
    declare(Node.getVarName(), Node.getLoc());
    visitChild(Node.getEnd());
    visitChild(Node.getStep());
    visitChild(Node.getBody());
  }
  void visitForEach(ForEachExprAST &Node) override {
    visitChild(Node.getIterable());
    Scope S(*this);
    declare(Node.getValueVarName(), Node.getLoc());
    declare(Node.getIndexVarName(), Node.getLoc());
    visitChild(Node.getBody());
  }
  void visitRecoverExpr(RecoverExprAST &Node) override {
    visitChild(Node.getWrapped());
    if (Node.getKind() == RecoverKind::Produce) {
      visitChild(Node.getProduceExpr());
      return;
    }
    std::optional<Scope> S;
    if (Node.getKind() == RecoverKind::AsRun) {
      S.emplace(*this);
      declare(Node.getBoundName(), Node.getLoc());
    }
    visitChild(Node.getBlock());
  }
  void visitCompare(CompareExprAST &Node) override {
    visitChild(Node.getSubject());
    for (auto &Arm : Node.getArmsMut()) {
      for (auto &Val : Arm.Values) visitChild(Val.get());
      Scope S(*this);
      for (const auto &Sym : Arm.Bindings) declare(Sym->Name, Arm.Loc);
      for (auto &Guard : Arm.Guards) visitChild(Guard.get());
      visitChild(Arm.Body.get());
    }
    visitChild(Node.getOtherBody());
  }
  void visitArrayDecl(ArrayDeclExprAST &Node) override {
    ASTChildWalker::visitArrayDecl(Node);
    declare(Node.getName(), Node.getLoc());
  }
  void visitVarDecl(VarDeclExprAST &Node) override {
    if (Node.isExported()) return; // a module constant: no storage, no scope entry
    visitChild(Node.getInitializer());
    if (AnalysisFacts *F = Facts()) F->ShadowChecked.insert(Node.getNodeID());
    if (Scopes.size() > 1)
      for (auto It = Scopes.rbegin() + 1; It != Scopes.rend(); ++It)
        if (auto Found = It->find(Node.getName()); Found != It->end()) {
          ShadowingWarning(Node.getLoc(), Node.getName(), Found->second).warn();
          break;
        }
    declare(Node.getName(), Node.getLoc());
  }
  // A module's body is a block Codegen enters as a scope.
  void visitModuleImport(ModuleImportExprAST &Node) override { visitChild(Node.getBody()); }
};
} // namespace

void runProgramFlowPasses(const std::vector<const ExprAST *> &Decls) {
  AnalysisFacts *F = Facts();
  if (!F) return;
  {
    const bool SavedRecover = g_recoverActive;
    g_recoverActive = true;
    try {
      ShadowWalker SW;
      for (const ExprAST *D : Decls)
        SW.visitChild(D);
    } catch (const RecoverUnwind &) {
    }
    g_recoverActive = SavedRecover;
  }
  FlowPhaseWalker W;
  for (const ExprAST *D : Decls)
    W.visitChild(D);
  for (FuncDefExprAST *FD : W.Functions) {
    if (!F->FlowChecked.insert(FD->getNodeID()).second)
      continue;
    const bool SavedRecover = g_recoverActive;
    g_recoverActive = true;
    try {
      LintExpression(FD->getBodyMut());
      LintFunctionBody(*FD);
      // The flow diagnostics about a function (a missing return, recursion
      // with no base case) point at its name.
      const SourceLocation FnAt = FD->getNameLoc().Line > 0 ? FD->getNameLoc() : FD->getLoc();
      F->MalformedFlow.insert(FD->getNodeID()); // until buildCFG() returns
      GlobalCFGs.push_back(CFGBuilder().buildCFG(sem::sourceName(*FD), sem::returnTypePtr(*FD),
                                                 FD->getBodyMut(), FnAt,
                                                 sem::getResolvedDef(*FD)->mangledName()));
      F->MalformedFlow.erase(FD->getNodeID());
      runFunctionFlowPasses(*GlobalCFGs.back(), sem::functionName(*FD), FnAt, {});
    } catch (const RecoverUnwind &) {
    }
    g_recoverActive = SavedRecover;
  }
}

