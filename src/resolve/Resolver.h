/**
 * @file Resolver.h
 * @brief The Resolver pass: name resolution before type checking or codegen.
 *
 * Issue #18 — Two-Pass Resolver for Forward Declarations.
 *
 * Implements `class Resolver : public ASTVisitor`. A single call to
 * `Resolver::resolveAll(nodes)` walks the AST in two distinct passes:
 *
 *  **Pass 1 — Hoisting** (`hoistTopLevel`):
 *    Walk only top-level AST nodes (no recursion into bodies).
 *    For each `StructDeclExprAST`: call `SymTable_.registerStruct(Name)`.
 *    For each `FuncDefExprAST`: call `SymTable_.registerCurrentFileFunction(sym)`
 *      — only the signature (name, params, returnType), NOT the body.
 *    For each `ModuleImportExprAST`: register all functions in the module.
 *
 *  **Pass 2 — Full Resolution** (existing visitor behavior):
 *    Walk the entire AST, resolve all variable references, function calls,
 *    and type annotations. Because Pass 1 already registered all structs and
 *    functions, forward references resolve correctly.
 *
 * This two-pass design is why the compiler no longer needs
 * `Symbols()->LookupType()` in `ParseType()`: the parser creates a
 * `NamedType("MyStruct")` placeholder, and the Resolver's Pass 2 validates
 * it by looking up the name that was registered in Pass 1.
 *
 * Error handling strategy:
 *  - `visitVarDecl` — raises DuplicateDeclarationError if the same name is
 *    re-declared in the *same* scope. Shadowing an outer scope is allowed.
 *  - `visitVariable` — raises ReferenceError (with Damerau-Levenshtein
 *    suggestions) if the variable name is not found in any enclosing scope.
 *  - `visitStructDecl` — validates that all NamedType field references
 *    (including pointer-to-named-type fields) refer to structs registered in
 *    Pass 1. Primitive types and void are always allowed. Type-level
 *    validation (field types, initialization) is the TypeChecker's job.
 *
 * Design notes:
 *  - The Resolver owns its ResolverSymbolTable instance.
 *  - All child dispatch is done via `child->accept(*this)` so that every
 *    node type is recursed automatically without duplicating traversal code.
 *
 * @author a2ys
 * @copyright Copyright (c) 2026 TurfLang contributors.  Apache License.
 */

#ifndef RESOLVER_H
#define RESOLVER_H

#include "frontend/AST.h"
#include "frontend/ASTVisitor.h"
#include "resolve/ResolverSymbolTable.h"

#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/**
 * @brief Name-resolution pass for the Turflang multi-pass compiler pipeline.
 *
 * Usage:
 * @code
 *   SymbolTable Symbols; SymbolTableScope S(&Symbols); // F-S2, before the below
 *   Resolver resolver;
 *   resolver.resolve(programRoot);   // throws on the first error found
 * @endcode
 *
 * The Resolver walks the whole AST once before Codegen runs.  In the current
 * "shadow mode" (Phase 2 of the migration plan) its output is not yet fed into
 * Codegen; the pass is merely run for early error detection.
 *
 * Despite this header being LLVM-free/self-contained (see file doc comment
 * above), the Resolver is NOT fully decoupled from process-global state:
 * ParseStructDecl() (Parser, not this class) registers every parsed struct
 * into the current compilation's `Symbols()` (SymbolTable.h, F-S2), which
 * TypeChecker's visitMethodCall() later reads back from to decide whether a
 * call's base expression is a struct instance. `Symbols()` is null outside a
 * SymbolTableScope -- every read
 * site is null-guarded so skipping it will not crash, but every struct
 * registration and lookup silently becomes a no-op instead, which surfaces
 * later as misleading unrelated diagnostics (see issue #231). An embedder
 * constructing a bare `Resolver` outside main.cpp's own pipeline (e.g. a
 * unit test exercising just resolution) still needs a current table if the
 * source under test declares or calls into any struct.
 */
class Resolver : public ASTVisitor {
public:
  Resolver() = default;

  // ── Public entry points ────────────────────────────────────────────────────

  /**
   * @brief Resolve a single top-level expression / statement.
   *
   * Accepts any ExprAST node and dispatches via the visitor pattern.
   * Typically called once per top-level node produced by the parser.
   */
  void resolve(ExprAST *Node);

  /**
   * @brief TYPE-002 (S12b): resolve() a monomorphized clone -- as if it
   *        were declared inside module @p Module (ModuleStack_ carries
   *        that name for the duration, exactly as a real declaration
   *        hoisted from inside that module's own ModuleImportExprAST body
   *        would see), AND with resolveWritten()'s module-qualified-
   *        visibility check (isTypeVisibleUnqualified()) suppressed.
   *
   * Two independent fixes for two real bugs found live, both needed
   * together:
   *
   * 1. currentModuleName() -- used by resolveWritten() to decide
   *    whether a bare struct name like "List" is "local" and needs no
   *    `module::` qualification -- reads ModuleStack_, which is empty for
   *    an ordinary resolve() call issued from OUTSIDE any import's own
   *    body traversal (exactly the monomorphizer's position, sub-pass
   *    2b.5, main.cpp). Without pushing @p Module first, a clone of e.g.
   *    lib/std/collections/list.tr's `fn<T> List.push` fails re-resolving
   *    its own `self: List*` parameter with "'List' isn't visible here
   *    without qualification".
   *
   * 2. Once (1) is fixed, a DIFFERENT failure appears: a clone's
   *    SUBSTITUTED type arguments can name a struct from ANY module the
   *    ORIGINAL call site could see -- not just what the template's own
   *    declaring module imports. `List<JsonValue>.push`'s clone (declared
   *    in list.tr) needs to reference JsonValue (json.tr) -- something
   *    list.tr itself never imports, correctly, since an ordinary,
   *    non-generic List never needs to. The substituted VALUE is trusted
   *    instead of re-validated: it came from an already-resolved,
   *    already-successfully-typechecked expression at the ORIGINAL call
   *    site (TypeCheckerCall.cpp's collectGenericSubstitution() output),
   *    which only ever succeeds against a type that already passed this
   *    exact check once, in ITS OWN correct scope -- re-deriving that
   *    scope here, from a bare TurfTypePtr with no back-pointer to where
   *    it was written, is not possible, so the check is suppressed for
   *    the substituted parts instead of attempted incorrectly.
   */
  void resolveMonomorphizedClone(ExprAST *Node, const std::string &Module) {
    if (!Module.empty()) ModuleStack_.push_back(Module);
    bool SavedSuppress = SuppressUnqualifiedVisibilityCheck_;
    SuppressUnqualifiedVisibilityCheck_ = true;
    const bool SavedInClone = InMonomorphizedClone_;
    InMonomorphizedClone_ = true;
    struct Restore {
      bool &Flag;
      bool Saved;
      ~Restore() { Flag = Saved; }
    } RestoreInClone{InMonomorphizedClone_, SavedInClone};
    resolve(Node);
    SuppressUnqualifiedVisibilityCheck_ = SavedSuppress;
    if (!Module.empty()) ModuleStack_.pop_back();
  }

