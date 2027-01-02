#ifndef SEMA_DECISIONS_H
#define SEMA_DECISIONS_H

// What resolution and type checking decided about a node, asked by node:
// sem::resolvedSymbol(Var), sem::fact(Cmp, SemanticModel::Fact::Exhaustive),
// ... Each reads or records the current compilation's SemanticModel (F-S3,
// decision D-30, docs/development/changes/F-S3.md) under the node's id; the
// AST itself holds only what the parser built.
//
// A pass runs inside a compilation, so it always has a current model. Outside
// one (a tool holding an AnalysisResult after the analysis ended) nothing is
// current and every read here answers "not decided": a tool asks the facade
// (include/turf/Analysis.h), which reads the result's own model.

#include "frontend/AST.h"
#include "sema/SemanticModel.h"

namespace sem {

// ── Facts and types any node can carry ─────────────────────────────────────

inline bool fact(const ExprAST &N, SemanticModel::Fact F) {
  return ReadModel().fact(N.getNodeID(), F);
}
inline void setFact(const ExprAST &N, SemanticModel::Fact F, bool On = true) {
  WriteModel().setFact(N.getNodeID(), F, On);
}
inline TurfTypePtr typeFor(const ExprAST &N, SemanticModel::TypeRole R) {
  return ReadModel().typeFor(N.getNodeID(), R);
}
inline void setTypeFor(const ExprAST &N, SemanticModel::TypeRole R, TurfTypePtr Ty) {
  WriteModel().setTypeFor(N.getNodeID(), R, std::move(Ty));
}
inline const std::vector<TurfTypePtr> &fieldTypes(const ExprAST &N) {
  return ReadModel().fieldTypes(N.getNodeID());
}
inline std::vector<TurfTypePtr> &mutFieldTypes(const ExprAST &N) {
  return WriteModel().fieldTypesFor(N.getNodeID());
}

// ── FuncCallExprAST ─────────────────────────────────────────────────────────
/// All overloads matching the call name (the Resolver). The TypeChecker
/// narrows them to one.
inline const FunctionSymbolList &callCandidates(const FuncCallExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::Call);
}
inline FunctionSymbolList &mutCallCandidates(const FuncCallExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::Call);
}
/// The single overload selected by TypeChecker::visitFuncCall() after
/// narrowing callCandidates() to one match (arity + type compatible).
/// For bare intrinsics (typeof, sizeof, …) this is left null — the
/// TypeChecker still sets the node's type directly.
/// A tool reads it through the facade (AnalysisResult::functionOf()).
inline const std::shared_ptr<ResolverFunctionSymbol> &resolvedCallTarget(const FuncCallExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::Call);
}
inline void setResolvedCallTarget(const FuncCallExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::Call, std::move(Fn));
}
/// Which language-level bare intrinsic (`heap`, `typeof`, `gc_alloc`, ...)
/// this call is, or BareIntrinsic::None. Set by the Resolver ONLY when no
/// declared function of the callee's name exists, so a program's own
/// `heap()` is an ordinary call and never this. Every pass after the
/// Resolver reads this tag instead of comparing the callee's name
/// (src/sema/Intrinsics.h).
inline BareIntrinsic resolvedIntrinsic(const FuncCallExprAST &N) { return ReadModel().intrinsic(N.getNodeID()); }
inline void setResolvedIntrinsic(const FuncCallExprAST &N, BareIntrinsic I) { WriteModel().setIntrinsic(N.getNodeID(), I); }
/// The function type of a callee that is neither a name nor `Left::Right`
/// (`pick()("x")`, `ops[0](1)`): TypeChecker::visitFuncCall() sets it when
/// the call checks, and Codegen calls through the callee's value with it.
/// Null for every other call.
inline TurfTypePtr indirectCalleeType(const FuncCallExprAST &N) { return ReadModel().indirectCalleeType(N.getNodeID()); }
inline void setIndirectCalleeType(const FuncCallExprAST &N, TurfTypePtr Ty) {
  WriteModel().setIndirectCalleeType(N.getNodeID(), std::move(Ty));
}
/// TYPE-002 (docs/development/changes/TYPE-002.md, S11b): the concrete
/// type-parameter-name -> concrete-type map TypeChecker::visitFuncCall()
/// builds via collectGenericSubstitution() to resolve this call's return
/// type (TypeCheckerCall.cpp). Empty for the overwhelming majority of
/// calls, which aren't generic at all -- an empty map is not itself an
/// instantiation request.
inline const GenericSubstitutionMap &genericSubstitution(const FuncCallExprAST &N) {
  return ReadModel().substitution(N.getNodeID());
}
inline void setGenericSubstitution(const FuncCallExprAST &N, GenericSubstitutionMap Subst) {
  WriteModel().substitutionFor(N.getNodeID()) = std::move(Subst);
}
/// TYPE-002 (S13b): for a `StructName::default()`/`StructName::new(...)`
/// construction call (ScopeAccessKind::DefaultConstruct/ConstructorCall),
/// the CONCRETE instantiation type (`Box<Big>`, not the bare `Box` the
/// call's own type is -- U-5, docs/development/changes/TYPE-002.md: a
/// construction call cannot carry its own type argument, only the type
/// written or expected where it goes, or (LG-3) its own arguments). Null
/// for every other call. Read by FuncCallExprAST::codegen()'s
/// DefaultConstruct/ConstructorCall branch (CodegenFunc.cpp) so the alloca
/// it builds uses the per-instantiation TurfStructType
/// (drainStructRequests(), S13a) instead of the shared base struct.
inline TurfTypePtr constructedType(const FuncCallExprAST &N) { return ReadModel().constructedType(N.getNodeID()); }
/// LG-3: constructedType() came from the call's own arguments
/// (TypeChecker::inferConstructedType()), not from a written or expected
/// type, so a parameter it is passed to may still widen it (`Box::new(6)`
/// for a `Box<double>`): noteConstructed() replaces it then.
inline bool constructedTypeInferred(const FuncCallExprAST &N) {
  return ReadModel().constructedTypeInferred(N.getNodeID());
}
inline void setConstructedType(const FuncCallExprAST &N, TurfTypePtr Ty, bool Inferred = false) {
  WriteModel().setConstructedType(N.getNodeID(), std::move(Ty), Inferred);
}
/// `typeof(x)`: the TypeChecker's type for `x`, which Codegen names. Null
/// when the type is still open (a generic body); Codegen then reads the
/// operand's type from the model.
inline TurfTypePtr typeOfOperand(const FuncCallExprAST &N) { return ReadModel().typeOfOperand(N.getNodeID()); }
inline void setTypeOfOperand(const FuncCallExprAST &N, TurfTypePtr Ty) {
  WriteModel().setTypeOfOperand(N.getNodeID(), std::move(Ty));
}
inline const ResolverFunctionSymbol *getResolvedCallTarget(const FuncCallExprAST &N) {
  return resolvedCallTarget(N).get();
}
inline bool isIntrinsic(const FuncCallExprAST &N, BareIntrinsic I) { return resolvedIntrinsic(N) == I; }

