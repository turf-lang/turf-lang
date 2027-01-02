/**
 * @file Lint.cpp
 * @brief Static analysis and code linting checks.
 * @details Traverses the AST to find redundant operations, dead branches,
 *          infinite loops, self-assignments, and semantic warnings prior
 *          to code generation.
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

#include "analysis/Lint.h"
#include "sema/Decisions.h"
#include "analysis/AnalysisFacts.h"
#include "frontend/AST.h"
#include "frontend/ASTChildWalker.h"
#include "diagnostics/Errors.h"
#include "frontend/DeprecatedAnnotation.h"
#include "frontend/Lexer.h"
#include "frontend/Parser.h" // IsLibStdWarningLocation
#include "frontend/TestAnnotation.h"
#include "sema/Types.h"
#include "llvm/ADT/SmallString.h"
#include <string>

// Helper: structural AST fingerprinting (for identical-branch detection)
static std::string Fingerprint(const ExprAST *E) {
  if (!E)
    return "<null>";

  if (auto *N = dynamic_cast<const NumberExprAST *>(E)) {
    if (N->isInteger()) {
      // Exact accessor, not getIntVal() -- this fingerprint feeds
      // identical-BRANCH/duplicate-arm detection (SEM-001,
      // docs/archive/ARCHITECTURE_OVERHAUL.md §8's own Risks note calls
      // this file out by name), so two DIFFERENT wide literals that
      // happen to share the same low 64 bits must not collide into one
      // fingerprint.
      llvm::SmallString<32> Digits;
      N->getIntValExact().toString(Digits, 10);
      return "int:" + Digits.str().str();
    }
    return "dbl:" + std::to_string(N->getDoubleVal());
  }

  if (auto *B = dynamic_cast<const BoolExprAST *>(E)) {
    return B->getVal() ? "bool:true" : "bool:false";
  }

  if (auto *S = dynamic_cast<const StringExprAST *>(E)) {
    return "str:" + S->getValue();
  }

  if (auto *V = dynamic_cast<const VariableExprAST *>(E)) {
    return "var:" + V->getName();
  }

  if (auto *Blk = dynamic_cast<const BlockExprAST *>(E)) {
    std::string S = "block{";

    for (const auto &Child : Blk->getExpressions()) {
      S += Fingerprint(Child.get()) + ";";
    }
    S += "}";
    return S;
  }

  if (auto *Bin = dynamic_cast<const BinaryExprAST *>(E)) {
    return "binop:" + std::to_string(Bin->getOp()) + "(" +
           Fingerprint(Bin->getLHS()) + "," + Fingerprint(Bin->getRHS()) + ")";
  }

  // For unsupported complex nodes, return a unique instance-based fingerprint
  // using the pointer address. This prevents false-positive "identical
  // branches" warnings when both branches contain structurally different
  // complex statements.
  return "<unique@" + std::to_string(reinterpret_cast<uintptr_t>(E)) + ">";
}

// Whether an AST subtree contains a break/continue/return anywhere: in a
// nested block, an `if`, a `compare` arm, an `unsafe` block or a `recover`
// block (whose `break` leaves the enclosing loop). A `break` of an inner loop
// counts too: this only decides whether to warn, and a loop with any way out
// in it is not reported.
// A function or method call anywhere in an expression.
class CallFinder : public ASTChildWalker {
public:
  bool Found = false;
  void visitFuncCall(FuncCallExprAST &) override { Found = true; }
  void visitMethodCall(MethodCallExprAST &) override { Found = true; }
};

static bool ContainsCall(const ExprAST *E) {
  if (!E)
    return false;
  CallFinder Finder;
  const_cast<ExprAST *>(E)->accept(Finder);
  return Finder.Found;
}

class LoopExitFinder : public ASTChildWalker {
public:
  bool Found = false;
  void visitBreak(BreakExprAST &) override { Found = true; }
  void visitContinue(ContinueExprAST &) override { Found = true; }
  void visitReturn(ReturnExprAST &) override { Found = true; }
  void visitTry(TryExprAST &) override { Found = true; } // leaves when it fails
};

static bool ContainsLoopExit(const ExprAST *E) {
  if (!E)
    return false;
  LoopExitFinder Finder;
  const_cast<ExprAST *>(E)->accept(Finder);
  return Finder.Found;
}

// Helper: check if a block is effectively empty
static bool IsEffectivelyEmpty(const ExprAST *E) {
  if (!E)
    return true;

  if (auto *Blk = dynamic_cast<const BlockExprAST *>(E)) {
    if (Blk->getExpressions().empty())
      return true;
    for (const auto &Child : Blk->getExpressions()) {

      if (!IsEffectivelyEmpty(Child.get()))
        return false;
    }
    return true;
  }

  return false;
}

// Issue #362: an empty body holding a comment (`{ // nothing to free }`) is
// deliberate. The parser gives a block its span from `{` to `}`
// (ParseBlock()); the source between them is read for `//` or `/*`.
static bool HasComment(const ExprAST *Block) {
  if (!Block || !Block->hasSpan())
    return false;
  const SourceLocation &S = Block->getSpan();
  auto It = AllSourceLines.find(S.Filename);
  const std::vector<std::string> *Lines =
      It != AllSourceLines.end() ? &It->second : &SourceLines;
  for (int L = S.Line; L <= S.EndLine && L >= 1 && L <= (int)Lines->size(); ++L) {
    const std::string &Text = (*Lines)[L - 1];
    const size_t From = L == S.Line ? std::min<size_t>(S.Col, Text.size()) : 0;
    const size_t To = L == S.EndLine && S.EndCol > 0
                          ? std::min<size_t>(S.EndCol, Text.size())
                          : Text.size();
    if (From >= To)
      continue;
    const std::string Part = Text.substr(From, To - From);
    if (Part.find("//") != std::string::npos || Part.find("/*") != std::string::npos)
      return true;
  }
  return false;
}

// An empty body that warns (E195-E197): nothing in it, not even a comment,
// and not in lib/std.
static bool WarnsAsEmpty(const ExprAST *Body, const SourceLocation &Loc) {
  return Body && IsEffectivelyEmpty(Body) && !HasComment(Body) &&
         !IsLibStdWarningLocation(Loc.Filename);
}

// Helper: check if a NumberExprAST is a zero literal
static bool IsZeroLiteral(const ExprAST *E) {
  if (!E)
    return false;
  if (auto *N = dynamic_cast<const NumberExprAST *>(E)) {
    if (N->isInteger())
      return N->getIntVal() == 0;
    return N->getDoubleVal() == 0.0;
  }
  return false;
}

/**
 * @brief Conservatively determine whether @p E might assign a new value to
 *        the variable named @p VarName, anywhere in its subtree.
 *
 * Used by LintFor()'s "loop variable never advances" check (see
 * StuckForLoopVariableWarning's doc comment in Errors.h). This function MUST
 * be conservative in the "return true" direction: a false negative (failing
 * to notice a real modification, so the warning wrongly fires) is a
 * correctness bug -- a false positive suppression (returning true when
 * nothing actually modifies the variable) just silently skips the warning,
 * which is safe. Concretely: taking the variable's address anywhere
 * (`&i`) unconditionally returns true, since a function receiving that
 * pointer could mutate it in a way this purely-structural check can't trace.
 */