  /// See resolveMonomorphizedClone()'s doc comment, fix (2). Read by
  /// resolveWritten() (ResolverDecl.cpp) at both isTypeVisibleUnqualified()
  /// call sites. False for every ordinary resolve()/resolveAll() call --
  /// only resolveMonomorphizedClone() ever sets this, scoped to its own call.
  bool suppressUnqualifiedVisibilityCheck() const {
    return SuppressUnqualifiedVisibilityCheck_;
  }

  /**
   * @brief TYPE-002 (S13a): per-instantiation acyclicity check for one
   *        freshly-cloned, freshly-substituted generic struct.
   *
   * checkStructLayoutAcyclicity() (private, below) is the Pass-1, TEMPLATE-
   * level check: it walks every hoisted struct's fields as-declared, where a
   * generic struct's own type-parameter-typed field (`val: T`) carries no
   * edge at all (byValueEdgeTarget() finds no NamedType/GenericType/
   * TurfStructType to match). That check is already sufficient for every
   * generic struct in this language's stdlib today, because a direct BY-
   * VALUE self-reference (`struct Node<T> { next: Node<T> }`) is flagged
   * there directly, AS a self-edge, regardless of what T ends up being. What
   * the template-level check CANNOT see is a cycle that only exists once a
   * SPECIFIC type argument is substituted in -- e.g. `struct A<T> { val: T }`
   * instantiated as `A<B>` where `struct B { val: A<B> }`: at the template
   * level, A's own field is `val: T` (no edge), so the cycle through B is
   * invisible; only after substituting T -> B does `val: T` become
   * `val: B` and the DFS below correctly finds A_B -> B -> A_B.
   *
   * Reuses the exact same DFS/byValueEdgeTarget() machinery
   * (ResolverCore.cpp, anonymous namespace) as checkStructLayoutAcyclicity()
   * -- not a second checker -- scoped to a SINGLE new node (@p Clone, whose
   * OWN Name is already its unique mangled instantiation name and whose
   * Fields are already fully substituted to concrete types by the caller):
   * every OTHER struct already known to this Resolver (HoistedStructDecls_)
   * is trusted to already be acyclic (Pass 1 already proved that), so only
   * @p Clone itself needs to be walked as a DFS root.
   *
   * Raises StructLayoutCycleError directly (like the Pass-1 check already
   * does) if @p Clone's OWN fields close a cycle -- not re-wrapped in a
   * monomorphizer "in this instantiation" note, unlike a TypeChecker
   * failure (finishInstantiation(), Monomorphize.cpp): the diagnostic this
   * raises already names the concrete offending field chain directly, which
   * a generic re-wrapping would only make less precise.
   */
  void checkStructLayoutAcyclicityForClone(const StructDeclExprAST *Clone);

  /**
   * @brief Resolve an entire program (list of top-level nodes).
   *
   * Convenience wrapper that iterates over a vector of unique_ptr<ExprAST>
   * and calls resolve() on each one in order.
   *
   * @param RecoverPerDeclaration  See issue #246. When false (the default,
   *        unchanged behavior for every existing caller -- main.cpp's real
   *        compile pipeline relies on this): Pass 2 is one uninterrupted
   *        walk, so the FIRST TurfError raised anywhere unwinds straight
   *        back out of this whole call, to the caller's own single
   *        outer recovery point -- the correct, deliberate behavior for a
   *        pipeline that must never let Codegen run on a partially-
   *        resolved AST (main.cpp's own "Codegen must never run on an
   *        unresolved AST" invariant). When true, each top-level node
   *        instead gets its OWN recovery point (mirroring #228's identical
   *        fix for the parser's per-statement loop), so one declaration's
   *        semantic error doesn't prevent every OTHER declaration in the
   *        buffer from being resolved and having its own errors surfaced
   *        too -- errors are still recorded via the normal
   *        DiagnosticEngine::add() path either way; only whether a single
   *        error aborts the WHOLE call changes. Intended for tooling that
   *        wants best-effort, multi-diagnostic results (e.g.
   *        turf::analyze(), include/turf/Analysis.h) and will never feed
   *        the result to Codegen, not for the CLI's own real compile.
   *
   * Applies only to Pass 2. Pass 1 (hoistTopLevel) always aborts the whole
   * call on its first error regardless of this flag -- a hoisting failure
   * (e.g. two structs registered under the same name) leaves the symbol
   * table in a state Pass 2 cannot safely reason about for ANY
   * declaration, not just the one that caused it, unlike a Pass 2 failure,
   * which genuinely doesn't affect other declarations' correctness.
   */
  /// The entry file is checked as a module (`turfc --check --module`), not as
  /// a program: its `pub` signatures get checkNoPrivateInPublic() like an
  /// imported module's. @p Path is the entry file.
  void setEntryModuleFile(const std::string &Path) { EntryModuleFile_ = Path; }

  void resolveAll(const std::vector<std::unique_ptr<ExprAST>> &Nodes,
                  bool RecoverPerDeclaration = false);

  /**
   * @brief Reset internal scope tracking after a recovered error.
   *
   * Must be called before resuming resolution on subsequent top-level nodes
   * if a previous node raised an error (RecoverUnwind, Lexer.h).
   * Warning: Do not loop-with-recovery over multiple top-level nodes without
   * resetting scope depth, FunctionNestingDepth_, ModuleStack_, and
   * CurrentFuncTypeParams_ between iterations.
   *
   * ModuleStack_/CurrentFuncTypeParams_ (found via code review, added after
   * this method's first use in resolveAll()'s RecoverPerDeclaration loop):
   * both are set-before/cleared-after patterns around visitModuleImport()'s
   * and visitFuncDef()'s own body traversal (ResolverDecl.cpp), with no
   * RAII guard -- an error mid-body skips the clear the same way it used
   * to skip FunctionNestingDepth_/scope depth's reset before this method
   * existed. Left stale, a failing `import`'s ModuleStack_ entry makes
   * currentModuleName() return the wrong module for every UNRELATED
   * top-level declaration that follows in the same buffer; a failing
   * generic function's CurrentFuncTypeParams_ makes resolveWritten()
   * wrongly accept that function's own type parameter name (e.g. `T`) as
   * in-scope everywhere else too -- both silent mis-resolutions, not just
   * missing diagnostics. Both are simple "current value, no nesting across
   * top-level declarations" state (never legitimately non-empty at the
   * start of a fresh top-level node), so clearing unconditionally is
   * correct, mirroring FunctionNestingDepth_/scope depth's own reset here.
   */
  void resetForRecovery() {
    FunctionNestingDepth_ = 0;
    DeferDepth_ = 0; // a failed `defer` statement skips visitDefer()'s decrement
    SymTable_.resetToDepth(0);
    ModuleStack_.clear();
    CurrentFuncTypeParams_.clear();
    CurrentSizeParams_.clear();
    CurrentFuncDef_ = nullptr; // a failed body never reaches visitFuncDef()'s restore
    EnclosingFuncDef_ = nullptr;
  }

