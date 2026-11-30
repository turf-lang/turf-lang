#ifndef SEMANTIC_MODEL_H
#define SEMANTIC_MODEL_H

// What resolution and type checking decided about a compilation's AST, kept
// beside the tree instead of on it (F-S3, decision D-30,
// docs/development/changes/F-S3.md). The AST holds what the parser built.
//
// Keyed by ExprAST::getNodeID(), never by pointer: ids are unique in a process
// and never reused, so the pre-pass and main-pass trees, a monomorphized clone
// (a new tree with new ids), a nested analysis and a freed tree never share an
// entry. A node with no entry was not decided -- the phase never reached it, or
// stopped at an error there -- and a reader handles that instead of guessing.
//
// Owned by a compilation like its SymbolTable (F-S2) and AnalysisFacts
// (F-S4a): the driver's compile and each query-facade analysis own one and
// make it current with a SemanticModelScope.

#include "sema/Intrinsics.h"
#include "sema/Types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct ParamDecl; // frontend/ASTDecl.h

struct ResolverConstantSymbol;
struct ResolverFunctionSymbol;
struct VariableSymbol;

// What a `Left::Right` scope-access expression (ScopeAccessExprAST) turns
// out to mean, decided by the Resolver (the parser stays fully agnostic).
// Unresolved is a node the Resolver has not decided -- no entry in the model;
// a clone starts there.
enum class ScopeAccessKind {
    Unresolved,
    EnumVariant,      // Color::Red
    ModuleFunctionRef, // io::printline (as a call target)
    ModuleTypeRef,     // list::List<int> (in type position)
    StaticMethodRef,   // StructName::method(...) (as a call target, no instance)
    ModuleConstantRef, // math::PI -- a qualified reference to an `export immut` constant
    ConstructorCall,   // StructName::new(...) (as a call target)
    DefaultConstruct,  // StructName::default() (as a call target)
    // ErrorType::Variant -- a bare, non-callable reference to a user-
    // declared `error` type's variant
    // (docs/architecture/errors_and_recover.md), e.g. the
    // `MathError::DivisionByZero` in `err == MathError::DivisionByZero` or
    // `return MathError::DivisionByZero;`. Semantically identical to
    // EnumVariant (bare name, no payload, rejected if called) -- kept as a
    // separate kind rather than reusing EnumVariant only because error types
    // lower differently in Codegen (a tag string, not an integer ordinal) and
    // participate in `!T`/`recover`/AnyErrorType comparisons that plain enums
    // don't.
    ErrorVariantRef,
    // `ErrorType::Variant(args)` -- the construction of an error value, as a
    // call target. A variant with N >= 1 declared payload fields takes those N
    // arguments, or N + 1 where the extra trailing `string` is the message
    // (LEC-004, FREEZE.md §6.18); a variant with no fields takes exactly one
    // argument, its message (STD-002, ARCHITECTURE_OVERHAUL.md
    // §8/§15.6(c)). Any other count is rejected by Resolver::visitFuncCall()'s
    // isErrorTypeName() branch (ResolverCall.cpp). Reuses `Left::Right(args)`'s
    // existing generic call parsing (§2.3/§2.5 of errors_and_recover.md) with
    // zero new grammar, exactly like ConstructorCall/DefaultConstruct above.
    // (Named ErrorVariantConstructWithMessage until LEC-004 gave variants
    // fields of their own.)
    ErrorVariantConstruct,
};

/// One local a lambda captures (FuncDefExprAST::captures()).
struct LambdaCapture {
  std::string Name;
  TurfTypePtr Type;
  /// The captured local was declared `immut`: a write through it (into
  /// what a captured reference or collection refers to) is refused as it
  /// is outside the lambda.
  bool OuterImmutable = false;
  /// The enclosing function's symbol for the name, and the lambda's own.
  /// A monomorphized clone gets the template's captures without them, and
  /// the Resolver makes the clone's own Inner.
  std::shared_ptr<VariableSymbol> Outer;
  std::shared_ptr<VariableSymbol> Inner;
};