static bool MayModifyVariable(const ExprAST *E, const std::string &VarName) {
  if (!E)
    return false;

  auto IsTargetVar = [&](const ExprAST *Candidate) {
    auto *V = dynamic_cast<const VariableExprAST *>(Candidate);
    return V && V->getName() == VarName;
  };

  if (auto *Assign = dynamic_cast<const AssignmentExprAST *>(E)) {
    if (IsTargetVar(Assign->getLHS()))
      return true;
    return MayModifyVariable(Assign->getLHS(), VarName) ||
           MayModifyVariable(Assign->getRHS(), VarName);
  }
  if (auto *CAssign = dynamic_cast<const CompoundAssignmentExprAST *>(E)) {
    if (IsTargetVar(CAssign->getLHS()))
      return true;
    return MayModifyVariable(CAssign->getLHS(), VarName) ||
           MayModifyVariable(CAssign->getRHS(), VarName);
  }
  if (auto *Post = dynamic_cast<const PostfixExprAST *>(E)) {
    if (IsTargetVar(Post->getOperand()))
      return true;
    return MayModifyVariable(Post->getOperand(), VarName);
  }
  if (auto *Addr = dynamic_cast<const AddressOfExprAST *>(E)) {
    // See doc comment: unconditionally conservative once the address of ANY
    // variable is taken inside the loop, not just VarName -- a pointer to
    // some OTHER variable could, in principle, alias VarName's storage in
    // ways this structural check has no way to rule out (e.g. passed to an
    // extern/FFI function). Narrowing this to only IsTargetVar(Operand)
    // would be more precise but riskier; erring conservative here is cheap
    // since it only costs a missed warning, never a wrong one.
    (void)Addr;
    return true;
  }
  if (auto *Blk = dynamic_cast<const BlockExprAST *>(E)) {
    for (const auto &Child : Blk->getExpressions())
      if (MayModifyVariable(Child.get(), VarName))
        return true;
    return false;
  }
  if (auto *If = dynamic_cast<const IfExprAST *>(E)) {
    for (const auto &B : If->getBranches()) {
      if (MayModifyVariable(B.Cond.get(), VarName) ||
          MayModifyVariable(B.Body.get(), VarName))
        return true;
    }
    return MayModifyVariable(If->getElseBody(), VarName);
  }
  if (auto *Cmp = dynamic_cast<const CompareExprAST *>(E)) {
    for (const auto &Arm : Cmp->getArms()) {
      for (const auto &G : Arm.Guards)
        if (MayModifyVariable(G.get(), VarName))
          return true;
      if (MayModifyVariable(Arm.Body.get(), VarName))
        return true;
    }
    return MayModifyVariable(Cmp->getSubject(), VarName) ||
           MayModifyVariable(Cmp->getOtherBody(), VarName);
  }
  if (auto *W = dynamic_cast<const WhileExprAST *>(E)) {
    return MayModifyVariable(W->getCond(), VarName) ||
           MayModifyVariable(W->getBody(), VarName);
  }
  if (auto *F = dynamic_cast<const ForExprAST *>(E)) {
    // A nested for-loop reusing VarName as ITS OWN induction variable would
    // shadow the outer one -- assignments inside it wouldn't actually touch
    // the outer VarName. Not worth special-casing: treating it as "might
    // modify" here is the conservative (safe) direction anyway.
    return MayModifyVariable(F->getStart(), VarName) ||
           MayModifyVariable(F->getEnd(), VarName) ||
           MayModifyVariable(F->getStep(), VarName) ||
           MayModifyVariable(F->getBody(), VarName);
  }
  if (auto *FE = dynamic_cast<const ForEachExprAST *>(E)) {
    // Same shadowing note as ForExprAST just above -- a nested for-each
    // reusing VarName as its own value/index var would shadow the outer
    // one, but treating it as "might modify" is the conservative-safe
    // direction anyway.
    return MayModifyVariable(FE->getIterable(), VarName) ||
           MayModifyVariable(FE->getBody(), VarName);
  }
  if (auto *Ret = dynamic_cast<const ReturnExprAST *>(E))
    return MayModifyVariable(Ret->getVal(), VarName);
  if (auto *Call = dynamic_cast<const FuncCallExprAST *>(E)) {
    for (const auto &Arg : Call->getArgs())
      if (MayModifyVariable(Arg.get(), VarName))
        return true;
    return false;
  }
  if (auto *MCall = dynamic_cast<const MethodCallExprAST *>(E)) {
    if (MayModifyVariable(MCall->getBase(), VarName))
      return true;
    for (const auto &Arg : MCall->getArgs())
      if (MayModifyVariable(Arg.get(), VarName))
        return true;
    return false;
  }
  if (auto *Bin = dynamic_cast<const BinaryExprAST *>(E))
    return MayModifyVariable(Bin->getLHS(), VarName) ||
           MayModifyVariable(Bin->getRHS(), VarName);
  if (auto *Un = dynamic_cast<const UnaryExprAST *>(E))
    return MayModifyVariable(Un->getOperand(), VarName);

  return false;
}