  // ── ASTVisitor overrides ───────────────────────────────────────────────────

  // ── Variables & Declarations ──────────────────────────────────────────────

  /**
   * @brief Register the declared variable in the current scope.
   *
   * Also recurses into the initializer expression (if present) so that
   * uses of variables inside the initializer are validated.
   *
   * Raises DuplicateDeclarationError if the name is already declared in the
   * *current* (innermost) scope.
   */
  void visitVarDecl(VarDeclExprAST &Node) override;

  /**
   * @brief Check that the referenced variable exists in an enclosing scope.
   *
   * Raises ReferenceError with Damerau-Levenshtein suggestions if the name
   * cannot be found in any scope from innermost to outermost.
   */
  void visitVariable(VariableExprAST &Node) override;

  // ── Control flow ──────────────────────────────────────────────────────────

  /**
   * @brief Walk a block, wrapping it in enterScope() / exitScope().
   *
   * Every statement inside the block is recursed via accept(*this).
   */
  void visitBlock(BlockExprAST &Node) override;
  void visitUnsafeBlock(UnsafeBlockExprAST &Node) override;

  // ── All other node types — just recurse into children ─────────────────────

  void visitNumber(NumberExprAST &Node) override { (void)Node; }
  void visitBool(BoolExprAST &Node) override { (void)Node; }
  void visitChar(CharExprAST &Node) override { (void)Node; }
  void visitString(StringExprAST &Node) override { (void)Node; }
  void visitNull(NullExprAST &Node) override { (void)Node; }

  void visitBinary(BinaryExprAST &Node) override;
  void visitUnary(UnaryExprAST &Node) override;
  void visitAddressOf(AddressOfExprAST &Node) override;
  void visitAssignment(AssignmentExprAST &Node) override;
  void visitCompoundAssignment(CompoundAssignmentExprAST &Node) override;
  void visitPostfixExpr(PostfixExprAST &Node) override;
  void visitCast(CastExprAST &Node) override;

  void visitIf(IfExprAST &Node) override;
  void visitWhile(WhileExprAST &Node) override;
  void visitDoWhile(DoWhileExprAST &Node) override;
  void visitFor(ForExprAST &Node) override;
  void visitForEach(ForEachExprAST &Node) override;
  void visitBreak(BreakExprAST &Node) override { (void)Node; }
  void visitContinue(ContinueExprAST &Node) override { (void)Node; }
  void visitReturn(ReturnExprAST &Node) override;
  void visitCompare(CompareExprAST &Node) override;
  void visitDefer(DeferExprAST &Node) override;

  void visitFuncDef(FuncDefExprAST &Node) override;
  /// visitFuncDef()'s work; visitFuncDef() adds a compile_error test's own
  /// recovery point around it (TestRegistry.h).
  void resolveFuncDef(FuncDefExprAST &Node);
  /// TDP-2-006: what `@test` asks of a function beyond its annotation's
  /// arguments (TestAnnotation::validate()): a plain top-level function, and
  /// an `error` outcome that names a real error variant.
  void checkTestFunction(const FuncDefExprAST &Node);
  void visitFuncCall(FuncCallExprAST &Node) override;
  void visitMethodCall(MethodCallExprAST &Node) override;

  void visitFieldAccess(FieldAccessExprAST &Node) override;
  void visitStructDecl(StructDeclExprAST &Node) override;
  void visitEnumDecl(EnumDeclExprAST &Node) override;
  void visitMachineDecl(MachineDeclExprAST &Node) override;
  void visitScopeAccess(ScopeAccessExprAST &Node) override;
  void visitErrorDecl(ErrorDeclExprAST &Node) override;
  void visitRecoverExpr(RecoverExprAST &Node) override;
  void visitTry(TryExprAST &Node) override;

  void visitArrayDecl(ArrayDeclExprAST &Node) override;
  void visitArrayLiteral(ArrayLiteralExprAST &Node) override;
  void visitArrayAccess(ArrayAccessExprAST &Node) override;
  void visitSlice(SliceExprAST &Node) override;
  void visitModuleImport(ModuleImportExprAST &Node) override;
  void visitSizeOf(SizeOfExprAST &Node) override;

  // ── FFI ────────────────────────────────────────────────────────────────────
  void visitExternFuncDecl(ExternFuncDeclExprAST &Node) override;

  // ── Accessors ──────────────────────────────────────────────────────────────

  /// Read-only access to the symbol table (e.g. for unit tests).
  const ResolverSymbolTable &symbolTable() const { return SymTable_; }