// ── ScopeAccessExprAST ──────────────────────────────────────────────────────
// What the Resolver (visitScopeAccess / visitFuncCall for the call
// form) decided this node refers to, in the SemanticModel (F-S3).
// Unresolved until then, and in a clone until it is resolved. A tool
// reads it through the facade (AnalysisResult::scopeKindOf()).
inline ScopeAccessKind resolvedKind(const ScopeAccessExprAST &N) { return ReadModel().scopeKind(N.getNodeID()); }
/// The TypeIdentity the `Left` of `[Q::]Left::Right` names, when the
/// Resolver resolved it to a type (Resolver::resolveScopeLeftType(),
/// F-S3b); a clone with none of its own answers its original's. Null
/// otherwise -- the node's getLeftName() is the spelling, never rewritten.
inline const std::string *leftTypeIdentity(const ScopeAccessExprAST &N) {
  if (const auto *Id = ReadModel().leftIdentity(N.getNodeID()))
    return Id;
  return N.getClonedFrom() ? ReadModel().leftIdentity(N.getClonedFrom()) : nullptr;
}
inline void setLeftTypeIdentity(const ScopeAccessExprAST &N, std::string Id) {
  WriteModel().setLeftIdentity(N.getNodeID(), std::move(Id));
}
/// `Left` as the passes after the Resolver read it: its TypeIdentity when
/// it names a type, else as written (a module, an enum the Resolver reads
/// otherwise, nothing yet).
inline const std::string &leftName(const ScopeAccessExprAST &N) {
  const auto *Id = leftTypeIdentity(N);
  return Id ? *Id : N.getLeftName();
}
inline void setResolvedKind(const ScopeAccessExprAST &N, ScopeAccessKind K) { WriteModel().setScopeKind(N.getNodeID(), K); }
/// Set by the Resolver on a bare `ErrorType::Variant` that is a direct
/// operand of `==`/`!=` or the head of a pattern, where only the variant's
/// IDENTITY is read. Only there may it name a variant that has payload
/// fields: anywhere else a bare reference is a value, and a variant with
/// fields has no value without its payload (LEC-004, FREEZE.md §6.18).
inline bool isTagOperand(const ScopeAccessExprAST &N) {
  return ReadModel().fact(N.getNodeID(), SemanticModel::Fact::TagOperand);
}
inline void setTagOperand(const ScopeAccessExprAST &N, bool On) {
  WriteModel().setFact(N.getNodeID(), SemanticModel::Fact::TagOperand, On);
}
/// The constant a `module::CONST` value reference reads, when
/// resolvedKind() == ModuleConstantRef -- see
/// VariableExprAST::resolvedConstant()'s doc comment for the storage-
/// lifetime reasoning, identical here.
inline const ResolverConstantSymbol *resolvedConstant(const ScopeAccessExprAST &N) {
  return ReadModel().constant(N.getNodeID());
}
inline void setResolvedConstant(const ScopeAccessExprAST &N, const ResolverConstantSymbol *C) {
  WriteModel().setConstant(N.getNodeID(), C);
}