// Forward declarations
static void LintBinaryExpr(const BinaryExprAST *Bin);
static void LintAssignment(const AssignmentExprAST *Assign);
static void LintWhile(const WhileExprAST *While);
static void LintDoWhile(const DoWhileExprAST *DoWhile);
static void LintIf(const IfExprAST *If);

static void LintFor(const ForExprAST *For);

// TDP-2-003 V-2 (issue #286): `Sym` is the call's resolved target (null for
// an intrinsic, an indirect call through a value, or a call the TypeChecker
// never reached because an earlier error aborted the compile -- all silently
// skipped, same as every other check below that reads a resolved field).
// Run from Lint rather than the Resolver/TypeChecker that set
// ResolvedCallTarget: Lint is the one pass guaranteed to see each function
// body exactly once (top-level statements once via the loop in main.cpp, a
// function body once via its own FuncDefExprAST::codegen(), which skips the
// pre-pass copy -- see that call site's comment), so this needs no dedupe
// against the pre-pass/main-pass double-resolve every other warning raised
// from the Resolver or TypeChecker has to guard against.
static void WarnIfDeprecated(const ResolverFunctionSymbol *Sym,
                             SourceLocation Loc) {
  if (!Sym)
    return;
  for (const Annotation *Ann :
       Sym->annotationsNamed(DeprecatedAnnotation::Name)) {
    // validate() (DeprecatedAnnotation.h) reports a `@deprecated` without
    // its one string argument, but the symbol still carries the annotation
    // and the lint can run after that error (turf-fuzz #38: a body that
    // only fails later). That error is the program's; say nothing more.
    if (Ann->Args.empty())
      return;
    DeprecatedUseWarning(Loc, Sym->BaseName, Ann->Args[0].Value).warn();
    return; // one declaration may repeat the annotation; its first message wins
  }
}