  /**
   * @brief Optional per-node scope-visibility snapshot hook -- see issue
   *        #244 (no position-indexed scope-query API existed for
   *        completions/autocomplete tooling).
   *
   * When set, fired once for every node the Pass-2 walk is ABOUT to visit
   * (before that node's own declarations, e.g. its own VarDeclExprAST
   * name, become visible), passing the node itself and every name visible
   * in scope at that exact point (SymTable_.getAllVisibleNames() --
   * unqualified names only, no kind/type metadata; see that method's own
   * doc comment for what it already covers).
   *
   * Fires from the Resolver's single existing child-dispatch chokepoints
   * (visitChild() below, and resolve() for top-level nodes) rather than
   * needing a callback added to every individual visitXXX() method, so
   * this covers the ENTIRE Pass-2 walk (every node, not just a hand-picked
   * subset) with no change to the traversal logic itself. Not fired during
   * Pass 1 (hoistTopLevel) -- hoisting doesn't visit function/block
   * bodies, so there's nothing position-relevant to snapshot there.
   *
   * A caller wanting "what's visible at position (line, col)" builds this
   * into a position -> names index themselves (the query facade's
   * AnalysisResult::symbolsInScope(), src/tooling/AnalysisFacade.cpp, is the
   * in-tree one) -- the Resolver itself stays storage-agnostic and has
   * zero overhead when this isn't set.
   */
  using ScopeSnapshotCallback =
      std::function<void(const ExprAST &Node,
                         const std::vector<std::string> &VisibleNames)>;
  void setScopeSnapshotCallback(ScopeSnapshotCallback CB) {
    ScopeSnapshotCB_ = std::move(CB);
  }

private:
  ScopeSnapshotCallback ScopeSnapshotCB_;
  ResolverSymbolTable SymTable_;
  int FunctionNestingDepth_ = 0;
  /// DX-8: set by resolveAll(..., RecoverPerDeclaration=true). A statement in
  /// a body then recovers on its own (visitBlock()): its error is reported,
  /// the statement is marked ResolutionFailed, and the next one is resolved.
  bool RecoverStatements_ = false;
  /// The walk state a statement's recovery restores (see visitBlock()).
  struct StatementState {
    size_t Depth;
    int FunctionNestingDepth;
    int DeferDepth;
    size_t ModuleStackSize;
    std::vector<std::string> FuncTypeParams;
    std::vector<std::string> SizeParams;
    const FuncDefExprAST *CurrentFuncDef;
    const FuncDefExprAST *EnclosingFuncDef;
    bool ReturnPassesFallible;
  };
  StatementState saveStatementState() const {
    return {SymTable_.currentDepth(), FunctionNestingDepth_, DeferDepth_, ModuleStack_.size(),
            CurrentFuncTypeParams_, CurrentSizeParams_, CurrentFuncDef_, EnclosingFuncDef_,
            ReturnPassesFallible_};
  }
  void restoreStatementState(const StatementState &S) {
    SymTable_.resetToDepth(S.Depth);
    FunctionNestingDepth_ = S.FunctionNestingDepth;
    DeferDepth_ = S.DeferDepth;
    ModuleStack_.resize(S.ModuleStackSize);
    CurrentFuncTypeParams_ = S.FuncTypeParams;
    CurrentSizeParams_ = S.SizeParams;
    CurrentFuncDef_ = S.CurrentFuncDef;
    EnclosingFuncDef_ = S.EnclosingFuncDef;
    ReturnPassesFallible_ = S.ReturnPassesFallible;
  }
  /// After a statement's recovery: a variable it declares is still declared,
  /// with the undecided type, so a later use is not reported again.
  void declareAfterFailedStatement(ExprAST *Stmt);
  /// DX-8: a use of a module whose `import` failed abandons the statement
  /// without a new diagnostic; the import's error explains it.
  void abandonIfModuleMissing(const std::string &Qualifier) const;
  // The instance method whose body is being visited, or null (a free function,
  // a static method, outside any function). Lets visitMethodCall() attribute a
  // `self.m()` call to its caller -- ResolverSymbolTable::noteSelfCall().
  const FuncDefExprAST *CurrentFuncDef_ = nullptr;
  // The function whose body is being visited, whatever kind it is (null outside
  // any). CurrentFuncDef_ above is deliberately instance-methods-only, so it
  // cannot say which function a failed name lookup happened in; this can
  // (visitVariable()'s E043 check).
  const FuncDefExprAST *EnclosingFuncDef_ = nullptr;
  // How many `defer` statements enclose the node being visited (LEC-004): a
  // `try` inside one is an error, since it would return out of a statement
  // that has already been scheduled to run on the way out (INV-DEFER-2).
  // Nested function definitions are forbidden, so a plain counter is enough --
  // no function body can start inside a `defer` and inherit its depth.
  int DeferDepth_ = 0;
  // True once the function being resolved has a `return <call>` whose callee
  // can return a `!T` (LEC-004: a pass-through return). Reset at the start of
  // each visitFuncDef() and read at its end, for NeverReturnsErrorWarning.
  bool ReturnPassesFallible_ = false;
  std::vector<std::string> ModuleStack_;
  // TYPE-002 (S12b): see resolveMonomorphizedClone()'s doc comment. Always
  // false outside that one method's own scoped set/restore.
  bool SuppressUnqualifiedVisibilityCheck_ = false;
  // The enclosing function's own `fn<...>` type parameter names, set for the
  // duration of visitFuncDef()'s body traversal and cleared on exit (a plain
  // member, not a stack, is safe since FunctionNestingDepth_ already forbids
  // nested function definitions -- see NestedFunctionError). Consulted by
  // visitVarDecl()'s resolveWritten() call so a bare generic type
  // parameter used as a local variable's declared type (`fn<T> f() { mut x:
  // T = ...; }`) isn't wrongly flagged as an unknown type.
  std::vector<std::string> CurrentFuncTypeParams_;
  /// The size parameters (`fn<T, N: size>`) of the function being resolved:
  /// one written as a type is E150 (resolveWritten()).
  std::vector<std::string> CurrentSizeParams_;

  // Every struct hoisted so far by hoistTopLevel()/hoistModuleBody() (main
  // file plus every transitively-imported module), in hoist order. Neither
  // of those functions keeps the AST node around once the NAME is
  // registered in SymTable_ (ResolverTypeRegistry only stores name ->
  // declaration location, never the fields -- see its own doc comment), so
  // checkStructLayoutAcyclicity() needs its own record of "which
  // StructDeclExprAST does this struct name mean" to walk field types at
  // all. Never cleared: a Resolver instance may run resolveAll() more than
  // once (main.cpp calls it once for FnASTs, once for TopLevelASTs, on the
  // SAME Resolver -- structs only ever appear in the former, but nothing
  // stops a future caller from splitting differently), and accumulating
  // across calls is what makes a struct declared in an earlier call still
  // participate in a cycle check that runs after a later one.
  std::vector<const StructDeclExprAST *> HoistedStructDecls_;

  // FDN-003: every generic struct TEMPLATE hoisted so far (`struct Box<T>`),
  // identity -> its own type-parameter names. Two rules read it:
  // resolveWritten() rejects one written without type arguments (`mut b:
  // Box = ...`) -- which otherwise reached Codegen as the unsized template
  // and failed as "generated LLVM IR is invalid" (the Parser used to catch
  // this for exactly one spelling, a hardcoded bare `List`, which also made
  // a user's own non-generic `struct List` unusable); and visitFuncDef()
  // rejects an instance method on one that declares no type parameters of
  // its own (see there).
  std::unordered_map<std::string, std::vector<std::string>> GenericStructIdentities_;

  // Module identity -> the file it was loaded from (ModuleImportExprAST's
  // ResolvedPath), recorded by Pass 1a. checkNoPrivateInPublic() reads it to
  // tell a package's root module from its internal modules.
  std::unordered_map<std::string, std::string> ModuleFiles_;
  // Set by setEntryModuleFile(); empty when the entry file is a program.
  std::string EntryModuleFile_;

  // ── Internal helpers ───────────────────────────────────────────────────────

  std::string currentModuleName() const {
    return ModuleStack_.empty() ? std::string() : ModuleStack_.back();
  }

  ResolverFunctionSymbol buildFunctionSymbol(const FuncDefExprAST &Node,
                                             const std::string &ModuleName) const;

  /// The one place an `extern fn`'s symbol is built. File-level externs,
  /// externs inside an imported module, and externs inside a function body all
  /// come through here, so a field added to the symbol (an annotation, say)
  /// cannot reach two of them and miss the third.
  ResolverFunctionSymbol buildExternSymbol(const ExternFuncDeclExprAST &Node,
                                           const std::string &ModuleName) const;

