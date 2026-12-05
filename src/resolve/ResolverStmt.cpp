/**
 * @file ResolverStmt.cpp
 * @brief Statement/control-flow resolution: var decl, block, if/while/do-while/for/for-each, return.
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
#include "resolve/SymbolTable.h"

#include <algorithm> // std::find

#include "frontend/AST.h"
#include "frontend/Parser.h" // Parser().MissingModules
#include "frontend/ASTChildWalker.h"
#include "sema/Builtins.h"        // LookupBuiltin — for skipping bare intrinsics in visitFuncCall
#include "diagnostics/Errors.h"          // ReferenceError, DuplicateDeclarationError
#include "resolve/ResolverSymbolTable.h"
#include "resolve/ResolverInternal.h"
#include "diagnostics/SuggestionIndex.h" // SuggestionIndex::suggestVisible
#include "sema/Types.h"           // RankedSuggestions

#include <memory>
#include <unordered_set>



// ─── Core Issue #4 visitors ───────────────────────────────────────────────────

// Walk VarDecl nodes: recurse into the initializer first (so the RHS can't
// see the variable being declared, matching Turf's semantics), then add the
// name to the current scope.
void Resolver::visitVarDecl(VarDeclExprAST &Node) {
  // DX-8: the parser's stand-in for a declaration that failed to parse
  // after its name. Its error is reported; it only declares the name.
  if (Node.parseFailed()) {
    sem::setFact(Node, SemanticModel::Fact::ResolutionFailed);
    declareAfterFailedStatement(&Node);
    return;
  }
  if (Node.isExported()) {
    // `export` is only legal at the top level (FunctionNestingDepth_ is
    // incremented only for the duration of a function body traversal --
    // see visitFuncDef) -- grammatically this node parses in ANY statement
    // position (see its doc comment in AST.h), so this is the ONLY place
    // that rule is actually enforced.
    if (FunctionNestingDepth_ > 0) {
      ExportOutsideTopLevelError(Node.getLoc(), Node.getName()).raise();
      return;
    }
    // Already fully registered by hoistExportedConstant() in Pass 1 -- an
    // exported constant has no real scope storage (declareVariable() is
    // never called for it), so there is nothing left for Pass 2 to do here.
    return;
  }

  // Validate the declared type name -- struct fields, function params, and
  // return types already go through validateNamedType() (see its doc
  // comment), but a plain variable declaration never did. Without this,
  // `mut x: NoSuchStruct = 5;` compiled with no "unknown type" diagnostic at
  // all -- it silently reached the TypeChecker's ordinary type-MISMATCH path
  // instead ("Cannot initialise 'NoSuchStruct' variable 'x' with value of
  // type 'int'"), which is real but misleading: it implies NoSuchStruct is
  // a genuine type that just doesn't match int, not that the name itself
  // was never declared anywhere.
  // A diagnostic about the type points at the type, not at `mut`.
  const SourceLocation &NameAt = Node.getNameLoc().Line > 0 ? Node.getNameLoc() : Node.getLoc();
  const SourceLocation &TypeAt = Node.getTypeLoc().Line > 0 ? Node.getTypeLoc() : NameAt;
  // F-S3b: recorded (below), never written back into the declaration.
  TurfTypePtr Resolved = validateNamedType(sem::declaredTypePtr(Node), TypeAt,
                                           CurrentFuncTypeParams_);

  // Rewrite a bare `T` (or `T*`, `T[]`, `List<T>`, ...) in this local
  // variable's declared type into a real TurfGenericParamType, exactly like
  // buildFunctionSymbol() already does for a generic function/method's own
  // parameters/return type (ResolverDecl.cpp) and visitStructDecl() already
  // does for a generic struct's fields -- see substituteTypeParams()'s own
  // doc comment (ResolverCore.cpp) for the full rationale. A plain
  // VarDeclExprAST inside a generic function/method BODY was the one
  // remaining place ParseType()'s NamedType("T") placeholder never got
  // converted: validateNamedType() above only checks the name is a known
  // type-param (harmless leniency), it never rewrites the AST, so
  // typesCompatible()'s type-erasure fast path (Types.cpp, matches on a
  // real TurfGenericParamType specifically) never fired for a local like
  // `immutable key: T = self.data[i];` inside `fn<T> List.sort(...)`.
  // Confirmed live: that exact line rejected with "Cannot initialise 'int'
  // variable 'keyInt' with value of type 'T'" even though Codegen has
  // always handled this correctly (T erases to a plain 64-bit slot).
  // Non-generic contexts (CurrentFuncTypeParams_ empty) are a no-op, same
  // guard substituteTypeParams() already has internally.
  sem::setResolvedWritten(Node, sem::TypeSlot::Own,
                          substituteTypeParams(Resolved, CurrentFuncTypeParams_));

  // 1. Resolve the initializer expression before registering the new name.
  //    This prevents `int x = x;` from passing the resolver.
  visitChild(Node.getInitializer());

  // 2. Register in the current scope.
  //    declareVariable() throws std::runtime_error on re-declaration in the
  //    same scope; we catch it and re-raise as a proper compiler diagnostic.
  //    On success it returns the shared_ptr we attach to the AST node (#5).
  try {
    // The variable is declared at its name: "declared here" notes and the
    // unused-variable warning point there.
    ResolverSourceLocation Loc{NameAt.Line, NameAt.Col};
    sem::setResolvedSymbol(Node, SymTable_.declareVariable(Node.getName(), sem::declaredTypePtr(Node), Loc, Node.isImmutable()));
    if (const SourceLocation &T = Node.getTypeLoc();
        sem::resolvedSymbol(Node) && T.EndCol > T.Col && T.EndLine == T.Line) {
      sem::resolvedSymbol(Node)->TypeLoc = {T.Line, T.Col};
      sem::resolvedSymbol(Node)->TypeEndCol = T.EndCol;
    }
  } catch (const std::runtime_error &) {
    // The name is already in the current scope — emit a rich diagnostic.
    // Look up the previous declaration for the "declared at line N" note.
    auto Prev = SymTable_.lookupVariable(Node.getName());
    if (Prev) {
      SourceLocation PrevLoc{Prev->DeclLoc.Line, Prev->DeclLoc.Col};
      DuplicateDeclarationError(NameAt, Node.getName(), PrevLoc).raise();
    } else {
      // Fallback (should not happen, but be safe).
      SyntaxError(NameAt, ErrCode::DuplicateDeclaration, "I found `" + Node.getName() +
                                     "` declared twice in this scope.")
          .raise();
    }
  }
}


// Walk Block nodes: bracket child traversal with enterScope/exitScope.
void Resolver::visitBlock(BlockExprAST &Node) {
  SymTable_.enterScope();
  bool SkipRest = false;
  for (const auto &Expr : Node.getExpressions()) {
    // A failed local type or function declaration leaves its name undeclared,
    // and the statements after it would report every use of that name: they
    // are left unresolved (and unchecked) instead.
    if (SkipRest) {
      if (Expr)
        sem::setFact(*Expr, SemanticModel::Fact::ResolutionFailed);
      continue;
    }
    if (!RecoverStatements_) {
      visitChild(Expr.get());
      continue;
    }
    // DX-8: each statement recovers on its own, so one mistake leaves the
    // rest of the body resolved.
    const StatementState Saved = saveStatementState();
    const bool SavedRecoverActive = g_recoverActive;
    g_recoverActive = true;
    try {
      visitChild(Expr.get());
    } catch (const RecoverUnwind &) {
      restoreStatementState(Saved);
      if (Expr)
        sem::setFact(*Expr, SemanticModel::Fact::ResolutionFailed);
      declareAfterFailedStatement(Expr.get());
      const ExprAST *E = Expr.get();
      SkipRest = dynamic_cast<const StructDeclExprAST *>(E) || dynamic_cast<const EnumDeclExprAST *>(E) ||
                 dynamic_cast<const ErrorDeclExprAST *>(E) || dynamic_cast<const MachineDeclExprAST *>(E) ||
                 dynamic_cast<const FuncDefExprAST *>(E) || dynamic_cast<const ExternFuncDeclExprAST *>(E);
    }
    g_recoverActive = SavedRecoverActive;
  }
  SymTable_.exitScope();
}

void Resolver::abandonIfModuleMissing(const std::string &Qualifier) const {
  if (g_recoverActive && Parser().MissingModules.count(Qualifier))
    throw RecoverUnwind{};
}

void Resolver::declareAfterFailedStatement(ExprAST *Stmt) {
  // Undecided even when a type is written: the written type may be what
  // failed (`immut b: mod::Box = ...` where `mod` is not imported).
  auto Declare = [&](auto &Node, const std::string &Name, const SourceLocation &At,
                     bool Immutable) {
    try {
      sem::setResolvedSymbol(Node, SymTable_.declareVariable(Name, TurfUndecided(),
                                                             ResolverSourceLocation{At.Line, At.Col},
                                                             Immutable));
    } catch (const std::runtime_error &) {
    }
  };
  if (auto *VD = dynamic_cast<VarDeclExprAST *>(Stmt)) {
    if (VD->isExported() || sem::resolvedSymbol(*VD))
      return;
    Declare(*VD, VD->getName(), VD->getNameLoc().Line > 0 ? VD->getNameLoc() : VD->getLoc(),
            VD->isImmutable());
  } else if (auto *AD = dynamic_cast<ArrayDeclExprAST *>(Stmt)) {
    if (!sem::resolvedSymbol(*AD))
      Declare(*AD, AD->getName(), AD->getLoc(), AD->isImmutable());
  }
}

// `unsafe { }` (issue #238): a pure lexical gate, not a Resolver concern --
// all raw-pointer-use enforcement lives in the TypeChecker (see
// TypeChecker::visitUnsafeBlock()'s UnsafeDepth_ tracking). Resolver only
// needs to keep resolving names inside the body; Body is always a
// BlockExprAST (see ParseUnsafeExpr()), so delegating straight to it
// reuses visitBlock()'s own enterScope/exitScope bracket above instead of
// duplicating it here.
void Resolver::visitUnsafeBlock(UnsafeBlockExprAST &Node) {
  visitChild(Node.getBodyMut());
}



void Resolver::visitIf(IfExprAST &Node) {
  for (const auto &Branch : Node.getBranches()) {
    visitChild(Branch.Cond.get());
    visitChild(Branch.Body.get());
  }
  visitChild(Node.getElseBody());
}


void Resolver::visitWhile(WhileExprAST &Node) {
  visitChild(Node.getCond());
  visitChild(Node.getBody());
}


void Resolver::visitDoWhile(DoWhileExprAST &Node) {
  visitChild(Node.getBody());
  visitChild(Node.getCond());
}


void Resolver::visitFor(ForExprAST &Node) {
  // ForExprAST desugars to:  { <var> = start;  while <var> < end { body; step } }
  // The Resolver mirrors that structure:
  //   1. Resolve start and end expressions in the *outer* scope (they can't
  //      reference the loop variable itself — it doesn't exist yet).
  //   2. Push a new scope for the loop variable + body + step.
  //   3. Register the induction variable as int (Codegen infers int from the
  //      start value, which is the same rule we apply here).
  //   4. Resolve the body and step inside that scope.
  //   5. Exit the scope so the loop variable doesn't leak.

  visitChild(Node.getStart());
  visitChild(Node.getEnd());

  SymTable_.enterScope();

  // Register the induction variable as int — mirrors Codegen's type inference.
  // If the start expression is a double literal the TypeChecker (Issue #7)
  // will refine this, but int is the right default for range-based loops.
  // Capture the returned symbol and attach it to the AST node (Issue #5).
  try {
    ResolverSourceLocation Loc{Node.getLoc().Line, Node.getLoc().Col};
    sem::setResolvedLoopVar(Node, SymTable_.declareVariable(Node.getVarName(), TurfInt(), Loc));
  } catch (const std::runtime_error &) {
    auto Prev = SymTable_.lookupVariable(Node.getVarName());
    SourceLocation ErrLoc = Node.getLoc();
    if (Prev) {
      SourceLocation PrevLoc{Prev->DeclLoc.Line, Prev->DeclLoc.Col};
      DuplicateDeclarationError(ErrLoc, Node.getVarName(), PrevLoc).raise();
    } else {
      SyntaxError(ErrLoc, ErrCode::DuplicateDeclaration, "I cannot declare the loop variable `" + Node.getVarName() +
                               "` because that name is already declared.")
          .raise();
    }
  }

  // Step must be resolved inside the scope so it can reference the loop var
  // (e.g. `step i += 1` uses i).
  visitChild(Node.getStep());
  visitChild(Node.getBody());

  SymTable_.exitScope();
}


// The hint for a loop variable whose name is taken: a loop always declares
// its variables, so there is no `x = value;` form to suggest.
static std::string loopVariableHint(const ForEachExprAST &Node) {
  if (Node.hasIndexVar() && Node.getIndexVarName() == Node.getValueVarName())
    return "Give the index and the value two names, as in `for (i, " +
           Node.getValueVarName() + ") in ...`.";
  return "A loop declares its own variable: give it a name that is not declared "
         "yet, as in `for item in ...`.";
}

void Resolver::visitForEach(ForEachExprAST &Node) {
  // Mirrors visitFor()'s structure:
  //   1. Resolve the iterable in the *outer* scope (loop vars don't exist yet).
  //   2. Push a new scope, declare the loop variable(s).
  //   3. Resolve the body inside that scope.
  //   4. Exit the scope so the loop variable(s) don't leak.

  visitChild(Node.getIterable());

  SymTable_.enterScope();

  ResolverSourceLocation Loc{Node.getLoc().Line, Node.getLoc().Col};

  // Value var gets the `guess` placeholder here -- the Resolver doesn't do
  // type inference (that's TypeChecker's job). TypeChecker::visitForEach()
  // overwrites Node.resolvedValueVar()->Type with the array's real element
  // type once it's known, as for `mut x = ...;`. A concrete placeholder
  // (`int`) was taken at its word: `f(x)` on an element of an array of
  // function values was E135 "variable of type 'int'".
  try {
    sem::setResolvedValueVar(Node, 
        SymTable_.declareVariable(Node.getValueVarName(), TurfGuess(),
                                  Node.ValueVarLoc.Line > 0
                                      ? ResolverSourceLocation{Node.ValueVarLoc.Line,
                                                               Node.ValueVarLoc.Col}
                                      : Loc));
  } catch (const std::runtime_error &) {
    auto Prev = SymTable_.lookupVariable(Node.getValueVarName());
    SourceLocation ErrLoc = Node.ValueVarLoc.Line > 0 ? Node.ValueVarLoc : Node.getLoc();
    if (Prev) {
      SourceLocation PrevLoc{Prev->DeclLoc.Line, Prev->DeclLoc.Col};
      DuplicateDeclarationError(ErrLoc, Node.getValueVarName(), PrevLoc)
          .withHint(loopVariableHint(Node))
          .raise();
    } else {
      SyntaxError(ErrLoc, ErrCode::DuplicateDeclaration, "I cannot declare the loop variable `" + Node.getValueVarName() +
                               "` because that name is already declared.")
          .raise();
    }
  }

  // Index var (paired form only) is genuinely always int -- not a
  // placeholder, TypeChecker doesn't need to touch it. Declaring it in the
  // same scope as the value var means `for (x, x) in arr` naturally hits
  // declareVariable()'s same-scope-duplicate throw below.
  if (Node.hasIndexVar()) {
    try {
      sem::setResolvedIndexVar(Node, 
          SymTable_.declareVariable(Node.getIndexVarName(), TurfInt(),
                                    Node.IndexVarLoc.Line > 0
                                        ? ResolverSourceLocation{Node.IndexVarLoc.Line,
                                                                 Node.IndexVarLoc.Col}
                                        : Loc));
    } catch (const std::runtime_error &) {
      auto Prev = SymTable_.lookupVariable(Node.getIndexVarName());
      // `for (x, x)`: the second name written is the one declared twice.
      SourceLocation ErrLoc = Node.getIndexVarName() == Node.getValueVarName()
                                  ? Node.ValueVarLoc
                                  : Node.IndexVarLoc;
      if (ErrLoc.Line <= 0)
        ErrLoc = Node.getLoc();
      if (Prev) {
        SourceLocation PrevLoc{Prev->DeclLoc.Line, Prev->DeclLoc.Col};
        if (Node.getIndexVarName() == Node.getValueVarName() && Node.IndexVarLoc.Line > 0)
          PrevLoc = Node.IndexVarLoc;
        DuplicateDeclarationError(ErrLoc, Node.getIndexVarName(), PrevLoc)
            .withHint(loopVariableHint(Node))
            .raise();
      } else {
        SyntaxError(ErrLoc, ErrCode::DuplicateDeclaration, "I cannot declare the loop variable `" + Node.getIndexVarName() +
                                 "` because that name is already declared.")
            .raise();
      }
    }
  }

  visitChild(Node.getBody());

  SymTable_.exitScope();
}


void Resolver::visitReturn(ReturnExprAST &Node) {
  visitChild(Node.getVal());

  // LEC-004: `return f();` in a `!T` function hands `f`'s error back
  // unchanged when `f` itself returns a `!T` (the pass-through return,
  // FREEZE.md §6.18) -- as much "this function can fail" as returning an
  // error by name, which CollectReturnedErrorTypeNames() cannot see (it runs
  // before anything is resolved, so it has no idea what `f` returns). Noted
  // here, where a call's overloads are known: a free function's candidates
  // directly. A method call's target is only chosen by the TypeChecker (it
  // depends on the receiver's type), so one is assumed to pass through --
  // the warning this feeds (NeverReturnsErrorWarning) only ever suppresses.
  if (const auto *Val = Node.getVal()) {
    if (const auto *Call = dynamic_cast<const FuncCallExprAST *>(Val)) {
      for (const auto &Candidate : sem::callCandidates(*Call))
        if (Candidate && Candidate->ReturnType && Candidate->ReturnType->isErrorUnion())
          ReturnPassesFallible_ = true;
    } else if (dynamic_cast<const MethodCallExprAST *>(Val)) {
      ReturnPassesFallible_ = true;
    }
  }
}

namespace {
// Finds a `return`/`break`/`continue` that would escape PAST a deferred
// statement (LANG-003, ARCHITECTURE_OVERHAUL.md §8: "a deferred statement may
// not return, break, or continue out of itself"). It walks every child the
// ASTChildWalker knows, so a jump in an expression position is found too:
// `defer p = return p;` and `defer g(return p);` reach Codegen otherwise,
// where flushing the defer at that `return` runs the same `return` again
// until the stack overflows (turf-fuzz #42).
//
// A break/continue inside a loop that began INSIDE the deferred statement is
// absorbed by that loop (it never reaches past the defer) and is not flagged;
// the loop's condition, bounds and iterable are outside its body, so a jump
// there is. A `return` always escapes, through any number of nested loops.
// `defer f() recover run { return 5; };`: a `recover` block's jump acts on the
// function or loop containing the `recover` (docs/architecture/
// errors_and_recover.md §1.4.2), here the one the defer is about to leave, so
// it is flagged like any other.
class EscapingControlFlowFinder : public ASTChildWalker {
public:
  const ExprAST *Found = nullptr;

  void visitReturn(ReturnExprAST &Node) override {
    if (!Found)
      Found = &Node;
  }
  void visitBreak(BreakExprAST &Node) override {
    if (!Found && LoopDepth_ == 0)
      Found = &Node;
  }
  void visitContinue(ContinueExprAST &Node) override {
    if (!Found && LoopDepth_ == 0)
      Found = &Node;
  }
  void visitWhile(WhileExprAST &Node) override {
    visitChild(Node.getCond());
    visitLoopBody(Node.getBody());
  }
  void visitDoWhile(DoWhileExprAST &Node) override {
    visitLoopBody(Node.getBody());
    visitChild(Node.getCond());
  }
  void visitFor(ForExprAST &Node) override {
    visitChild(Node.getStart());
    visitChild(Node.getEnd());
    visitChild(Node.getStep());
    visitLoopBody(Node.getBody());
  }
  void visitForEach(ForEachExprAST &Node) override {
    visitChild(Node.getIterable());
    visitLoopBody(Node.getBody());
  }

private:
  int LoopDepth_ = 0;
  void visitLoopBody(const ExprAST *Body) {
    ++LoopDepth_;
    visitChild(Body);
    --LoopDepth_;
  }
};

const ExprAST *FindEscapingControlFlow(const ExprAST *Stmt) {
  EscapingControlFlowFinder Finder;
  Finder.visitChild(Stmt);
  return Finder.Found;
}
} // namespace

void Resolver::visitDefer(DeferExprAST &Node) {
  ++DeferDepth_;
  visitChild(Node.getStmt());
  --DeferDepth_;

  if (const ExprAST *Bad = FindEscapingControlFlow(Node.getStmt())) {
    // ExprAST has no virtual getLoc() (every concrete node type defines its
    // own, non-polymorphically -- docs/architecture/compiler_pipeline.md
    // §6), so the three candidate kinds FindEscapingControlFlow() can ever
    // return have to be re-distinguished here to read their location back.
    if (auto *Ret = dynamic_cast<const ReturnExprAST *>(Bad))
      DeferControlFlowError(Ret->getLoc(), "return").raise();
    else if (auto *Brk = dynamic_cast<const BreakExprAST *>(Bad))
      DeferControlFlowError(Brk->getLoc(), "break").raise();
    else if (auto *Cont = dynamic_cast<const ContinueExprAST *>(Bad))
      DeferControlFlowError(Cont->getLoc(), "continue").raise();
  }
}