// ── ArrayAccessExprAST ──────────────────────────────────────────────────────
/// LANG-001: `operator[]` (read) candidates -- gathered by
/// Resolver::visitArrayAccess() whenever the base ISN'T already a real
/// array/pointer/string (those keep their builtin indexing; a struct base
/// is the only case an `operator[]` overload can apply to). The
/// TypeChecker's choice is indexGetTarget(). In the SemanticModel, by node
/// id (F-S3), like BinaryExprAST's operator overloads.
inline const FunctionSymbolList &indexGetCandidates(const ArrayAccessExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::IndexGet);
}
inline FunctionSymbolList &mutIndexGetCandidates(const ArrayAccessExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::IndexGet);
}
inline const std::shared_ptr<ResolverFunctionSymbol> &indexGetTarget(const ArrayAccessExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::IndexGet);
}
inline void setIndexGetTarget(const ArrayAccessExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::IndexGet, std::move(Fn));
}
/// `operator[]=` (write) candidates -- gathered alongside the read
/// candidates above (the Resolver can't yet know whether THIS particular
/// access will end up as an assignment target; that's decided later, in
/// TypeChecker::visitAssignment(), by exact-matching (BaseType, IndexType,
/// RHSType) against these). Never consulted by an ordinary read.
inline const FunctionSymbolList &indexSetCandidates(const ArrayAccessExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::IndexSet);
}
inline FunctionSymbolList &mutIndexSetCandidates(const ArrayAccessExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::IndexSet);
}
inline const std::shared_ptr<ResolverFunctionSymbol> &indexSetTarget(const ArrayAccessExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::IndexSet);
}
inline void setIndexSetTarget(const ArrayAccessExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::IndexSet, std::move(Fn));
}