  /**
   * @brief Reject an `operator` declaration whose BOTH operand types are
   *        already in the compiler's builtin set (int/double/bool/char/
   *        Pointer) -- RFC §4.3's "builtin-pair" hard error, checked at the
   *        declaration site. `String` is deliberately excluded from that
   *        set, which is what makes `operator +(string, string)` legal --
   *        that's the entire point of this restructuring.
   *
   * Called from registerFunctionSignature() (the single choke point reached
   * by main-file hoisting, module hoisting, AND visitFuncDef -- so an
   * operator declared anywhere is always checked, not just top-level ones).
   * A no-op for any Sym whose BaseName doesn't start with "operator" (the
   * overwhelming majority of calls), so ordinary functions pay one prefix
   * check and nothing else.
   */
  /// E129 for a generic function whose type parameter neither a parameter
  /// nor the return type mentions (`fn<T> f(): int`): no call could bind it.
  /// One only the return type mentions (`fn<T> mk(): T`) is checked at each
  /// call instead (LG-4, TypeChecker::bindFromExpectedResult()).
  void validateGenericParamsInferable(const FuncDefExprAST &Node,
                                      const ResolverFunctionSymbol &Sym,
                                      const std::string &ModuleName) const;
  void validateOperatorDecl(const FuncDefExprAST &Node,
                            const ResolverFunctionSymbol &Sym) const;

  /// F-S3b: what a type name in a declaration's written types resolved to
  /// in Pass 1b, silently, by its syntax node (the NamedTypeRepr of the
  /// name). Pass 2 checks a declaration's types from their syntax again
  /// (resolveWritten()), and a name found here was resolved already: it is
  /// held only to what a resolved name is, as it was before F-S3b, when Pass
  /// 1b marked the type object itself resolved.
  using SilentResolutions = std::unordered_map<const TypeRepr *, std::string>;
  SilentResolutions Pass1bResolved_;

  /**
   * @brief The type the syntax @p R names, with every type name resolved to
   *        its TypeIdentity where one is visible from @p Context, with no
   *        diagnostic -- a name that does not resolve keeps its spelling.
   *
   * An unqualified name in @p Skip is left alone: an open
   * TurfGenericParamType when it is also in @p Open (a type parameter),
   * else the bare name (a size parameter, reported by Pass 2 where it is
   * used as a type). What each name resolved to is added to @p Record; a
   * name in @p Already is taken as resolved to what it says.
   */
  [[nodiscard]] TurfTypePtr resolveSilently(const TypeRepr *R, const std::string &Context,
                                            const std::vector<std::string> &Skip,
                                            const std::vector<std::string> &Open,
                                            SilentResolutions *Record = nullptr,
                                            const SilentResolutions *Already = nullptr) const;

  /**
   * @brief The type the syntax @p R names, each type name checked -- an
   *        unknown, ambiguous, private or not-imported one reported at @p
   *        Loc -- and resolved to its TypeIdentity.
   *
   * Shared by every position a type is written in (a declaration's fields,
   * parameters, return type and payloads; a variable's, an array's, a
   * `sizeof`'s, a struct pattern's and a call's type arguments), so all get
   * identical validation -- see the .cpp for which positions are checked
   * and the gap this closes.
   *
   * @param TypeParams Names declared in the enclosing `fn<...>`/`struct<...>`
   *                   parameter list (e.g. {"T"} for `fn<T> identity(x: T)`):
   *                   unqualified, they are that declaration's own open
   *                   parameters, TurfGenericParamType. The syntax cannot tell
   *                   a parameter `T` from a struct named `T`; this list does.
   * @param Already    Names resolved silently before (Pass1bResolved_ for a
   *                   declaration's own types).
   * @return A new semantic type; @p R is syntax and never changes (F-S3b).
   *         The caller records the result (the SemanticModel for a type
   *         written at a node, the registries for a declaration's).
   */
  [[nodiscard]] TurfTypePtr resolveWritten(const TypeRepr *R, SourceLocation Loc,
                                           const std::vector<std::string> &TypeParams = {},
                                           bool AllowBareGeneric = false,
                                           const SilentResolutions *Already = nullptr) const;
  /// What a resolved type @p Ty (a monomorphized clone's, a duplicate
  /// declaration's registered one) is still held to: a generic struct
  /// named with its arguments, the right number of them.
  void checkResolvedType(const TurfTypePtr &Ty, SourceLocation Loc,
                         const std::vector<std::string> &TypeParams = {},
                         bool AllowBareGeneric = false) const;
  /// A spelling's identity, or a diagnostic at @p Loc for why it has none
  /// (unknown, ambiguous, private, not imported, a size parameter).
  /// @p Candidates feed an unknown name's "did you mean".
  std::optional<std::string> resolveSpellingOrReport(const std::string &Qualifier,
                                                     const std::string &Spelling,
                                                     const std::vector<std::string> &Candidates,
                                                     SourceLocation Loc) const;
  /// E-MissingTypeArguments for a generic struct named without arguments.
  void rejectBareGeneric(const std::string &Id, SourceLocation Loc, bool AllowBareGeneric) const;
  /// False, after reporting, when @p Given type arguments do not match the
  /// declaration of @p BaseId.
  bool checkTypeArgumentCount(const std::string &BaseId, size_t Given, SourceLocation Loc) const;

  /// The type written in @p Slot of @p Node (@p Written, its syntax),
  /// resolved (resolveWritten(), with the enclosing function's type
  /// parameters) and recorded in the SemanticModel. In a monomorphized clone
  /// the Monomorphizer recorded it already, resolved: it is checked
  /// (checkResolvedType()) and kept.
  TurfTypePtr resolveTypeAt(const ExprAST &Node, size_t Slot, const TypeReprPtr &Written,
                            SourceLocation Loc, bool AllowBareGeneric = false);
  /// The signature the Monomorphizer recorded for @p Node when it is a
  /// monomorphized clone being resolved; null otherwise.
  const std::vector<ParamDecl> *cloneSignature(const FuncDefExprAST &Node) const;

  /// LG-1/LG-2: the types written as type arguments in an expression
  /// (`List<int>::default()`, `identity::<T>(x)`), checked and resolved as a
  /// declared type is (resolveWritten(), then this function's own type
  /// parameters made real), and recorded in the node's TypeSlot (F-S3b).
  /// Idempotent: a call's callee is seen twice.
  void resolveWrittenTypeArgs(const ExprAST &Node, size_t Slot, const TypeReprPtr &Written,
                              SourceLocation Loc);
  void resolveWrittenTypeArgs(const ExprAST &Node, const std::vector<TypeReprPtr> &Written,
                              SourceLocation Loc);
  void resolveWrittenTypeArgs(ExprAST *Expr);