namespace {
/**
 * The lint walk. Derives from ASTChildWalker -- an ExhaustiveASTVisitor -- so
 * every node kind is reached and a node kind added later cannot compile
 * without the walker deciding where its children are (LEC-005, INV-LINT-1).
 * This replaced a chain of independent `dynamic_cast`s that silently skipped
 * every kind nobody wrote a branch for: a call argument, an `unsafe` block, a
 * `defer`, an array literal (`io::printline(a / 0)` warned about nothing),
 * and once a declaration's initializer (DIAG-001's point fix).
 *
 * Only a node with its own check is overridden. The per-node checks below
 * that RECURSE THEMSELVES (While/DoWhile/For/If, which need their own
 * children visited in a specific order around the check) are called without
 * the walker's default recursion, so nothing is linted twice.
 */
class LintVisitor : public ASTChildWalker {
public:
  void visitBinary(BinaryExprAST &Node) override {
    LintBinaryExpr(&Node);
    ASTChildWalker::visitBinary(Node);
  }
  void visitAssignment(AssignmentExprAST &Node) override {
    LintAssignment(&Node);
    ASTChildWalker::visitAssignment(Node);
  }
  void visitWhile(WhileExprAST &Node) override { LintWhile(&Node); }
  void visitDoWhile(DoWhileExprAST &Node) override { LintDoWhile(&Node); }
  // `for` over a range has a "loop variable never advances" check;
  // for-each has no analog (its value/index vars are never advanced by hand
  // by design), so ForEach takes the walker's plain recursion.
  void visitFor(ForExprAST &Node) override { LintFor(&Node); }
  void visitForEach(ForEachExprAST &Node) override {
    if (WarnsAsEmpty(Node.getBody(), Node.getLoc()))
      EmptyLoopBodyWarning(Node.getLoc(), "for").warn();
    ASTChildWalker::visitForEach(Node);
  }
  void visitRecoverExpr(RecoverExprAST &Node) override {
    if (Node.getBlock() && WarnsAsEmpty(Node.getBlock(), Node.getLoc()))
      EmptyRecoverBlockWarning(Node.getLoc()).warn();
    ASTChildWalker::visitRecoverExpr(Node);
  }
  void visitIf(IfExprAST &Node) override { LintIf(&Node); }
  void visitFuncCall(FuncCallExprAST &Node) override {
    WarnIfDeprecated(sem::getResolvedCallTarget(Node), Node.getLoc());
    ASTChildWalker::visitFuncCall(Node);
  }
  void visitMethodCall(MethodCallExprAST &Node) override {
    WarnIfDeprecated(sem::getResolvedCallTarget(Node), Node.getNameLoc());
    ASTChildWalker::visitMethodCall(Node);
  }
};
} // namespace