// ── MethodCallExprAST ───────────────────────────────────────────────────────
inline bool lowers(const MethodCallExprAST &N, MethodCallLowering L) { return ReadModel().lowering(N.getNodeID(), L); }
inline void setLowers(const MethodCallExprAST &N, MethodCallLowering L, bool On) {
  WriteModel().setLowering(N.getNodeID(), L, On);
}
/// The single overload selected by TypeChecker::visitMethodCall() after
/// narrowing module-qualified candidates (e.g. io.printline), in the
/// SemanticModel (F-S3). A tool reads it through the facade
/// (AnalysisResult::functionOf()).
inline const std::shared_ptr<ResolverFunctionSymbol> &resolvedCallTarget(const MethodCallExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::Call);
}
inline void setResolvedCallTarget(const MethodCallExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::Call, std::move(Fn));
}
/// True when the TypeChecker resolved this call via UFCS (a free function
/// taking the receiver as its first argument, per
/// STRING_UFCS_OPERATOR_CHAR_RFC.md §5) rather than a bound struct method.
/// Codegen passes the receiver by value, like an ordinary argument, instead
/// of the self pointer every bound method takes.
inline bool resolvedViaUFCS(const MethodCallExprAST &N) { return lowers(N, MethodCallLowering::ViaUFCS); }
inline void setResolvedViaUFCS(const MethodCallExprAST &N, bool On) { setLowers(N, MethodCallLowering::ViaUFCS, On); }
/// True when the UFCS callee takes a struct and the receiver is a pointer
/// to it (`self.f()` inside a method): Codegen loads the receiver and
/// passes the value (TypeChecker::tryUFCSOnReceiver()).
inline bool ufcsLoadsReceiver(const MethodCallExprAST &N) { return lowers(N, MethodCallLowering::UFCSLoadsReceiver); }
inline void setUFCSLoadsReceiver(const MethodCallExprAST &N, bool On) {
  setLowers(N, MethodCallLowering::UFCSLoadsReceiver, On);
}
/// True once the TypeChecker confirms this is a `.transition(State)` call
/// on a `TurfMachineType`-typed receiver (src/sema/Types.h). A machine
/// transition lowers to a plain store or a runtime-guarded switch, never an
/// ordinary call.
inline bool isMachineTransition(const MethodCallExprAST &N) { return lowers(N, MethodCallLowering::MachineTransition); }
inline void setMachineTransition(const MethodCallExprAST &N, bool On) {
  setLowers(N, MethodCallLowering::MachineTransition, On);
}
/// True only when isMachineTransition() AND TypeChecker::visitCompare()
/// statically narrowed the receiver to one state for the compare arm this
/// call sits in, and the declared edge exists (MachineNarrowStack_):
/// Codegen emits a plain store with no runtime guard.
inline bool transitionCompileTimeProven(const MethodCallExprAST &N) {
  return lowers(N, MethodCallLowering::TransitionCompileTimeProven);
}
inline void setTransitionCompileTimeProven(const MethodCallExprAST &N, bool On) {
  setLowers(N, MethodCallLowering::TransitionCompileTimeProven, On);
}
/// TYPE-002 (docs/development/changes/TYPE-002.md, S11b): mirrors
/// FuncCallExprAST::genericSubstitution(), but built from the RECEIVER's
/// own GenericType (e.g. `l: List<int>` => T=int) by
/// TypeChecker::visitMethodCall, not by unifying arguments against declared
/// parameter types. Empty for a non-generic method call or a call on a
/// non-generic struct.
inline const GenericSubstitutionMap &genericSubstitution(const MethodCallExprAST &N) {
  return ReadModel().substitution(N.getNodeID());
}
inline void setGenericSubstitution(const MethodCallExprAST &N, GenericSubstitutionMap Subst) {
  WriteModel().substitutionFor(N.getNodeID()) = std::move(Subst);
}
inline const ResolverFunctionSymbol *getResolvedCallTarget(const MethodCallExprAST &N) {
  return resolvedCallTarget(N).get();
}

// ── BinaryExprAST ───────────────────────────────────────────────────────────
/// The single overload TypeChecker::visitBinary() selected from
/// operatorCandidates() by EXACT operand-type match (no numeric
/// coercion -- see STRING_UFCS_OPERATOR_CHAR_RFC.md §4.2). Null means "no
/// operator overload applies" -- Codegen falls through to the builtin
/// arithmetic/comparison switch, exactly as it always has.
/// clone() returns a fresh node, so this is null in cloned trees — same
/// clone-semantics contract as ResolvedCallTarget.
inline const FunctionSymbolList &operatorCandidates(const BinaryExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::Operator);
}
inline FunctionSymbolList &mutOperatorCandidates(const BinaryExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::Operator);
}
inline const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget(const BinaryExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::Operator);
}
inline void setOperatorTarget(const BinaryExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::Operator, std::move(Fn));
}
/// LANG-001: unary `operator!` candidates -- ONLY ever populated when
/// IsDesugaredNot is true (i.e. this node is really a user-written `!x`,
/// not a literal `x != true`). Kept SEPARATE from
/// operatorCandidates()/operatorTarget() above (which, for
/// this same node, hold the BINARY `operator!=` candidates matching
/// TOK_NEQ) rather than reusing them, because the two are genuinely
/// different operators (unary `!` vs. binary `!=`) that happen to share
/// one synthesized AST node for the `!x` shape -- see
/// docs/development/changes/LANG-001.md for why `!x` is handled this way
/// instead of becoming a real UnaryExprAST('!', ...) at parse time (in
/// short: ParseUnary() has no type information yet, so it can't decide
/// at parse time whether a given `!x` will end up wanting `operator!` or
/// the builtin `x != true` comparison -- keeping the existing desugared
/// shape and layering unary resolution ONTO it, checked first, preserves
/// the builtin path's exact existing runtime semantics with zero risk of
/// silently changing what `!5`/`!someBool` compute).
inline const FunctionSymbolList &notOperatorCandidates(const BinaryExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::NotOperator);
}
inline FunctionSymbolList &mutNotOperatorCandidates(const BinaryExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::NotOperator);
}
inline const std::shared_ptr<ResolverFunctionSymbol> &notOperatorTarget(const BinaryExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::NotOperator);
}
inline void setNotOperatorTarget(const BinaryExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::NotOperator, std::move(Fn));
}