  /**
   * @brief LEC-003: resolves one `matches` header's pattern tree inside its
   *        arm's scope -- declares each binding, validates each struct
   *        pattern's type spelling, resolves the value sub-patterns.
   *
   * @p ArmNames maps a binding name to the arm's ONE symbol for it. Every
   * stacked header of an arm shares the body, so the same name in two headers
   * must resolve to the same symbol; the first header to bind a name declares
   * it. @p HeaderNames collects the names THIS header binds, for the
   * same-names check the caller runs once all headers are read and for
   * catching `Point { x, y: x }` (one name bound twice in one pattern).
   */
  void resolveArmPattern(
      ExprAST *Pat, MatchesArm &Arm,
      std::unordered_map<std::string, std::shared_ptr<VariableSymbol>> &ArmNames,
      std::vector<std::string> &HeaderNames);

  /**
   * @brief LEC-004: settles what a `matches` header's `Type::Variant` spelling
   *        means, in place, before resolveArmPattern() reads it.
   *
   * The Parser cannot tell an error type from any other, so it reads
   * `Name::Name(...)` in a header as an error-variant pattern and a bare
   * `Name::Name` as an ordinary value. Here, with the type registry in hand:
   *  - a bare `E::V` whose `E` is an error type becomes an error-variant
   *    pattern (an error value has no other meaning a header could give it);
   *  - an error-variant pattern whose `Name` is NOT an error type is put back
   *    as the function call it was written as, so `matches strings::upper(x):`
   *    keeps the meaning it had before error patterns existed (a value
   *    pattern calling a module function, legal against a string subject).
   */
  void normalizeHeaderPattern(std::unique_ptr<ExprAST> &Slot);

  /// Validates an explicit `Module::TypeName` qualifier (from NamedType::
  /// getModule()/GenericType::getModule(), or a qualified struct-literal's
  /// ModuleQualifier) once @p TypeName is already confirmed to be a real,
  /// known struct/enum. A no-op (returns true) if @p Qualifier is empty --
  /// an unqualified reference has nothing to validate. Raises
  /// UnknownScopeQualifierError if @p Qualifier isn't a known module at
  /// all, or UnknownModuleSymbolError if it IS a real module but doesn't
  /// own @p TypeName (e.g. `mem::List` when List actually lives in
  /// `list`). Returns false in either error case (already raised), true
  /// if the qualifier is empty or correct.
  // ── Visibility (LEC-002, FREEZE.md §6.15) ──────────────────────────────────
  //
  // Every cross-module reference to a function or type is checked against the
  // declaration's `pub` mark. A reference from inside the declaring module is
  // never checked. All the diagnostics go through the two raise helpers so the
  // wording and the hints (which name the file, the keyword and the module's
  // public alternatives) cannot drift between the ways a private name can be
  // reached: `m::f()`, `m::T`, and `import m::name;`.

  /// LEC-008 (FREEZE.md 6.24): true if code in @p Context ("" = main file) may
  /// spell `Module::`. Otherwise raises ModuleNotImportedError (E145) naming
  /// @p Spelled (what the user wrote after the module, e.g. `printline`) and
  /// returns false. The module may EXIST (that is the point: it was loaded by
  /// someone else's import) -- callers have already ruled out an unknown name,
  /// which is a different error. Every place a module qualifier is spelled
  /// goes through here; the silent type-spelling resolver asks
  /// `SymTable_.isModuleImportedBy` directly because it must not report.
  bool requireModuleImported(const std::string &Module, const std::string &Context,
                             SourceLocation Loc, const std::string &Spelled) const;
  /// The silent form of the same question (no diagnostic): the prelude's
  /// modules, the context's own module, and what it imported with a plain
  /// `import m;`.
  bool mayQualifyWith(const std::string &Module, const std::string &Context) const;

  /// Raises PrivateSymbolAccessError (E088) for private function @p Name of
  /// module @p Module, pointing at its declaration.
  // SY-5: a module constant declared without `pub`, used from another module.
  void raisePrivateConstant(SourceLocation Loc, const std::string &Module,
                            const ResolverConstantSymbol &Const) const;
  void raisePrivateFunction(SourceLocation Loc, const std::string &Module,
                            const std::string &Name) const;
  /// Raises PrivateSymbolAccessError (E088) for private type @p Identity.
  void raisePrivateType(SourceLocation Loc, const std::string &Identity) const;
  /// Raises PrivateSymbolAccessError (E088) for a private method, given its
  /// registered key @p Key ("<owner identity>.<method>") and the module that
  /// declares it.
  void raisePrivateMethod(SourceLocation Loc, const std::string &Module,
                          const std::string &Key) const;
  /// Private-in-public (LEC-002 stage 5): raises E089 if any of @p Types
  /// mentions -- at any depth: pointer/reference target, array element,
  /// generic argument, `!T` success type, function-type parameter -- a type
  /// declared in the CURRENT module without `pub`, or -- when the current
  /// module is a package's root module, the only one importable from outside
  /// it -- a type declared in one of that package's internal modules, which
  /// no other package can name (E091). Called for each `pub`
  /// function signature and `pub` field. A no-op in the main file unless it is
  /// checked as a module (setEntryModuleFile(); otherwise a
  /// single-file program has no importer), inside a function body, and while
  /// re-resolving a monomorphized clone (its substituted types are the call
  /// site's, not something the declaration wrote).
  void checkNoPrivateInPublic(SourceLocation Loc, const std::string &ItemKind,
                              const std::string &ItemName,
                              const std::vector<const TurfType *> &Types) const;
  /// Drops, from @p Matches, every overload the current module may not call
  /// (private, declared in another module). If that leaves nothing but at
  /// least one overload was dropped, raises E088 at @p Loc and returns false.
  /// Overloads of one name can differ in visibility: a caller who can only
  /// see the `pub` ones must not have the private one join overload
  /// resolution -- it would make the call's meaning depend on a hidden name.
  bool filterToVisibleOverloads(
      std::vector<ResolverSymbolTable::ModuleFunctionMatch> &Matches,
      SourceLocation Loc, const std::string &Name) const;

  bool validateModuleQualifier(const std::string &Qualifier,
                               const std::string &TypeName,
                               SourceLocation Loc) const;

  /// Suggestion candidates for an unresolved `Left::Right` qualifier once
  /// @p Left has already been confirmed to be none of: a known enum, a
  /// known error type, a known struct, a known module, or a declared
  /// variable (every one of those has its own earlier, more specific
  /// check/error with an early return -- see visitFuncCall's and
  /// visitScopeAccess's own dispatch chains). At that point @p Left can
  /// only be a typo of one of those four global name kinds, so the
  /// candidate pool spans all four -- searching only enum names (the
  /// original, narrower behavior) missed a struct/error-type/module typo
  /// entirely, no matter how close the spelling.
  std::vector<std::string> unknownQualifierSuggestionCandidates() const;

  // ── Pass 1: Hoisting ───────────────────────────────────────────────────────
  // Walk only the top-level list, registering struct names and function
  // signatures.  No bodies are visited in this pass.