/// Which of a node's names a symbol entry is: a for-each loop binds two.
enum class SymbolSlot : uint8_t {
  Name,  ///< the node's one name (a use, a declaration, a loop or pattern variable)
  Index, ///< ForEachExprAST: the index variable of `for (i, v) in xs`
};

/// Which overload set of a node a candidates/target entry is: a node can have
/// more than one (an `a[i]` has a read and a write `operator[]`; the `x != true`
/// a `!x` parses to has `operator!=` and `operator!`).
enum class OverloadSite : uint8_t {
  Call,        ///< FuncCallExprAST: the functions the callee's name matches
  Operator,    ///< Binary/Unary/CompoundAssignment/Postfix: `operator<sym>`
  NotOperator, ///< BinaryExprAST's desugared `!x`: unary `operator!`
  IndexGet,    ///< ArrayAccessExprAST read: `operator[]`
  IndexSet,    ///< ArrayAccessExprAST write: `operator[]=`
};

using FunctionSymbolList = std::vector<std::shared_ptr<ResolverFunctionSymbol>>;
using GenericSubstitutionMap = std::unordered_map<std::string, TurfTypePtr>;

/// How Codegen lowers a method call, decided by TypeChecker::visitMethodCall().
enum class MethodCallLowering : uint8_t {
  ViaUFCS = 1,                     ///< a free function taking the receiver first
  UFCSLoadsReceiver = 2,           ///< ... whose struct receiver is behind a pointer
  MachineTransition = 4,           ///< `.transition(State)` on a machine value
  TransitionCompileTimeProven = 8, ///< ... whose edge a `compare` arm proved
};

class SemanticModel {
public:
  SemanticModel();
  ~SemanticModel(); // out of line: ParamDecl is complete only in the .cpp
  SemanticModel(const SemanticModel &) = delete;
  SemanticModel &operator=(const SemanticModel &) = delete;

  // The type the TypeChecker inferred for an expression, or null when it has
  // none (not checked, or the check failed). A node checked twice keeps the
  // last answer.
  TurfTypePtr typeOf(uint64_t NodeId) const {
    auto It = ExprTypes_.find(NodeId);
    return It != ExprTypes_.end() ? It->second : nullptr;
  }
  bool hasType(uint64_t NodeId) const { return ExprTypes_.count(NodeId) > 0; }
  void setType(uint64_t NodeId, TurfTypePtr Ty) { ExprTypes_[NodeId] = std::move(Ty); }

  // ── Calls ───────────────────────────────────────────────────────────────
  // The overloads the Resolver found for a site (empty when it found none or
  // never reached the node), and the one the TypeChecker chose (null: none
  // applies, so a builtin operator; or not chosen yet).
  const FunctionSymbolList &candidates(uint64_t NodeId, OverloadSite S) const;
  FunctionSymbolList &candidatesFor(uint64_t NodeId, OverloadSite S) {
    return Candidates_[key(NodeId, S)];
  }
  const std::shared_ptr<ResolverFunctionSymbol> &target(uint64_t NodeId,
                                                        OverloadSite S) const;
  void setTarget(uint64_t NodeId, OverloadSite S,
                 std::shared_ptr<ResolverFunctionSymbol> Fn) {
    Targets_[key(NodeId, S)] = std::move(Fn);
  }

  // Which bare intrinsic a call is (the Resolver), BareIntrinsic::None for
  // every other call.
  BareIntrinsic intrinsic(uint64_t NodeId) const {
    auto It = Intrinsics_.find(NodeId);
    return It != Intrinsics_.end() ? It->second : BareIntrinsic::None;
  }
  void setIntrinsic(uint64_t NodeId, BareIntrinsic I) { Intrinsics_[NodeId] = I; }

  // The function type of a callee that is a value, not a name (`ops[0](1)`).
  TurfTypePtr indirectCalleeType(uint64_t NodeId) const { return find(IndirectCallees_, NodeId); }
  void setIndirectCalleeType(uint64_t NodeId, TurfTypePtr Ty) {
    IndirectCallees_[NodeId] = std::move(Ty);
  }

  // `typeof(x)`: the type of `x` that Codegen names.
  TurfTypePtr typeOfOperand(uint64_t NodeId) const { return find(TypeOfOperands_, NodeId); }
  void setTypeOfOperand(uint64_t NodeId, TurfTypePtr Ty) {
    TypeOfOperands_[NodeId] = std::move(Ty);
  }