// ── CompoundAssignmentExprAST ───────────────────────────────────────────────
/// The single overload selected by exact match against (LHSType,
/// RHSType). Not copied by clone().
inline const FunctionSymbolList &operatorCandidates(const CompoundAssignmentExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::Operator);
}
inline FunctionSymbolList &mutOperatorCandidates(const CompoundAssignmentExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::Operator);
}
inline const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget(const CompoundAssignmentExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::Operator);
}
inline void setOperatorTarget(const CompoundAssignmentExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::Operator, std::move(Fn));
}

// ── PostfixExprAST ──────────────────────────────────────────────────────────
/// The single overload selected by exact match. Not copied by clone().
inline const FunctionSymbolList &operatorCandidates(const PostfixExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::Operator);
}
inline FunctionSymbolList &mutOperatorCandidates(const PostfixExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::Operator);
}
inline const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget(const PostfixExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::Operator);
}
inline void setOperatorTarget(const PostfixExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::Operator, std::move(Fn));
}

// ── VariableExprAST ─────────────────────────────────────────────────────────
/// The variable a successful lookupVariable() found.
inline const std::shared_ptr<VariableSymbol> &resolvedSymbol(const VariableExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Name);
}
inline void setResolvedSymbol(const VariableExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Name, std::move(Sym));
}
/// Populated by the Resolver instead of ResolvedSymbol when this bare name
/// refers to an `export immut` constant (self-reference in the declaring
/// file, or an on-demand-imported bare name) rather than a real scoped
/// variable -- exported constants have no alloca/storage (see
/// ResolverConstantSymbol's doc comment), so Codegen checks this field
/// FIRST and emits the literal value directly, never falling through to
/// the ordinary ResolvedSymbol/NamedValues lookup chain. Points into a
/// long-lived unordered_map owned by the Resolver's symbol table (never
/// erased during a compile), so the raw pointer stays valid throughout.
inline const ResolverConstantSymbol *resolvedConstant(const VariableExprAST &N) {
  return ReadModel().constant(N.getNodeID());
}
inline void setResolvedConstant(const VariableExprAST &N, const ResolverConstantSymbol *C) {
  WriteModel().setConstant(N.getNodeID(), C);
}
/// Populated by the Resolver instead of ResolvedSymbol/ResolvedConstant when
/// this bare name refers to a real top-level `fn` used as a first-class
/// function VALUE (e.g. `double_it` in `mutable f: fn(int): int =
/// double_it;` or `apply(double_it, 5)`) rather than a local variable or
/// constant. Only set here in visitVariable() -- a bare name in CALL
/// position (the direct callee of a FuncCallExprAST) never reaches
/// visitVariable() at all, and is resolved via the ordinary
/// callCandidates()/ResolvedCallTarget path on FuncCallExprAST instead
/// (see Resolver::visitFuncCall's VarCallee branch). A distinct field from
/// ResolvedSymbol because a function value has no alloca/storage of its
/// own to look up -- Codegen returns the llvm::Function* directly.
inline const std::shared_ptr<ResolverFunctionSymbol> &resolvedFunctionRef(const VariableExprAST &N) {
  return ReadModel().function(N.getNodeID());
}
inline void setResolvedFunctionRef(const VariableExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setFunction(N.getNodeID(), std::move(Fn));
}
/// The module this node names when it is the base of a module-qualified
/// method call (e.g. `io` in `io.printline(...)`). Empty for ordinary
/// variables.
inline const std::string &resolvedModuleName(const VariableExprAST &N) { return ReadModel().moduleName(N.getNodeID()); }
inline void setResolvedModuleName(const VariableExprAST &N, std::string Name) {
  WriteModel().setModuleName(N.getNodeID(), std::move(Name));
}
/// This name is a struct's (the base of `Point.origin()`-style static use).
inline bool isStructName(const VariableExprAST &N) {
  return ReadModel().fact(N.getNodeID(), SemanticModel::Fact::StructName);
}
inline void setStructName(const VariableExprAST &N, bool On) {
  WriteModel().setFact(N.getNodeID(), SemanticModel::Fact::StructName, On);
}
inline const VariableSymbol *getResolvedSymbol(const VariableExprAST &N) { return resolvedSymbol(N).get(); }