  // ── Pass 1a/1b: type identity (FDN-003) ─────────────────────────────────
  //
  // A type's identity is (owning module, name) -- TypeIdentity, Types.h.
  // Every struct/enum/machine/error declaration in every module is
  // registered FIRST (1a, hoistTypes), so that 1b can turn every
  // declaration-level type SPELLING (struct fields, function and extern
  // signatures, a method's receiver) into an identity before anything --
  // function-signature registration, the struct-layout cycle check --
  // captures or compares one. Pass 2 (resolveWritten() and the `Left::`
  // handling in visitFuncCall/visitScopeAccess) does the same for every
  // spelling inside a body, with diagnostics.

  /// 1a: register every type declared in @p Nodes (recursing into module
  /// bodies), plus every on-demand import's TYPE names.
  void hoistTypes(const std::vector<std::unique_ptr<ExprAST>> &Nodes);
  void hoistTypesIn(const ExprAST *Node, const std::string &ModuleName);
  /// The type half of registerOnDemandImports(), run in 1a so on-demand-
  /// imported types are already visible to 1b.
  void registerOnDemandTypeImports(const ModuleImportExprAST &Import,
                                   const std::string &ContextLabel);

  /// Pass 2: register an enum/machine/error type declared inside a function
  /// body (Pass 1a only sees top-level ones), reporting a second
  /// declaration of the same name as E034. See visitEnumDecl().
  void registerLocalTypeDecl(const ExprAST &Node, SourceLocation Loc);

  /// 1b: resolve declaration-level type spellings, silently -- an
  /// unresolvable spelling is left alone for Pass 2 to report with a real
  /// diagnostic (Pass 1 aborts the whole resolveAll() on its first error).
  /// The resolved types are registered (a struct's fields, an error's
  /// payloads) or recorded in the SemanticModel (a function's or an extern's
  /// signature); the declarations keep their types as written (F-S3b).
  void resolveDeclarationSpellings(const std::vector<std::unique_ptr<ExprAST>> &Nodes);
  void resolveDeclarationSpellingsIn(ExprAST *Node, const std::string &Module);

  /// The TypeIdentity a spelling (`Qualifier::Name`, or bare `Name` when
  /// @p Qualifier is empty) means from @p Context, or nullopt if it is
  /// unknown, not visible bare, ambiguous, or wrongly qualified. Silent;
  /// the diagnosing counterparts are resolveWritten() and
  /// resolveScopeLeftType().
  /// The errors @p Node lists after its return type (F-15b), or null when it
  /// lists none. With @p Report, each entry that names no error is E210 (or the
  /// diagnostic any unknown or private type gets); without, it is left out.
  ErrorSetPtr resolveErrorSet(const FuncDefExprAST &Node, const std::string &Module,
                              bool Report) const;

  std::optional<std::string> tryResolveTypeSpelling(const std::string &Qualifier,
                                                    const std::string &Name,
                                                    const std::string &Context) const;

  /// LEC-005: what kind of type a bare @p Name is in the current module --
  /// "struct", "enum", "error type", or a generic "type" (a machine) -- or ""
  /// when it names no visible type. Only feeds E040/E041's hint (a type used
  /// where a value or a function belongs), so it never raises.
  std::string visibleTypeKind(const std::string &Name) const;

  /// F-1: where a lambda is written. Recorded when the Resolver meets the
  /// reference the Parser left in its place (noteLambdaSite()); the lambda is
  /// a top-level function that comes after the declaration it was written
  /// in, so the entry is there when its body is resolved. Keyed by module and
  /// the lambda's name (LambdaName()).
  struct LambdaSite {
    /// The locals and parameters in scope at the reference.
    std::unordered_map<std::string, std::shared_ptr<VariableSymbol>> Locals;
    /// The reference, which gets one CaptureRead per capture.
    VariableExprAST *Ref = nullptr;
    /// The function the lambda is written in, itself a lambda when they nest.
    const FuncDefExprAST *Enclosing = nullptr;
  };
  std::unordered_map<std::string, LambdaSite> LambdaSites_;
  /// Set by resolveMonomorphizedClone(): a clone's capture lists are copied
  /// from its template, complete, and are resolved, not discovered.
  bool InMonomorphizedClone_ = false;
  /// F-1 phase 2 (#368): records the site of the lambda @p Ref names, or in
  /// a clone resolves the capture reads it already has.
  void noteLambdaSite(VariableExprAST &Ref);
  /// When the function being resolved is a lambda and @p Name is a local of
  /// a function around it, captures it (captureIn()) and returns the
  /// lambda's own copy; null otherwise. The caller has already found that
  /// @p Name is not a local of the lambda itself.
  std::shared_ptr<VariableSymbol> captureOuterLocal(const std::string &Name);
  /// The symbol @p Lambda reads for @p Name: an existing capture's, or a new
  /// capture's when @p Name is a local where @p Lambda is written -- or,
  /// through a lambda the site is itself inside, further out, which makes
  /// that lambda capture it too. Null when @p Name is none of these.
  std::shared_ptr<VariableSymbol> captureIn(FuncDefExprAST &Lambda, const std::string &Name);

  /// F-S3b: @p Fields, @p Decl's fields with their types resolved, become the
  /// struct's registered TurfStructType (Symbols()) -- the one copy of them
  /// every later pass reads (resolvedFieldsOf()). Nothing when @p Decl is a
  /// second declaration of its name (E034).
  void registerResolvedFields(const StructDeclExprAST &Decl,
                              std::vector<StructField> Fields) const;
  /// F-S3b: the same for an error type's payload fields, in both registries
  /// that hold the TurfUserErrorType (this Resolver's and Symbols()).
  void registerResolvedPayloads(const ErrorDeclExprAST &Decl,
                                std::vector<ErrorVariantInfo> Variants);
  void registerResolvedPayloads(const EnumDeclExprAST &Decl,
                                std::vector<ErrorVariantInfo> Variants);
  /// Registers an enum as the kind it is, one with payloads or one without.
  std::optional<ResolverSourceLocation> registerEnum(const EnumDeclExprAST &Enum,
                                                     const std::string &Module);
  /// The variants of @p TypeName with each field's type resolved and checked
  /// (visitErrorDecl(), visitEnumDecl()).
  std::vector<ErrorVariantInfo> checkPayloads(const std::string &TypeName,
                                              const std::vector<WrittenErrorVariant> &Written,
                                              bool Registered, bool IsPublic, bool IsError);