  // A method call's lowering (MethodCallLowering bits; 0 = a bound method).
  bool lowering(uint64_t NodeId, MethodCallLowering L) const {
    auto It = Lowerings_.find(NodeId);
    return It != Lowerings_.end() && (It->second & static_cast<uint8_t>(L));
  }
  void setLowering(uint64_t NodeId, MethodCallLowering L, bool On) {
    uint8_t &Bits = Lowerings_[NodeId];
    const auto Bit = static_cast<uint8_t>(L);
    Bits = static_cast<uint8_t>(On ? (Bits | Bit) : (Bits & ~Bit));
  }

  // ── Instantiations ──────────────────────────────────────────────────────
  // The type-parameter-name -> type map of a generic call or method call
  // (the TypeChecker), read back by the Monomorphizer as a request.
  const GenericSubstitutionMap &substitution(uint64_t NodeId) const;
  GenericSubstitutionMap &substitutionFor(uint64_t NodeId) { return Substitutions_[NodeId]; }

  // The concrete type a construction call (`Box::new(4)`, `Box::default()`)
  // builds; Inferred when it came from the call's own arguments (LG-3), so a
  // typed place it reaches may still replace it.
  TurfTypePtr constructedType(uint64_t NodeId) const {
    auto It = Constructed_.find(NodeId);
    return It != Constructed_.end() ? It->second.Ty : nullptr;
  }
  bool constructedTypeInferred(uint64_t NodeId) const {
    auto It = Constructed_.find(NodeId);
    return It != Constructed_.end() && It->second.Inferred;
  }
  void setConstructedType(uint64_t NodeId, TurfTypePtr Ty, bool Inferred) {
    Constructed_[NodeId] = {std::move(Ty), Inferred};
  }

  // ── Symbols (the Resolver) ───────────────────────────────────────────────
  // The variable a name use, declaration, loop variable or pattern binding
  // is; null when it resolved to none (or was not reached).
  const std::shared_ptr<VariableSymbol> &symbol(uint64_t NodeId, SymbolSlot S) const;
  void setSymbol(uint64_t NodeId, SymbolSlot S, std::shared_ptr<VariableSymbol> Sym) {
    Symbols_[NodeId * 2 + static_cast<uint64_t>(S)] = std::move(Sym);
  }

  // The function a declaration registers (FuncDefExprAST), or a bare name
  // used as a function value names (VariableExprAST).
  const std::shared_ptr<ResolverFunctionSymbol> &function(uint64_t NodeId) const;
  void setFunction(uint64_t NodeId, std::shared_ptr<ResolverFunctionSymbol> Fn) {
    Functions_[NodeId] = std::move(Fn);
  }

  // The module constant a name or `module::NAME` reads.
  const ResolverConstantSymbol *constant(uint64_t NodeId) const {
    auto It = Constants_.find(NodeId);
    return It != Constants_.end() ? It->second : nullptr;
  }
  void setConstant(uint64_t NodeId, const ResolverConstantSymbol *C) { Constants_[NodeId] = C; }

  // What a `Left::Right` means.
  ScopeAccessKind scopeKind(uint64_t NodeId) const {
    auto It = ScopeKinds_.find(NodeId);
    return It != ScopeKinds_.end() ? It->second : ScopeAccessKind::Unresolved;
  }
  void setScopeKind(uint64_t NodeId, ScopeAccessKind K) { ScopeKinds_[NodeId] = K; }

  // The module a method call's base names (`io` in `io.printline(...)`).
  const std::string &moduleName(uint64_t NodeId) const;
  void setModuleName(uint64_t NodeId, std::string Name) { ModuleNames_[NodeId] = std::move(Name); }

  // Yes/no facts about a name.
  enum class NameFact : uint8_t {
    StructName = 1, ///< a VariableExprAST naming a struct (a static call's base)
    TagOperand = 2, ///< a bare `ErrorType::Variant` read only for its identity
  };
  bool fact(uint64_t NodeId, NameFact F) const {
    auto It = NameFacts_.find(NodeId);
    return It != NameFacts_.end() && (It->second & static_cast<uint8_t>(F));
  }
  void setFact(uint64_t NodeId, NameFact F, bool On) {
    uint8_t &Bits = NameFacts_[NodeId];
    const auto Bit = static_cast<uint8_t>(F);
    Bits = static_cast<uint8_t>(On ? (Bits | Bit) : (Bits & ~Bit));
  }