// ── UnaryExprAST ────────────────────────────────────────────────────────────
/// The single overload TypeChecker::visitUnary() selected from
/// operatorCandidates() by EXACT operand-type match (F-OP-1 -- no
/// numeric coercion). Null means "no operator overload applies" --
/// Codegen falls through to the builtin unary switch, exactly as it
/// always has. Not copied by clone() -- same contract as
/// BinaryExprAST::operatorTarget().
inline const FunctionSymbolList &operatorCandidates(const UnaryExprAST &N) {
  return ReadModel().candidates(N.getNodeID(), OverloadSite::Operator);
}
inline FunctionSymbolList &mutOperatorCandidates(const UnaryExprAST &N) {
  return WriteModel().candidatesFor(N.getNodeID(), OverloadSite::Operator);
}
inline const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget(const UnaryExprAST &N) {
  return ReadModel().target(N.getNodeID(), OverloadSite::Operator);
}
inline void setOperatorTarget(const UnaryExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setTarget(N.getNodeID(), OverloadSite::Operator, std::move(Fn));
}

// ── BindingPatternExprAST ───────────────────────────────────────────────────
/// Set by the Resolver (the arm's shared symbol for this name). The
/// symbol's Type is a placeholder until TypeChecker::visitCompare() writes
/// the matched field's real type into it -- the same "placeholder now,
/// refine later" contract ForEachExprAST's loop variable uses. In the
/// SemanticModel (F-S3).
inline const std::shared_ptr<VariableSymbol> &resolvedVar(const BindingPatternExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Name);
}
inline void setResolvedVar(const BindingPatternExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Name, std::move(Sym));
}

// ── Types written at a node (F-S3b, issue #375) ─────────────────────────────
// The AST holds type syntax (TypeRepr, F-S3b stage 2); what the Resolver
// resolved a written type to is recorded here, in the slot of the node it is
// written at. A reader that wants the meaning asks these; one that wants the
// spelling (a formatter, ASTDiff, a "written here" span) reads the node.
namespace TypeSlot {
constexpr size_t Own = 0;  ///< the node's one written type (`x: T`, `to T`, `sizeof(T)`, ...)
constexpr size_t Left = 1; ///< ScopeAccessExprAST: the `List<int>` of `List<int>::default()`
/// The I-th of a list: a call's `::<A, B>` type arguments, an extern's parameters.
constexpr size_t listed(size_t I) { return 2 + I; }
} // namespace TypeSlot

/// What @p Written, the type written in @p Slot of @p N, resolved to; when
/// nothing was recorded (a node the Resolver never reached, DX-8), the type
/// the syntax builds unresolved (lowerSyntax()).
///
/// A clone (CloneExprAST()) with nothing of its own recorded answers what its
/// original resolved to: the clone copies the original's types as written, and
/// what they mean in the original's module is what they mean in the clone. A
/// monomorphized clone is resolved in its template's module with bare
/// spellings taken as the call site's (Resolver::resolveMonomorphizedClone()),
/// so a spelling the template wrote must reach it already resolved -- what
/// sharing the template's rewritten type objects used to give it before
/// F-S3b. The Monomorphizer records a clone's own substituted types under
/// the clone's id, which comes first.
inline TurfTypePtr recordedWritten(const ExprAST &N, size_t Slot) {
  if (auto Resolved = ReadModel().resolvedWritten(N.getNodeID(), Slot))
    return Resolved;
  if (N.getClonedFrom())
    if (auto Original = ReadModel().resolvedWritten(N.getClonedFrom(), Slot))
      return Original;
  return nullptr;
}
inline TurfTypePtr resolvedWritten(const ExprAST &N, size_t Slot, const TypeReprPtr &Written) {
  if (auto Recorded = recordedWritten(N, Slot))
    return Recorded;
  return lowerSyntax(Written);
}
inline void setResolvedWritten(const ExprAST &N, size_t Slot, TurfTypePtr Ty) {
  WriteModel().setResolvedWritten(N.getNodeID(), Slot, std::move(Ty));
}
/// A list of written types (`::<A, B>`), each resolved.
inline std::vector<TurfTypePtr> resolvedWrittenList(const ExprAST &N,
                                                    const std::vector<TypeReprPtr> &Written) {
  std::vector<TurfTypePtr> Out;
  Out.reserve(Written.size());
  for (size_t I = 0; I < Written.size(); ++I)
    Out.push_back(resolvedWritten(N, TypeSlot::listed(I), Written[I]));
  return Out;
}
inline TurfTypePtr destType(const CastExprAST &N) {
  return resolvedWritten(N, TypeSlot::Own, N.getDestTypePtr());
}
inline TurfTypePtr typeArg(const SizeOfExprAST &N) {
  return resolvedWritten(N, TypeSlot::Own, N.getTypeArg());
}
inline TurfTypePtr elementType(const ArrayDeclExprAST &N) {
  return resolvedWritten(N, TypeSlot::Own, N.getElementTypePtr());
}
inline TurfTypePtr patternType(const StructPatternExprAST &N) {
  return resolvedWritten(N, TypeSlot::Own, N.getTypeSpelling());
}
inline TurfTypePtr leftType(const ScopeAccessExprAST &N) {
  return resolvedWritten(N, TypeSlot::Left, N.LeftType);
}
inline TurfTypePtr externReturnType(const ExternFuncDeclExprAST &N) {
  return resolvedWritten(N, TypeSlot::Own, N.getReturnType());
}
inline TurfTypePtr externParamType(const ExternFuncDeclExprAST &N, size_t I) {
  return resolvedWritten(N, TypeSlot::listed(I), N.getParams()[I].second);
}
/// The parameters, each with its type as resolved.
inline std::vector<std::pair<std::string, TurfTypePtr>> externParams(const ExternFuncDeclExprAST &N) {
  std::vector<std::pair<std::string, TurfTypePtr>> Out;
  for (size_t I = 0; I < N.getParams().size(); ++I)
    Out.emplace_back(N.getParams()[I].first, externParamType(N, I));
  return Out;
}