// Main entry point
/**
 * @brief Recursively lints an AST expression or statement.
 *
 * Evaluates the node and its children for potential semantic warnings
 * (e.g., redundant comparisons, infinite loops, empty branches). Warnings
 * are emitted via the DiagnosticEngine.
 *
 * @param E The AST node to check.
 */
void LintExpression(ExprAST *E) {
  if (!E)
    return;
  LintVisitor V;
  E->accept(V);
}

// Check: redundant boolean comparison, self-comparison, division by zero
static void LintBinaryExpr(const BinaryExprAST *Bin) {
  if (!Bin)
    return;

  int Op = Bin->getOp();
  const ExprAST *LHS = Bin->getLHS();
  const ExprAST *RHS = Bin->getRHS();

  // Redundant boolean comparison: x == true, x != false, etc.
  // Skip nodes ParseUnary() synthesized to desugar a literal `!x` (see
  // BinaryExprAST::IsDesugaredNot's doc comment) -- those aren't a
  // comparison the user wrote at all, so warning "remove the comparison"
  // would be nagging about syntax that doesn't exist in their source.
  if ((Op == TOK_EQ || Op == TOK_NEQ) && !Bin->IsDesugaredNot) {
    bool RHSIsBool = dynamic_cast<const BoolExprAST *>(RHS) != nullptr;
    bool LHSIsBool = dynamic_cast<const BoolExprAST *>(LHS) != nullptr;

    if (RHSIsBool || LHSIsBool) {
      // Name the other operand when it is a plain variable; otherwise `x`.
      const ExprAST *Other = RHSIsBool ? LHS : RHS;
      const BoolExprAST *Lit = dynamic_cast<const BoolExprAST *>(RHSIsBool ? RHS : LHS);
      std::string Operand = "x";
      if (const auto *V = dynamic_cast<const VariableExprAST *>(Other))
        Operand = V->getName();
      const bool Positive = (Op == TOK_EQ) == Lit->getVal();
      RedundantComparisonWarning(
          Bin->getLoc(),
          Operand + (Op == TOK_EQ ? " == " : " != ") + (Lit->getVal() ? "true" : "false"),
          Positive ? Operand : "!" + Operand)
          .warn();
    }
  }

  // Self-comparison: x == x, x < x, etc.
  if (Op == TOK_EQ || Op == TOK_NEQ || Op == '<' || Op == '>' ||
      Op == TOK_LEQ || Op == TOK_GEQ) {
    std::string LFP = Fingerprint(LHS);
    std::string RFP = Fingerprint(RHS);

    // Only flag for variable references and literals, not complex expressions
    if (LFP == RFP && LFP != "<null>") {
      // Don't double-report if we already flagged a redundant bool comparison
      bool AlreadyFlagged =
          (Op == TOK_EQ || Op == TOK_NEQ) &&
          (dynamic_cast<const BoolExprAST *>(LHS) != nullptr ||
           dynamic_cast<const BoolExprAST *>(RHS) != nullptr);

      if (!AlreadyFlagged) {
        std::string result;
        if (Op == TOK_EQ || Op == TOK_LEQ || Op == TOK_GEQ)
          result = "true";
        else
          result = "false";

        // '==' and '!=' are NOT unconditionally reflexive: if the value is
        // a double holding NaN, `x == x` is false and `x != x` is true --
        // the opposite of the claim below -- and `x != x` is in fact the
        // standard idiom for isnan(x). Lint.cpp has no type information
        // (it runs structurally, before the TypeChecker's results are
        // available here), so it can't tell whether `x` might be a double.
        // Rather than silence the check for variables entirely (which
        // would lose its main value: catching copy-paste mistakes like
        // `a.val == a.val`), hedge the wording so it's never technically
        // wrong. '<', '>', '<=', '>=' don't need this: every IEEE-754
        // ordered comparison against NaN is false, so "always true/false"
        // is correct for those regardless of type.
        if (Op == TOK_EQ || Op == TOK_NEQ)
          result += " (unless the value can be NaN)";

        // Extract a readable name from the fingerprint
        std::string readableName = LFP;
        if (LFP.substr(0, 4) == "var:")
          readableName = LFP.substr(4);
        else if (LFP.substr(0, 4) == "int:")
          readableName = LFP.substr(4);
        else if (LFP.substr(0, 4) == "dbl:")
          readableName = LFP.substr(4);
        else if (LFP.substr(0, 4) == "str:")
          readableName = LFP.substr(4);
        else if (LFP.substr(0, 5) == "bool:")
          readableName = LFP.substr(5);

        SelfComparisonWarning(Bin->getLoc(), readableName, result).warn();
      }
    }
  }

  // Division or modulo by zero literal
  if (Op == '/' || Op == '%') {
    if (IsZeroLiteral(RHS)) {
      std::string OpStr = (Op == '/') ? "/" : "%";
      DivisionByZeroLiteralWarning(Bin->getLoc(), OpStr).warn();
    }
  }
}