  // A lambda's captures, in the order its body first names them.
  const std::vector<LambdaCapture> &captures(uint64_t NodeId) const;
  std::vector<LambdaCapture> &capturesFor(uint64_t NodeId) { return Captures_[NodeId]; }

  // ── Written types ───────────────────────────────────────────────────────
  // What a declaration's written type resolved to, recorded instead of
  // replacing the type on the node: a variable's type (a generic body's `T`
  // as its open parameter, a `guess` as its initializer's type, a struct's
  // name as the registered struct) and a generic function's return type.
  // Null: nothing was recorded, and the written type is the answer.
  TurfTypePtr declaredType(uint64_t NodeId) const { return find(DeclaredTypes_, NodeId); }
  void setDeclaredType(uint64_t NodeId, TurfTypePtr Ty) {
    DeclaredTypes_[NodeId] = std::move(Ty);
  }
  // A generic function's parameters, their types resolved the same way; null
  // when the written ones are the answer.
  const std::vector<ParamDecl> *params(uint64_t NodeId) const;
  void setParams(uint64_t NodeId, std::vector<ParamDecl> Params);

private:
  static uint64_t key(uint64_t NodeId, OverloadSite S) {
    return NodeId * 8 + static_cast<uint64_t>(S);
  }
  static TurfTypePtr find(const std::unordered_map<uint64_t, TurfTypePtr> &M,
                          uint64_t NodeId) {
    auto It = M.find(NodeId);
    return It != M.end() ? It->second : nullptr;
  }

  struct Construction {
    TurfTypePtr Ty;
    bool Inferred = false;
  };

  std::unordered_map<uint64_t, TurfTypePtr> ExprTypes_;
  std::unordered_map<uint64_t, FunctionSymbolList> Candidates_;
  std::unordered_map<uint64_t, std::shared_ptr<ResolverFunctionSymbol>> Targets_;
  std::unordered_map<uint64_t, BareIntrinsic> Intrinsics_;
  std::unordered_map<uint64_t, TurfTypePtr> IndirectCallees_;
  std::unordered_map<uint64_t, TurfTypePtr> TypeOfOperands_;
  std::unordered_map<uint64_t, uint8_t> Lowerings_;
  std::unordered_map<uint64_t, GenericSubstitutionMap> Substitutions_;
  std::unordered_map<uint64_t, Construction> Constructed_;
  std::unordered_map<uint64_t, std::shared_ptr<VariableSymbol>> Symbols_;
  std::unordered_map<uint64_t, std::shared_ptr<ResolverFunctionSymbol>> Functions_;
  std::unordered_map<uint64_t, const ResolverConstantSymbol *> Constants_;
  std::unordered_map<uint64_t, ScopeAccessKind> ScopeKinds_;
  std::unordered_map<uint64_t, std::string> ModuleNames_;
  std::unordered_map<uint64_t, uint8_t> NameFacts_;
  std::unordered_map<uint64_t, std::vector<LambdaCapture>> Captures_;
  std::unordered_map<uint64_t, TurfTypePtr> DeclaredTypes_;
  std::unordered_map<uint64_t, std::vector<ParamDecl>> Params_;
};

// The current compilation's model, or null outside any.
SemanticModel *Model();
// The current model to read: an empty one outside any compilation, where
// nothing was decided.
const SemanticModel &ReadModel();
// The current model to record a decision in. A pass only runs inside a
// compilation, so there is always one; recording outside any is an internal
// error and aborts.
SemanticModel &WriteModel();

class SemanticModelScope {
public:
  explicit SemanticModelScope(SemanticModel *M);
  ~SemanticModelScope();
  SemanticModelScope(const SemanticModelScope &) = delete;
  SemanticModelScope &operator=(const SemanticModelScope &) = delete;

private:
  SemanticModel *Saved;
};

#endif