  /// `Left` of a `[Q::]Left::Right` expression, as a TypeIdentity, if it
  /// names a type -- rewriting the node's LeftName to that identity in
  /// place so every later reader (the rest of this pass, the TypeChecker,
  /// Codegen) sees the identity. Returns "" when Left names no type (a
  /// module, a variable, or nothing). Raises AmbiguousTypeReferenceError
  /// when a bare Left could mean two types.
  ///
  /// A bare Left that is not visible unqualified still resolves when
  /// exactly one type anywhere is spelled that way: `Vec2::zero()` never
  /// required `Vec2` to be bare-imported (static calls and enum variants
  /// are existence-checked, not visibility-gated -- 2.8.1 in
  /// modules_and_scope_resolution.md); construction keeps its own
  /// isTypeVisibleUnqualified() gate on top of this.
  std::string resolveScopeLeftType(ScopeAccessExprAST &Node, SourceLocation Loc);

  /// Hoist a single top-level node (struct name or function signature).
  void hoistTopLevel(const ExprAST *Node);

  /// Hoist an entire list of top-level nodes (convenience overload for
  /// resolveAll).
  void hoistTopLevel(const std::vector<std::unique_ptr<ExprAST>> &Nodes);

  /// Register all function signatures found inside an imported module body.
  /// Called by hoistTopLevel when it encounters a ModuleImportExprAST.
  void hoistModuleBody(const ExprAST *Body, const std::string &ModuleName);

  /**
   * @brief Reject a struct that contains itself by value, directly or
   *        through a chain of other structs (TYPE-001,
   *        docs/archive/ARCHITECTURE_OVERHAUL.md §8, INV-LAYOUT-1).
   *
   * Runs a grey/black-coloured DFS over the by-value containment graph
   * built from HoistedStructDecls_ (every struct hoisted so far, from the
   * main file and every transitively-imported module) and raises
   * StructLayoutCycleError on the first cycle found, naming the full path.
   * Reports one diagnostic per strongly-connected component, not per node
   * in it (a black-coloured node is never re-explored), so a cycle
   * touching several structs does not produce a diagnostic for each one.
   *
   * Called from resolveAll() right after hoistTopLevel(Nodes) -- i.e. at
   * the end of Pass 1, once every struct name in this call's node list is
   * registered, and strictly before Pass 2 (or anything else) ever
   * computes a layout, a default value, or a GC descriptor for one. Must
   * NOT run any earlier: a struct declared later in the same file/module
   * still needs to be in HoistedStructDecls_ for a forward-referencing
   * cycle (`struct A { b: B } struct B { a: A }`, B declared after A) to
   * be found at all.
   *
   * Edges in the graph: a field whose type is a struct (by name, via the
   * registry -- a field's parsed type is a NamedType placeholder, never
   * yet a resolved TurfStructType, at this point in the pipeline), an
   * array of a struct (`B[4]` contains 4 copies of `B`), or a GenericType
   * whose OWN base name is a registered struct (`Box<T>`'s `inner: Box<T>`
   * field is an edge to `Box` regardless of what `T` is -- see this
   * function's .cpp doc comment for why type arguments themselves are not
   * separately recursed into here). Deliberately NOT an edge: any pointer-
   * shaped field (`T*`, `&T`, `&?T`, `ptr` -- TurfType::isPointer() covers
   * all four via TurfReferenceType's inheritance from TurfPointerType, see
   * docs/architecture/pointers_and_references.md §2.1) -- a pointer field
   * is a fixed one word regardless of its pointee, which is exactly why it
   * is the correct, intended way to write a real recursive data structure
   * and must never be treated as containment.
   */
  void checkStructLayoutAcyclicity();

  /// Processes an on-demand import's requested symbols (ImportMode::Symbol/
  /// SymbolList/Wildcard) against the already-hoisted target module,
  /// registering each into ContextLabel's flat namespace ("" = main file,
  /// else the enclosing module doing the importing). No-op for
  /// ImportMode::Bare. Called right after hoistModuleBody() has fully
  /// populated the target module's own registrations, from both
  /// hoistTopLevel (ContextLabel="") and hoistModuleBody's own nested-
  /// import case (ContextLabel=the enclosing module's name).
  void registerOnDemandImports(const ModuleImportExprAST &Import,
                               const std::string &ContextLabel);

  /// Register one function's signature (name, params, return type) in
  /// SymTable_ under the given module namespace ("\'" = current file).
  void registerFunctionSignature(const FuncDefExprAST &Node,
                                 const std::string &ModuleName);

  /**
   * @brief Hoist a top-level `export immut NAME: TYPE = LITERAL;` into
   * SymTable_'s current-file or module constant registry (mirrors
   * registerFunctionSignature()'s empty-vs-named ModuleName split). Called
   * from both hoistTopLevel (ModuleName="") and hoistModuleBody
   * (ModuleName=the module being hoisted) so an exported constant is
   * visible to forward references regardless of which file it's declared
   * in, exactly like functions already are.
   *
   * Validates and raises here (not in visitVarDecl) because hoisting is
   * unconditional -- an invalid export (non-literal initializer, `export
   * mut`) must be caught even if the declaration is never subsequently
   * visited by Pass 2 due to an earlier unrelated parse error aborting
   * that statement's recovery.
   *
   * Does NOT check FunctionNestingDepth_ -- hoisting only ever walks
   * top-level nodes (see hoistTopLevel's own doc comment), so a `export`
   * written inside a function body never reaches this helper at all; that
   * case is instead caught by visitVarDecl in Pass 2 (the only pass that
   * actually descends into function bodies).
   */
  void hoistExportedConstant(const VarDeclExprAST &Var,
                             const std::string &ModuleName);

  /// Dispatch to @p Node if non-null (no-op otherwise). The single shared
  /// chokepoint EVERY Pass-2 child dispatch goes through -- see
  /// ScopeSnapshotCallback's doc comment above for why that makes this the
  /// right (and only) place to fire it.
  void visitChild(ExprAST *Node) {
    if (!Node)
      return;
    if (ScopeSnapshotCB_)
      ScopeSnapshotCB_(*Node, SymTable_.getAllVisibleNames());
    Node->accept(*this);
  }

  /// Convenience: dispatch a const child.
  void visitChild(const ExprAST *Node) {
    if (Node)
      visitChild(const_cast<ExprAST *>(Node));
  }
};

// Save (push) / restore (pop) the Resolver's per-compile state that
// outlives any one Resolver instance -- today only the set of functions
// already warned about in visitFuncDef(). Push leaves it empty. Called only
// by the query facade (src/tooling/AnalysisFacade.cpp), alongside
// PushParserCompileState() (Parser.h).
void PushResolverCompileState();
void PopResolverCompileState();

/// True the FIRST time a warning of @p Kind is reported at @p Loc in the
/// current compile. This compiler checks every function body twice (once on
/// the pre-pass tree, once on the main-pass tree), so a warning raised from a
/// pass that runs on both would otherwise appear twice; the set it consults is
/// the one Push/PopResolverCompileState() scope, so an embedding tool that
/// re-analyses in one process does not lose a warning the second time.
bool FirstWarningAt(const std::string &Kind, const SourceLocation &Loc);

#endif // RESOLVER_H