// Check: self-assignment (x = x)
static void LintAssignment(const AssignmentExprAST *Assign) {
  if (!Assign)
    return;

  const ExprAST *LHS = Assign->getLHS();
  const ExprAST *RHS = Assign->getRHS();

  if (auto *LVar = dynamic_cast<const VariableExprAST *>(LHS)) {
    if (auto *RVar = dynamic_cast<const VariableExprAST *>(RHS)) {
      if (LVar->getName() == RVar->getName()) {
        SelfAssignmentWarning(Assign->getLoc(), LVar->getName()).warn();
      }
    }
  }
}

static void LintWhile(const WhileExprAST *While) {
  if (!While)
    return;

  const ExprAST *Cond = While->getCond();

  // Check for while(true) — condition is a BoolExprAST with value true
  if (auto *BoolCond = dynamic_cast<const BoolExprAST *>(Cond)) {
    if (BoolCond->getVal()) {
      // Condition is literally 'true'
      if (!ContainsLoopExit(While->getBody())) {
        SuspiciousInfiniteLoopWarning(While->getLoc()).warn();
      }
    }
  }

  // E195. A condition that calls something (`while advance() { }`) does
  // its work in the test; that loop is not empty.
  if (WarnsAsEmpty(While->getBody(), While->getLoc()) && !ContainsCall(Cond))
    EmptyLoopBodyWarning(While->getLoc(), "while").warn();

  LintExpression(const_cast<ExprAST *>(While->getCond()));
  // Recurse into body
  LintExpression(const_cast<ExprAST *>(While->getBody()));
}

static void LintDoWhile(const DoWhileExprAST *DoWhile) {
  if (!DoWhile)
    return;

  const ExprAST *Cond = DoWhile->getCond();

  // Check for do { } while(true) — condition is a BoolExprAST with value true
  if (auto *BoolCond = dynamic_cast<const BoolExprAST *>(Cond)) {
    if (BoolCond->getVal()) {
      // Condition is literally 'true'
      if (!ContainsLoopExit(DoWhile->getBody())) {
        SuspiciousInfiniteLoopWarning(DoWhile->getLoc()).warn();
      }
    }
  }

  if (WarnsAsEmpty(DoWhile->getBody(), DoWhile->getLoc()) && !ContainsCall(Cond))
    EmptyLoopBodyWarning(DoWhile->getLoc(), "do").warn();

  LintExpression(const_cast<ExprAST *>(DoWhile->getCond()));
  // Recurse into body
  LintExpression(DoWhile->getBody());
}