// ── VarDeclExprAST ──────────────────────────────────────────────────────────
/// The declared type: what the TypeChecker decided for it (a `guess` as its
/// initializer's type, a struct name as the registered struct), else what the
/// Resolver resolved the written type to, else the written type.
inline TurfTypePtr declaredTypePtr(const VarDeclExprAST &N) {
  if (auto Decided = ReadModel().declaredType(N.getNodeID()))
    return Decided;
  return resolvedWritten(N, TypeSlot::Own, N.getWrittenTypePtr());
}
/// Records what the TypeChecker decided the declared type is.
inline void setResolvedType(const VarDeclExprAST &N, TurfTypePtr T) {
  WriteModel().setDeclaredType(N.getNodeID(), std::move(T));
}
/// The variable the Resolver declared for this node, in the SemanticModel
/// (F-S3); a clone has none until it is resolved.
inline const std::shared_ptr<VariableSymbol> &resolvedSymbol(const VarDeclExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Name);
}
inline void setResolvedSymbol(const VarDeclExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Name, std::move(Sym));
}
/// declaredTypePtr(), as a raw pointer.
inline const TurfType *declaredType(const VarDeclExprAST &N) { return declaredTypePtr(N).get(); }
inline const VariableSymbol *getResolvedSymbol(const VarDeclExprAST &N) { return resolvedSymbol(N).get(); }

// ── FuncDefExprAST ──────────────────────────────────────────────────────────
/// In the order the body first names them; the environment's field order.
/// In the SemanticModel (F-S3): the Resolver records them, the TypeChecker
/// types them, and the Monomorphizer gives a clone its template's,
/// substituted.
inline const std::vector<LambdaCapture> &captures(const FuncDefExprAST &N) { return ReadModel().captures(N.getNodeID()); }
inline std::vector<LambdaCapture> &mutCaptures(const FuncDefExprAST &N) { return WriteModel().capturesFor(N.getNodeID()); }
/// LG-5: the variables a lambda's parameters declare, in order.
inline std::vector<std::shared_ptr<VariableSymbol>> &lambdaParams(const FuncDefExprAST &N) {
  return WriteModel().lambdaParamsFor(N.getNodeID());
}
/// The name the function is registered, looked up and mangled under: a
/// method's with its receiver's TypeIdentity (`m::Pt.twice` for `fn
/// Pt.twice()` on an imported `m::Pt`, which Pass 1b records, F-S3b), else
/// the declaration's own getName() -- as written, or as the Monomorphizer
/// named an instantiation.
inline const std::string &functionName(const FuncDefExprAST &N) {
  if (const auto *Recorded = ReadModel().functionName(N.getNodeID()))
    return *Recorded;
  return N.getName();
}
inline void setFunctionName(const FuncDefExprAST &N, std::string Name) {
  WriteModel().setFunctionName(N.getNodeID(), std::move(Name));
}
/// The name a message shows: an instantiation's template's (`Box.get`, not
/// `Box.get_gen1_int`), else functionName().
inline const std::string &sourceName(const FuncDefExprAST &N) {
  return N.hasSourceName() ? N.getSourceName() : functionName(N);
}
inline TurfTypePtr returnTypePtr(const FuncDefExprAST &N) {
  auto Resolved = ReadModel().declaredType(N.getNodeID());
  return Resolved ? Resolved : lowerSyntax(N.getWrittenReturnTypePtr());
}
/// The parameters, their types resolved when the Resolver recorded that in
/// the SemanticModel (a generic function's `T` as its open parameter,
/// F-S3), else as the syntax builds them unresolved (lowerSyntax()).
inline std::vector<ParamDecl> params(const FuncDefExprAST &N) {
  if (const auto *Resolved = ReadModel().params(N.getNodeID()))
    return *Resolved;
  std::vector<ParamDecl> Out;
  Out.reserve(N.getWrittenParams().size());
  for (const auto &P : N.getWrittenParams())
    Out.push_back({lowerSyntax(P.Type), P.Name, P.Loc, P.TypeLoc});
  return Out;
}
/// Records the parameters and return type with their types resolved.
inline void setResolvedSignature(const FuncDefExprAST &N, std::vector<ParamDecl> P, TurfTypePtr Ret) {
  WriteModel().setParams(N.getNodeID(), std::move(P));
  WriteModel().setDeclaredType(N.getNodeID(), std::move(Ret));
}
/// The function symbol the Resolver registered for this declaration, in
/// the SemanticModel (F-S3); a clone has none until it is resolved.
inline const std::shared_ptr<ResolverFunctionSymbol> &resolvedDef(const FuncDefExprAST &N) {
  return ReadModel().function(N.getNodeID());
}
inline void setResolvedDef(const FuncDefExprAST &N, std::shared_ptr<ResolverFunctionSymbol> Fn) {
  WriteModel().setFunction(N.getNodeID(), std::move(Fn));
}
/// The return type: what the written one resolved to when the Resolver
/// recorded that in the SemanticModel (a generic function's `T` as its
/// open parameter, F-S3), else the written one.
inline const TurfType *returnType(const FuncDefExprAST &N) { return returnTypePtr(N).get(); }
inline const ResolverFunctionSymbol *getResolvedDef(const FuncDefExprAST &N) { return resolvedDef(N).get(); }
/// The errors the function lists (F-15b), or null when its `!T` is open. The
/// Resolver records them; the Monomorphizer gives a clone its template's.
inline ErrorSetPtr errorSet(const FuncDefExprAST &N) { return ReadModel().errorSet(N.getNodeID()); }
inline void setErrorSet(const FuncDefExprAST &N, ErrorSetPtr Set) {
  WriteModel().setErrorSet(N.getNodeID(), std::move(Set));
}