static void LintFor(const ForExprAST *For) {
  if (!For)
    return;

  // Loop variable never advances: neither 'step' nor the body ever assigns
  // to it. See StuckForLoopVariableWarning's doc comment in Errors.h for why
  // this is deterministically knowable (not a general halting-problem
  // question) and MayModifyVariable()'s doc comment above for the
  // conservative-false-negative-only guarantee that keeps it false-positive
  // free.
  const std::string &VarName = For->getVarName();
  bool Advances = MayModifyVariable(For->getStep(), VarName) ||
                  MayModifyVariable(For->getBody(), VarName);

  if (!Advances) {
    // Try to say whether this specifically runs forever or never runs, by
    // comparing literal start/end bounds -- purely a wording nicety; when
    // start/end aren't both literals (the common case), fall back to the
    // honest "one or the other, can't tell which" phrasing.
    std::string Outcome =
        "the loop either never ends or never runs, depending on where `" + VarName +
        "` starts.";

    auto *StartLit = dynamic_cast<const NumberExprAST *>(For->getStart());
    auto *EndLit = dynamic_cast<const NumberExprAST *>(For->getEnd());
    if (StartLit && EndLit) {
      double StartV = StartLit->isInteger()
                          ? static_cast<double>(StartLit->getIntVal())
                          : StartLit->getDoubleVal();
      double EndV = EndLit->isInteger()
                        ? static_cast<double>(EndLit->getIntVal())
                        : EndLit->getDoubleVal();
      if (StartV < EndV)
        Outcome = "the loop never ends: `" + VarName + "` stays below the end value.";
      else if (StartV > EndV)
        Outcome = "the loop never ends: `" + VarName + "` stays above the end value.";
      else
        Outcome = "the body never runs: `" + VarName + "` starts at the end value.";
    }

    StuckForLoopVariableWarning(For->getLoc(), VarName, Outcome).warn();
  }

  if (WarnsAsEmpty(For->getBody(), For->getLoc()))
    EmptyLoopBodyWarning(For->getLoc(), "for").warn();

  LintExpression(const_cast<ExprAST *>(For->getStart()));
  LintExpression(const_cast<ExprAST *>(For->getEnd()));
  LintExpression(const_cast<ExprAST *>(For->getStep()));
  LintExpression(const_cast<ExprAST *>(For->getBody()));
}

static void LintIf(const IfExprAST *If) {
  if (!If)
    return;

  const auto &Branches = If->getBranches();

  for (size_t i = 0; i < Branches.size(); ++i) {
    // Empty then/elseif body
    if (IsEffectivelyEmpty(Branches[i].Body.get())) {
      std::string Kind = (i == 0) ? "then" : "elseif";
      EmptyBranchWarning(Branches[i].Loc, Kind).warn();
    }
    // Recurse into branch condition and body
    LintExpression(const_cast<ExprAST*>(Branches[i].Cond.get()));
    LintExpression(Branches[i].Body.get());
  }

  // Empty else body
  ExprAST *Else = If->getElseBody();
  if (Else && IsEffectivelyEmpty(Else)) {
    EmptyBranchWarning(If->getElseLoc(), "else").warn();
  }

  // Identical branches (only for simple if/else, not chains). Compared with
  // the AST diff, which knows every statement kind (calls, assignments,
  // returns, declarations, ...) and counts a kind it does not know as
  // different, so it never calls two different bodies identical. Fingerprint()
  // above knows only expression shapes, so a body of any other statement was
  // never found identical (owner decision 2026-10-13).
  if (Branches.size() == 1 && Else &&
      !IsEffectivelyEmpty(Branches[0].Body.get()) &&
      !IsEffectivelyEmpty(Else) &&
      CollectChangedNodeIDs(Branches[0].Body.get(), Else).empty()) {
    // `c give a otherwise b` is this node too, with expressions for bodies.
    const bool Give = !dynamic_cast<const BlockExprAST *>(Branches[0].Body.get());
    IdenticalBranchesWarning W(If->getLoc(), Give);
    if (Give)
      W.withLabel("the values on both sides of `otherwise` are the same");
    W.warn();
  }

  LintExpression(Else);
}