// ── RecoverExprAST ──────────────────────────────────────────────────────────
/// The `err` of `recover as err run { ... }`; null for the other forms.
inline const std::shared_ptr<VariableSymbol> &resolvedSymbol(const RecoverExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Name);
}
inline void setResolvedSymbol(const RecoverExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Name, std::move(Sym));
}

// ── ArrayDeclExprAST ────────────────────────────────────────────────────────
/// The variable the Resolver declared for this node, in the SemanticModel
/// (F-S3); a clone has none until it is resolved.
inline const std::shared_ptr<VariableSymbol> &resolvedSymbol(const ArrayDeclExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Name);
}
inline void setResolvedSymbol(const ArrayDeclExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Name, std::move(Sym));
}
inline const VariableSymbol *getResolvedSymbol(const ArrayDeclExprAST &N) { return resolvedSymbol(N).get(); }

// ── ForExprAST ──────────────────────────────────────────────────────────────
/// The induction variable the Resolver declared, in the SemanticModel
/// (F-S3); a clone has none until it is resolved.
inline const std::shared_ptr<VariableSymbol> &resolvedLoopVar(const ForExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Name);
}
inline void setResolvedLoopVar(const ForExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Name, std::move(Sym));
}
inline const VariableSymbol *getResolvedLoopVar(const ForExprAST &N) { return resolvedLoopVar(N).get(); }

// ── ForEachExprAST ──────────────────────────────────────────────────────────
/// The loop variable(s) the Resolver declared, in the SemanticModel
/// (F-S3); a clone has none until it is resolved.
inline const std::shared_ptr<VariableSymbol> &resolvedValueVar(const ForEachExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Name);
}
inline void setResolvedValueVar(const ForEachExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Name, std::move(Sym));
}
inline const std::shared_ptr<VariableSymbol> &resolvedIndexVar(const ForEachExprAST &N) {
  return ReadModel().symbol(N.getNodeID(), SymbolSlot::Index);
}
inline void setResolvedIndexVar(const ForEachExprAST &N, std::shared_ptr<VariableSymbol> Sym) {
  WriteModel().setSymbol(N.getNodeID(), SymbolSlot::Index, std::move(Sym));
}
inline const VariableSymbol *getResolvedValueVar(const ForEachExprAST &N) { return resolvedValueVar(N).get(); }
inline const VariableSymbol *getResolvedIndexVar(const ForEachExprAST &N) { return resolvedIndexVar(N).get(); }

} // namespace sem

#endif