// Semantic Pruning: Only lint nodes that have changed (by node ID)
//
// Same walk as LintVisitor, but the per-node checks run only for nodes in
// `ChangedNodeIDs` (or for every node when it is empty). Children are visited
// regardless -- a changed node can sit under an unchanged parent -- and,
// because this is an ASTChildWalker, "children" now means every node kind's
// children, not just the nine a hand-written chain used to recurse into
// (LEC-005, INV-LINT-1).
namespace {
class ChangedNodesLintVisitor : public ASTChildWalker {
  const std::set<uint64_t> &ChangedNodeIDs;

  bool shouldLint(const ExprAST &Node) const {
    return ChangedNodeIDs.empty() || ChangedNodeIDs.count(Node.getNodeID()) > 0;
  }

public:
  explicit ChangedNodesLintVisitor(const std::set<uint64_t> &Changed)
      : ChangedNodeIDs(Changed) {}

  void visitBinary(BinaryExprAST &Node) override {
    if (shouldLint(Node))
      LintBinaryExpr(&Node);
    ASTChildWalker::visitBinary(Node);
  }
  void visitAssignment(AssignmentExprAST &Node) override {
    if (shouldLint(Node))
      LintAssignment(&Node);
    ASTChildWalker::visitAssignment(Node);
  }
  void visitWhile(WhileExprAST &Node) override {
    if (shouldLint(Node))
      LintWhile(&Node);
    ASTChildWalker::visitWhile(Node);
  }
  void visitIf(IfExprAST &Node) override {
    if (shouldLint(Node))
      LintIf(&Node);
    ASTChildWalker::visitIf(Node);
  }
  void visitFuncCall(FuncCallExprAST &Node) override {
    if (shouldLint(Node))
      WarnIfDeprecated(sem::getResolvedCallTarget(Node), Node.getLoc());
    ASTChildWalker::visitFuncCall(Node);
  }
  void visitMethodCall(MethodCallExprAST &Node) override {
    if (shouldLint(Node))
      WarnIfDeprecated(sem::getResolvedCallTarget(Node), Node.getNameLoc());
    ASTChildWalker::visitMethodCall(Node);
  }
};
} // namespace

// Public API: Semantic pruning for incremental validation
void LintChangedNodesOnly(ExprAST *E,
                          const std::set<uint64_t> &ChangedNodeIDs) {
  if (!E)
    return;
  ChangedNodesLintVisitor V(ChangedNodeIDs);
  E->accept(V);
}

// Issue #362, E196: a function whose body is empty. A `@test` function (an
// empty test passes by returning) and a function returning a value (E009
// reports it) are left alone. Called once per function body, by the flow
// phase; a generic function's instantiations share one location and warn
// once.
void LintFunctionBody(const FuncDefExprAST &FD) {
  if (!FD.getBody() || TestAnnotation::find(FD))
    return;
  const TurfType *Ret = sem::returnType(FD);
  if (Ret && !Ret->isVoid())
    return;
  if (!WarnsAsEmpty(FD.getBody(), FD.getLoc()))
    return;
  if (AnalysisFacts *F = Facts())
    if (!F->EmptyBodyReported
             .insert(FD.getLoc().Filename + ":" + std::to_string(FD.getLoc().Line) + ":" +
                     std::to_string(FD.getLoc().Col))
             .second)
      return;
  EmptyFunctionBodyWarning(FD.getLoc(), sem::sourceName(FD)).warn();
}
