/**
 * @file TypeCheckerCall.cpp
 * @brief Call & member/module access type checking: function calls (incl. UFCS/generics), method calls, field access, recover, scope access, array access.
 * @details Part of the TypeChecker pass (Issue #7), split from the original
 *          monolithic TypeChecker.cpp by category (mirrors AST.h's
 *          ASTExpr/ASTStmt/ASTDecl/ASTAccess split -- see
 *          docs/architecture/compiler_pipeline.md).
 *
 * @author a2ys
 * @copyright Copyright (c) 2026 TurfLang contributors.  Apache License.
 */

#include "sema/NullablePlace.h"
#include "sema/Decisions.h"
#include "sema/TypeChecker.h"
#include "sema/SpanLabels.h"

// AST.h is needed for the full definition of every node type.
// It drags in LLVM headers, but TypeChecker itself does not use any LLVM API.
#include "frontend/AST.h"

#include "resolve/SymbolTable.h"

#include "diagnostics/CompilerFix.h"
#include "diagnostics/Errors.h"
#include "diagnostics/SuggestionIndex.h"

#include "sema/Builtins.h"

#include "sema/TypeCheckerInternal.h"

#include "sema/Monomorphize.h" // TYPE-002 (S11b): report-only instantiation collector
#include "frontend/Parser.h"       // IsPreludeModuleName — UFCS home-module tie-break
#include "sema/TypeWalk.h" // SMP-002: shared unify()/collectParamOrder() walkers
#include "analysis/AnalysisFacts.h"

#include <algorithm>
#include <regex>
#include <cassert>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

// The field scan's fallback reads through a NamedType that is not a
// registered type (see TypeWalk::structTypeArgSubst()).
static bool isRegisteredTypeName(const std::string &Name) {
  return Symbols() && Symbols()->LookupType(Name) != nullptr;
}


// ─── Expression visitors ──────────────────────────────────────────────────────

// Exact-name-match only, no numeric coercion (int->double widening etc).
// Deliberately NOT typesCompatible() (used by ordinary `fn` overload
// resolution, which DOES permit that widening) -- RFC §4.2/§0 mandate
// exact-match-only for operator resolution specifically, to avoid a `char`
// or `int` value silently binding to an overload written for a different
// type. See STRING_UFCS_OPERATOR_CHAR_RFC.md §4.2.
bool sameTypeExact(const TurfType *A, const TurfType *B) {
  return A && B && A->getName() == B->getName();
}


/**
 * @brief LANG-001: does @p ParamTy (operator[]/operator[]='s declared SELF
 *        parameter type) match @p BaseTy (the actual base expression's
 *        type), for the purpose of `arr[i]`/`arr[i] = v`?
 *
 * Unlike every OTHER operand of every other overloadable operator, the self
 * operand of `operator[]`/`operator[]=` is allowed to match either BY VALUE
 * (sameTypeExact()) or BY REFERENCE (ParamTy == "&" + BaseTy's own name) --
 * the ordinary binary/unary operator rule (byte-for-byte exact match, no
 * implicit &) is deliberately relaxed here, ONLY for the self position, for
 * a concrete reason: `operator[]=` is USELESS as a mutation mechanism if its
 * self parameter is passed by value (writing through a copy that's
 * discarded the moment the call returns), and requiring every CALL SITE to
 * spell `(&box)[i] = v` instead of the natural `box[i] = v` would make the
 * feature unusable for its own stated purpose (closing `LIMITATIONS.md`
 * §4's `List<T>`/`Map`/`Set` `get`/`set` gap). A `.`-method's own implicit
 * `self` gets exactly this treatment for free (auto-address-of at the call
 * site, §6.6's documented exemption) -- `operator[]`/`operator[]=` aren't
 * `.`-methods (they're plain top-level `operator` declarations, see
 * ParseOperatorDecl()'s own doc comment on why), so they don't inherit that
 * mechanism automatically; this function is what extends the same
 * convenience to them specifically for the self position. The index and
 * value operands get NO such relaxation -- they still go through plain
 * sameTypeExact(), same as every other operator.
 */
bool operatorSelfOperandMatches(const TurfType *ParamTy,
                                const TurfType *BaseTy) {
  if (sameTypeExact(ParamTy, BaseTy))
    return true;
  if (ParamTy && ParamTy->isReference()) {
    const auto *RefTy = dynamic_cast<const TurfReferenceType *>(ParamTy);
    if (RefTy && sameTypeExact(RefTy->getPointee().get(), BaseTy))
      return true;
  }
  return false;
}


/**
 * @brief Like sameTypeExact(), but for arrays, mirrors typesCompatible()'s
 *        existing size-erasure rule: a declared "unsized" array parameter
 *        (`int[]`, Size == -1) matches a receiver of ANY concrete size of
 *        the same element type. Plain sameTypeExact() can't do this because
 *        ArrayType::getName() now includes the size ("int[5]" != "int[]"),
 *        which is correct for ordinary type equality but would make a
 *        UFCS-callable `fn sum(arr: int[]): int` unreachable via `arr.sum()`
 *        for every concretely-sized array variable -- i.e. always, since
 *        variables are declared with a concrete size. This is not new
 *        coercion (RFC §5.4's receiver rule is about rejecting numeric
 *        promotion, e.g. int-to-double); it's the same size-genericity
 *        array parameters already have for ordinary calls, extended to the
 *        UFCS receiver position specifically.
 */
static bool ufcsReceiverTypeMatches(const TurfType *ParamTy,
                                     const TurfType *ActualTy) {
  if (ParamTy && ActualTy && ParamTy->isArray() && ActualTy->isArray()) {
    const auto *PArr = dynamic_cast<const ArrayType *>(ParamTy);
    const auto *AArr = dynamic_cast<const ArrayType *>(ActualTy);
    if (!sameTypeExact(PArr->getElementType(), AArr->getElementType()))
      return false;
    // A `T[]` receiver never matches a sized `T[N]` parameter -- see
    // typesCompatible()'s array rule (Types.cpp).
    return PArr->getSize() == -1 || PArr->getSize() == AArr->getSize();
  }
  return sameTypeExact(ParamTy, ActualTy);
}


/**
 * @brief LANG-004 item 2: does @p ArgTy (a `string`) coerce to @p ParamTy
 *        (a raw-pointer parameter) at an `extern fn` call site?
 *
 * `string` and `ptr`/`T*`/`void*` already share the identical LLVM
 * representation (`isPointerLike()`, CodegenCore.cpp), so this is purely a
 * missing rule in argument matching, not a representation gap. Deliberately
 * a standalone predicate, checked only where the candidate is a real
 * `extern fn` (`Cand->IsExtern`) -- NOT folded into typesCompatible()
 * (Types.cpp), which stays exact on this pair for ordinary Turf code.
 * Widening typesCompatible() itself would let `string` silently bind to any
 * raw-pointer parameter everywhere, undermining §6.2's frozen conversion
 * matrix for the sake of one FFI convenience. See
 * docs/archive/ARCHITECTURE_OVERHAUL.md §8 LANG-004, item 2 ("Must NOT
 * reinterpret").
 */
static bool isExternStringToPtrCoercion(const TurfType *ArgTy,
                                        const TurfType *ParamTy) {
  if (!ArgTy || !ParamTy || !ArgTy->isString())
    return false;
  return (ParamTy->isPointer() && !ParamTy->isReference()) ||
         ParamTy->isNamed("ptr") || ParamTy->isNamed("void*");
}


// ─── Functions & calls ────────────────────────────────────────────────────────

// SMP-002: this file used to hand-roll its own pair of recursive walkers
// here (collectGenericSubstitution()/collectGenericParamNameOrder()) --
// now replaced everywhere below by the shared TypeWalk::unify()/
// TypeWalk::collectParamOrder() (TypeWalk.h), same signatures, same
// behaviour (first-occurrence-wins binding, no structural-mismatch error --
// see TypeWalk::unify()'s own doc comment for why this is a best-effort
// binder, not a second compatibility oracle).

/// TYPE-002 (S11b): turn a Subst map into the ordered TypeArgs vector an
/// InstantiationRequest needs. The drains pair TypeArgs POSITIONALLY with the
/// template's declared type parameters (`Template->getTypeParams()`), so the
/// order is the declaration's whenever the symbol carries it: the order the
/// parameters first appear in (TypeWalk::collectParamOrder(), @p Fallback)
/// differs for `fn<A, B> f(x: B, y: A)`, and bound A to B's type. A declared
/// parameter with no Subst entry gives a null entry, which no site records
/// (isFullyConcreteType(nullptr) is false): skipping it would shift every
/// later argument onto the wrong parameter.
static std::vector<TurfTypePtr> orderedTypeArgs(
    const std::vector<std::string> &DeclaredOrder,
    const std::vector<std::string> &Fallback,
    const std::unordered_map<std::string, TurfTypePtr> &Subst) {
  const std::vector<std::string> &Order =
      DeclaredOrder.empty() ? Fallback : DeclaredOrder;
  std::vector<TurfTypePtr> Args;
  Args.reserve(Order.size());
  for (const auto &Name : Order) {
    auto It = Subst.find(Name);
    if (It != Subst.end())
      Args.push_back(It->second);
    else if (!DeclaredOrder.empty())
      Args.push_back(nullptr);
  }
  return Args;
}


/**
 * @brief Rewrite @p Ty, replacing any bare TurfGenericParamType occurrence
 *        (recursively through pointer/array/generic wrapping) with its
 *        concrete type from @p Subst, if one was recorded.
 *
 * This is what actually closes the call-site type-inference gap: without
 * it, TypeChecker::getType() for a call to `fn<T> firstElem(arr: T[]): T`
 * returned the callee's literal declared return type -- TurfGenericParamType
 * ("T") itself -- regardless of what concrete type T was instantiated to at
 * this call site, so `firstElem(intArray) == 10` failed type-checking with
 * "Cannot compare 'T' with 'int'" even though the call was perfectly valid.
 * A type parameter with no corresponding entry in Subst (never appeared in
 * any parameter position, e.g. a return-only phantom type) is left as-is.
 *
 * TYPE-002 (S12a): this is now a thin wrapper. The real logic moved to
 * Monomorphize::substituteConcreteTypes() -- it turned out to already BE
 * the "concrete-map variant" the monomorphizer needs (S11a's plan named
 * the wrong function to generalize; see the change record's *Removed
 * assumptions*). Delegating keeps every existing call site in this file
 * (and its behaviour) unchanged, verbatim.
 */
static TurfTypePtr substituteReturnType(
    const TurfTypePtr &Ty,
    const std::unordered_map<std::string, TurfTypePtr> &Subst) {
  return Monomorphize::substituteConcreteTypes(Ty, Subst);
}


void TypeChecker::visitWithExpectedType(const ExprAST *E,
                                        const TurfTypePtr &Expected) {
  if (!E)
    return;
  const ExprAST *SavedSite = ExpectedFnSite_;
  TurfTypePtr SavedType = ExpectedFnType_;
  const ExprAST *SavedCallSite = ExpectedCallSite_;
  TurfTypePtr SavedCallType = ExpectedCallType_;
  const ExprAST *SavedElemSite = ExpectedElemSite_;
  TurfTypePtr SavedElemType = ExpectedElemType_;
  ExpectedElemSite_ = nullptr;
  ExpectedElemType_ = nullptr;
  if (Expected && dynamic_cast<const ArrayLiteralExprAST *>(E))
    if (const auto *Arr = dynamic_cast<const ::ArrayType *>(Expected.get());
        Arr && Arr->getElementTypePtr() && Arr->getElementTypePtr()->isFunc()) {
      ExpectedElemSite_ = E;
      ExpectedElemType_ = Arr->getElementTypePtr();
    }
  if (Expected && Expected->isFunc() && dynamic_cast<const VariableExprAST *>(E)) {
    ExpectedFnSite_ = E;
    ExpectedFnType_ = Expected;
  } else {
    ExpectedFnSite_ = nullptr;
    ExpectedFnType_ = nullptr;
  }
  // A call under `try` or `recover` gives that expression's type, the
  // call's success type (LG-4: `mut n: int = try parse(s);`).
  const ExprAST *Call = E;
  if (const auto *T = dynamic_cast<const TryExprAST *>(Call))
    Call = T->getOperand();
  else if (const auto *R = dynamic_cast<const RecoverExprAST *>(Call))
    Call = R->getWrapped();
  if (Expected && Call && (dynamic_cast<const FuncCallExprAST *>(Call) ||
                           dynamic_cast<const MethodCallExprAST *>(Call))) {
    ExpectedCallSite_ = Call;
    ExpectedCallType_ = Expected;
  } else {
    ExpectedCallSite_ = nullptr;
    ExpectedCallType_ = nullptr;
  }
  const_cast<ExprAST *>(E)->accept(*this);
  ExpectedElemSite_ = SavedElemSite;
  ExpectedElemType_ = SavedElemType;
  ExpectedFnSite_ = SavedSite;
  ExpectedFnType_ = SavedType;
  ExpectedCallSite_ = SavedCallSite;
  ExpectedCallType_ = SavedCallType;
}

void TypeChecker::typeGenericFunctionValue(VariableExprAST &Node) {
  const ResolverFunctionSymbol &Ref = *sem::resolvedFunctionRef(Node);
  const std::string &Name = Node.getName();
  std::string Generic = "fn<";
  for (size_t I = 0; I < Ref.TypeParams.size(); ++I)
    Generic += (I ? ", " : "") + Ref.TypeParams[I];
  Generic += ">(";
  for (size_t I = 0; I < Ref.Params.size(); ++I)
    Generic += (I ? ", " : "") + Ref.Params[I].Type->getName();
  Generic += "): " + (Ref.ReturnType ? Ref.ReturnType->getName() : std::string("void"));

  const FuncType *Want =
      (ExpectedFnSite_ == &Node && ExpectedFnType_ && ExpectedFnType_->isFunc())
          ? static_cast<const FuncType *>(ExpectedFnType_.get())
          : nullptr;

  // LG-2: `immut g = identity::<int>;` -- the written type arguments are the
  // source the bare name lacks. With an expected type too, the two must agree.
  std::shared_ptr<FuncType> FromWritten;
  // The written type arguments, which also bind a type parameter the
  // signature never mentions (a lambda's in a generic function, Parser.h
  // TypeParamsInScope): unifying with Want below could not.
  TypeWalk::SubstMap Written;
  if (!Node.TypeArgs.empty()) {
    if (Node.TypeArgs.size() != Ref.TypeParams.size() || !Ref.SizeParams.empty()) {
      const size_t Want = Ref.TypeParams.size();
      reportError(Node.getLoc(), ErrCode::WrongTypeArgumentCount,
                  "`" + Name + "` is " + Generic + ", which takes " +
                      std::to_string(Want) + " type argument" + (Want == 1 ? "" : "s") +
                      ", and " + std::to_string(Node.TypeArgs.size()) + " " +
                      (Node.TypeArgs.size() == 1 ? "is" : "are") + " written." +
                      (Ref.SizeParams.empty()
                           ? std::string()
                           : " A size parameter is not written; it comes from a "
                             "function type the value is stored into."),
                  {},
                  Ref.SizeParams.empty()
                      ? "Write one type for each of its type parameters, in order."
                      : "Store it where a function type is declared, e.g. `immut f: "
                        "fn(...): ... = " + Name + ";`.",
                  "");
      setType(&Node, nullptr);
      return;
    }
    const auto Args = sem::resolvedWrittenList(Node, Node.TypeArgs);
    for (size_t I = 0; I < Ref.TypeParams.size(); ++I)
      Written.emplace(Ref.TypeParams[I], Args[I]);
    std::vector<TurfTypePtr> Params;
    for (const auto &P : Ref.Params)
      Params.push_back(substituteReturnType(P.Type, Written));
    FromWritten = TypeTable::function(
        Ref.ReturnType ? substituteReturnType(Ref.ReturnType, Written) : nullptr,
        std::move(Params));
    if (Want && !FromWritten->isEquivalent(Want)) {
      reportError(Node.getLoc(), ErrCode::TypeMismatch,
                  "With these type arguments, `" + Node.getName() + "` is `" +
                      FromWritten->getName() + "`, and this place needs `" +
                      Want->getName() + "`.",
                  {},
                  "Make the type arguments match `" + Want->getName() +
                      "`, or remove them and let it supply them.",
                  "");
      setType(&Node, nullptr);
      return;
    }
    Want = FromWritten.get();
  }

  if (!Want) {
    reportError(Node.getLoc(), ErrCode::NotAValue,
                "`" + Name + "` is generic (" + Generic + "), and nothing here "
                "gives the function type its type arguments come from.",
                {},
                "Write its type arguments, e.g. `immut f = " + Name +
                    "::<int>;`, or store it where a function type is declared, "
                    "e.g. `immut f: fn(int): int = " + Name + ";`.");
    setType(&Node, nullptr);
    return;
  }

  TypeWalk::SubstMap Subst = Written;
  bool Fits = Want->getParamTypes().size() == Ref.Params.size();
  if (Fits) {
    for (size_t I = 0; I < Ref.Params.size(); ++I)
      TypeWalk::unify(Ref.Params[I].Type, Want->getParamTypes()[I], Subst);
    if (Ref.ReturnType && Want->getReturnType())
      TypeWalk::unify(Ref.ReturnType, Want->getReturnType(), Subst);
    for (const auto &TP : Ref.TypeParams)
      if (!Subst.count(TP))
        Fits = false;
  }
  TurfTypePtr Got;
  if (Fits) {
    std::vector<TurfTypePtr> Params;
    for (const auto &P : Ref.Params)
      Params.push_back(substituteReturnType(P.Type, Subst));
    Got = TypeTable::function(
        Ref.ReturnType ? substituteReturnType(Ref.ReturnType, Subst) : nullptr,
        std::move(Params));
    Fits = Got->isEquivalent(Want);
  }
  if (!Fits) {
    reportError(Node.getLoc(), ErrCode::TypeMismatch,
                "`" + Name + "` is " + Generic + ", and no choice of " +
                    (Ref.TypeParams.size() == 1 ? "`" + Ref.TypeParams[0] + "`"
                                                : std::string("its type arguments")) +
                    " makes it `" + Want->getName() + "`.",
                {},
                "Check `" + Want->getName() + "` against the parameters and the "
                    "return type of `" + Name + "`.",
                "");
    setType(&Node, nullptr);
    return;
  }
  setType(&Node, Got);

  if (!MonoCollector_)
    return;
  std::vector<std::string> Order;
  for (const auto &P : Ref.Params)
    TypeWalk::collectParamOrder(P.Type, Order);
  if (Ref.ReturnType)
    TypeWalk::collectParamOrder(Ref.ReturnType, Order);
  std::vector<TurfTypePtr> TypeArgs = orderedTypeArgs(Ref.TypeParams, Order, Subst);
  for (const auto &A : TypeArgs)
    if (!isFullyConcreteType(A.get()))
      return; // inside a generic template: its own clone records the real one
  MonoCollector_->record({Monomorphize::InstantiationKind::FreeFunction,
                          Ref.BaseName, Ref.SourceModule, std::move(TypeArgs),
                          Node.getLoc(), Ref.Decl},
                         &Node);
}

void noteConstructedType(const ExprAST *E, const TurfTypePtr &Expected) {
  if (!Expected || !dynamic_cast<const GenericType *>(Expected.get()) ||
      !isFullyConcreteType(Expected.get()))
    return;
  auto *FC = dynamic_cast<FuncCallExprAST *>(const_cast<ExprAST *>(E));
  if (!FC)
    return;
  auto *SC = dynamic_cast<const ScopeAccessExprAST *>(FC->getCallee());
  if (SC && (sem::resolvedKind(*SC) == ScopeAccessKind::DefaultConstruct ||
             sem::resolvedKind(*SC) == ScopeAccessKind::ConstructorCall))
    sem::setConstructedType(*FC, Expected, sem::constructedTypeInferred(*FC));
}

// noteConstructedType() for every argument, against its parameter's type
// with the receiver's own type arguments substituted (`List<Box<int>>.push`'s
// `item: T` is `Box<int>`). Without it `bs.push(Box::default())` built the
// bare template `Box` and died in Codegen with "struct method call argument
// type mismatch".
void TypeChecker::noteConstructedArgs(
    const std::vector<std::unique_ptr<ExprAST>> &Args,
    const std::vector<FunctionParam> &Params, size_t ParamOffset,
    const std::unordered_map<std::string, TurfTypePtr> *Subst) {
  for (size_t i = 0; i < Args.size() && i + ParamOffset < Params.size(); ++i) {
    TurfTypePtr ParamTy = Params[i + ParamOffset].Type;
    if (Subst && !Subst->empty())
      ParamTy = substituteReturnType(ParamTy, *Subst);
    noteConstructed(Args[i].get(), ParamTy);
  }
}

namespace {
// A type as the reader writes it: module qualifiers off (`List<Point>`, not
// `list::List<geo::Point>`). The Fix that writes it in is re-checked, so a
// name this spells wrongly gives no fix, never a wrong one.
std::string spelledType(const TurfType *T) {
  static const std::regex Qualifier("\\b[A-Za-z_][A-Za-z0-9_]*::");
  return T ? std::regex_replace(T->getName(), Qualifier, "") : "?";
}
} // namespace


// The struct @p T names: a TurfStructType itself, or the registered struct a
// NamedType or GenericType stands for (TypeCheckerInternal.h).
const TurfStructType *defaultStructOf(const TurfType *T) {
  if (auto *ST = dynamic_cast<const TurfStructType *>(T))
    return ST;
  if (!Symbols())
    return nullptr;
  TurfTypePtr Registered;
  if (const auto *NT = dynamic_cast<const NamedType *>(T))
    Registered = Symbols()->LookupType(NT->getName());
  else if (const auto *GT = dynamic_cast<const GenericType *>(T))
    Registered = Symbols()->LookupType(
        Monomorphize::instantiatedDeclName(GT->getBaseName(), GT->getTypeArgs()));
  return dynamic_cast<const TurfStructType *>(Registered.get());
}

namespace {
// E147 (F-S4a: raised by the TypeChecker, so `--check` sees it): the walk
// emitDefaultValueRec() (CodegenCore.cpp) makes to build `S::default()`,
// without building anything. Every `&` field gets a fresh default value, so
// a struct that reaches itself through `&` fields has none. Returns the
// struct whose default was asked for and the one reached again, or nulls.

// InProgress holds the structs reached through `&` (and the outer one);
// ValueChain the structs entered by value since the last `&`, so a struct
// that holds itself by value (an error of its own) is not walked forever.
std::pair<const TurfStructType *, const TurfStructType *>
defaultReferenceCycle(const TurfType *T, std::vector<const TurfStructType *> &InProgress,
                      std::vector<const TurfStructType *> &ValueChain) {
  using Cycle = std::pair<const TurfStructType *, const TurfStructType *>;
  auto Walk = [&](const TurfStructType *ST) -> Cycle {
    for (const auto &Field : ST->getFields())
      if (auto Found = defaultReferenceCycle(Field.Type.get(), InProgress, ValueChain); Found.first)
        return Found;
    return {};
  };
  if (auto *RT = dynamic_cast<const TurfReferenceType *>(T)) {
    const TurfType *Pointee = RT->getPointee().get();
    const TurfStructType *PST = defaultStructOf(Pointee);
    if (!PST)
      return defaultReferenceCycle(Pointee, InProgress, ValueChain);
    if (std::find(InProgress.begin(), InProgress.end(), PST) != InProgress.end())
      return {InProgress.front(), PST};
    InProgress.push_back(PST);
    std::vector<const TurfStructType *> Saved = std::move(ValueChain);
    ValueChain = {PST};
    Cycle Found = Walk(PST);
    ValueChain = std::move(Saved);
    InProgress.pop_back();
    return Found;
  }
  if (auto *AT = dynamic_cast<const ::ArrayType *>(T))
    return AT->getSize() > 0 ? defaultReferenceCycle(AT->getElementType(), InProgress, ValueChain)
                             : Cycle{};
  if (const TurfStructType *ST = defaultStructOf(T)) {
    if (std::find(ValueChain.begin(), ValueChain.end(), ST) != ValueChain.end())
      return {};
    const bool Outer = InProgress.empty();
    if (Outer) InProgress.push_back(ST);
    ValueChain.push_back(ST);
    Cycle Found = Walk(ST);
    ValueChain.pop_back();
    if (Outer) InProgress.pop_back();
    return Found;
  }
  return {};
}
} // namespace

namespace {
// SL-7: the parameter names of a call's overloads, for
// CompilerFixes::arityAlternatives(); a method's `self` is left out, since
// the call never writes it among its arguments.
void addOverloadParams(const ResolverFunctionSymbol &Sym,
                       std::vector<std::vector<std::string>> &Out) {
  if (Sym.isVarArg())
    return;
  std::vector<std::string> Names;
  for (size_t I = 0; I < Sym.Params.size(); ++I)
    if (!(I == 0 && Sym.Params[I].Name == "self"))
      Names.push_back(Sym.Params[I].Name);
  Out.push_back(std::move(Names));
}
// The TypeChecker keeps no scopes of its own (the Resolver annotated every
// name), so a missing argument is tried under every parameter's name, and the
// re-check rejects one that names no variable.
bool anyName(const std::string &) { return true; }
} // namespace

void TypeChecker::noteIntToDouble(const ExprAST *E, const TurfType *To) {
  AnalysisFacts *F = Facts();
  if (!F || !E || !To || !To->isDouble())
    return;
  const TurfTypePtr From = getType(E);
  if (From && From->isInt() && !From->isDouble())
    F->IntToDouble.insert(E->getNodeID());
}

void TypeChecker::warnTypeArgsFromContext(const FuncCallExprAST &FC) {
  const auto *SC = dynamic_cast<const ScopeAccessExprAST *>(FC.getCallee());
  const auto *GT = dynamic_cast<const GenericType *>(sem::constructedType(FC).get());
  if (!SC || SC->LeftType || !GT || GT->getTypeArgs().empty())
    return;
  // LG-3: arguments that bind every type parameter take nothing from the
  // context, whatever the context says.
  if (sem::resolvedKind(*SC) == ScopeAccessKind::ConstructorCall) {
    const auto *Target = sem::getResolvedCallTarget(FC);
    if (!Target)
      return;
    bool Unbound = false;
    for (const auto &TP : Target->TypeParams)
      Unbound |= !sem::genericSubstitution(FC).count(TP);
    if (!Unbound)
      return;
  }
  std::string Args = "<";
  for (size_t I = 0; I < GT->getTypeArgs().size(); ++I)
    Args += (I ? ", " : "") + spelledType(GT->getTypeArgs()[I].get());
  Args += ">";
  const SourceLocation &At = SC->getLeftLoc();
  const std::string *Line = FixItSourceLine(At);
  const std::string Tail = "::" + SC->getRightName();
  if (!Line || At.Col < 1)
    return;
  const size_t Start = At.Col - 1;
  const size_t Sep = Line->find(Tail, Start);
  if (Sep == std::string::npos)
    return;
  const std::string Name = Line->substr(Start, Sep - Start);
  const std::string Parens =
      sem::resolvedKind(*SC) == ScopeAccessKind::DefaultConstruct ? "()" : "(...)";
  TypeArgsFromContextWarning W(At, Name + Tail + Parens, Args, Name + Args + Tail + Parens);
  W.withFixIt(At.Line, static_cast<int>(Sep) + 1, static_cast<int>(Sep) + 1, Args)
      .withFixDescription("write '" + Name + Args + "'")
      .emit();
}

void TypeChecker::noteConstructed(const ExprAST *E, const TurfTypePtr &Expected) {
  noteIntToDouble(E, Expected.get());
  // LG-3: a type taken from the arguments gives way to the place's, which
  // is checked against the arguments below.
  if (auto *Inferred = dynamic_cast<FuncCallExprAST *>(const_cast<ExprAST *>(E));
      Inferred && sem::constructedTypeInferred(*Inferred) &&
      inferredConstructionFits(Inferred, Expected.get()) && isFullyConcreteType(Expected.get())) {
    sem::setConstructedType(*Inferred, sem::constructedType(*Inferred), /*Inferred=*/false);
    setType(Inferred, Expected);
  }
  noteConstructedType(E, Expected);
  const auto *FC = dynamic_cast<const FuncCallExprAST *>(E);
  if (!FC || !sem::constructedType(*FC))
    return;
  warnTypeArgsFromContext(*FC);
  const auto *Target = sem::getResolvedCallTarget(*FC);
  const auto *GT = dynamic_cast<const GenericType *>(sem::constructedType(*FC).get());
  if (!Target || !GT || Target->TypeParams.size() != GT->getTypeArgs().size())
    return;
  std::unordered_map<std::string, TurfTypePtr> Subst;
  for (size_t i = 0; i < Target->TypeParams.size(); ++i)
    Subst.emplace(Target->TypeParams[i], GT->getTypeArgs()[i]);
  const auto &Args = FC->getArgs();
  const size_t Offset =
      Target->Params.size() == Args.size() + 1 ? 1 : 0;
  // The call was instantiated from its argument types while it was visited,
  // before the type being built was known. Where the arguments only differ
  // from the declared type by an implicit widening (an int for a double T,
  // an untyped literal for an int32 T), the call is re-pointed at the
  // declared type's instantiation, whose parameters convert the arguments
  // as any call's do. Anything else is an error.
  bool Widened = false;
  for (size_t i = 0; i < Args.size() && i + Offset < Target->Params.size(); ++i) {
    TurfTypePtr ParamTy = substituteReturnType(Target->Params[i + Offset].Type, Subst);
    TurfTypePtr ArgTy = getType(Args[i].get());
    if (!ParamTy || !ArgTy || sameTypeExact(ArgTy.get(), ParamTy.get()))
      continue;
    const std::string From = ArgTy->getName(), To = ParamTy->getName();
    if ((From == "int32" && (To == "int" || To == "double")) ||
        (From == "int" && To == "double") ||
        untypedLiteralAcquiresInt32(Args[i].get(), ParamTy.get())) {
      Widened = true;
      continue;
    }
    reportError(FC->getLoc(), ErrCode::ArgumentType,
                "Argument " + std::to_string(i + 1) + " is " + SpanLabels::aTypeNamed(From) +
                    ", and building " + SpanLabels::aType(GT) + " needs " +
                    SpanLabels::aTypeNamed(To) + " there.",
                {},
                "Pass a `" + To + "` (e.g. `x to " + To + "`), or build the type "
                    "the argument has: the type arguments come from the type "
                    "being built.");
    return;
  }
  // A type parameter no argument mentions (`fn<T> Box.new(k: int)`) is
  // bound only here, by the type being built: the visit recorded no request
  // for it, and without one the call named a function nothing emitted
  // (turf-fuzz #28).
  bool Unbound = false;
  for (const auto &TP : Target->TypeParams)
    Unbound |= !sem::genericSubstitution(*FC).count(TP);
  if ((!Widened && !Unbound) || !MonoCollector_ || !isFullyConcreteType(GT))
    return;
  std::vector<std::string> Order;
  for (size_t i = Offset; i < Target->Params.size(); ++i)
    TypeWalk::collectParamOrder(Target->Params[i].Type, Order);
  std::vector<TurfTypePtr> TypeArgs = orderedTypeArgs(Target->TypeParams, Order, Subst);
  for (const auto &A : TypeArgs)
    if (!isFullyConcreteType(A.get()))
      return;
  auto *Site = const_cast<FuncCallExprAST *>(FC);
  MonoCollector_->forgetSite(Site);
  MonoCollector_->record({Monomorphize::InstantiationKind::FreeFunction,
                          Target->BaseName, Target->SourceModule,
                          std::move(TypeArgs), FC->getLoc(), Target->Decl},
                         Site);
}


/**
 * @brief LEC-006: does operator candidate @p C accept @p Operands, and if so
 *        what does the call return?
 *
 * A concrete candidate is the long-standing rule, unchanged: every operand
 * `sameTypeExact()` its parameter (F-OP-1 -- no widening, ever).
 *
 * A generic candidate (`operator<T> [](l: List<T>, i: int): T`) is matched
 * in two steps, and the order is the point. First `TypeWalk::unify()` binds
 * the type parameters from the operands; unify is a best-effort binder that
 * silently skips a structural mismatch, so on its own it would accept
 * `operator<T> ==(a: Pair<T>, b: Pair<T>)` for `Pair<int> == Pair<string>`
 * (T binds to int, the second operand's mismatch is ignored). Second, the
 * parameters are SUBSTITUTED with that binding and each is compared to its
 * operand with the same `sameTypeExact()` a concrete candidate gets, which
 * is what rejects it. So generics add inference to operator resolution and
 * nothing else: no operand is ever widened to make a generic candidate fit.
 *
 * @p RelaxSelf applies `operatorSelfOperandMatches()` to operand 0 (the
 * `operator[]`/`operator[]=` self position, which may be declared `&T`); for
 * a generic candidate that also means unifying the pointee of a `&List<T>`
 * parameter, or the binding would be skipped as a shape mismatch.
 *
 * On a generic match the call is recorded as a FreeFunction instantiation
 * request keyed by @p C's synthesized name (`operator[]`), with @p Site as
 * the node to point at the clone once it exists -- the monomorphizer treats
 * an operator exactly like `fn<T>`. TypeArgs follow the declaration's own
 * `<T, U>` order, which is the order the drain pairs them with. Recorded only
 * when fully concrete: inside a generic template's own body an operand can
 * still be an open `T`, and instantiating `operator[]<T>` for that would be
 * the bogus non-concrete request visitFuncCall() also guards against.
 */
bool TypeChecker::matchOperatorOverload(
    const std::shared_ptr<ResolverFunctionSymbol> &C,
    const std::vector<TurfTypePtr> &Operands, bool RelaxSelf, ExprAST *Site,
    SourceLocation Loc, TurfTypePtr &ResultTy) {
  if (!C || C->arity() != static_cast<int>(Operands.size()))
    return false;
  for (const auto &Op : Operands)
    if (!Op)
      return false;

  const bool IsGeneric = !C->TypeParams.empty();
  std::unordered_map<std::string, TurfTypePtr> Subst;
  if (IsGeneric) {
    for (size_t i = 0; i < Operands.size(); ++i) {
      TurfTypePtr Pattern = C->Params[i].Type;
      if (i == 0 && RelaxSelf && Pattern && Pattern->isReference() &&
          !Operands[0]->isReference()) {
        if (const auto *Ref = dynamic_cast<const TurfReferenceType *>(Pattern.get()))
          Pattern = Ref->getPointee();
      }
      TypeWalk::unify(Pattern, Operands[i], Subst);
    }
    for (const auto &TP : C->TypeParams)
      if (!Subst.count(TP))
        return false;
  }

  for (size_t i = 0; i < Operands.size(); ++i) {
    TurfTypePtr ParamTy =
        IsGeneric ? substituteReturnType(C->Params[i].Type, Subst) : C->Params[i].Type;
    const bool Ok = (i == 0 && RelaxSelf)
                        ? operatorSelfOperandMatches(ParamTy.get(), Operands[0].get())
                        : sameTypeExact(ParamTy.get(), Operands[i].get());
    if (!Ok)
      return false;
  }

  ResultTy = IsGeneric ? substituteReturnType(C->ReturnType, Subst) : C->ReturnType;

  if (IsGeneric && MonoCollector_ && Site) {
    std::vector<TurfTypePtr> TypeArgs;
    bool AllConcrete = true;
    for (const auto &TP : C->TypeParams) {
      TypeArgs.push_back(Subst[TP]);
      if (!isFullyConcreteType(Subst[TP].get()))
        AllConcrete = false;
    }
    if (AllConcrete)
      MonoCollector_->record({Monomorphize::InstantiationKind::FreeFunction,
                              C->BaseName, C->SourceModule, std::move(TypeArgs),
                              Loc, C->Decl},
                             Site);
  }
  return true;
}


namespace {
// Whether passing an @p A to a parameter of type @p P is an exact match when
// overloads are ranked. A `Slice<T>` is a `T[]` as it stands.
bool ranksExact(const TurfType *P, const TurfType *A) {
  const auto *PA = dynamic_cast<const ArrayType *>(P);
  const auto *AA = dynamic_cast<const ArrayType *>(A);
  if (PA && AA && PA->isBorrowedView() && AA->isStoredView())
    return PA->getElementType()->getName() == AA->getElementType()->getName();
  return P->getName() == A->getName();
}

/// The hint for "no overload matches" when an argument is a reference to the
/// value a candidate's parameter takes (`&P` passed for a `P`): name the
/// explicit copy. Parameters are matched from the end, so a method's leading
/// `self` does not shift them. "" when no argument is such a reference.
template <typename CandPtr>
std::string copyOutArgHint(const std::vector<CandPtr> &Cands,
                           const std::vector<TurfTypePtr> &ArgTypes) {
  for (const auto &C : Cands) {
    if (!C || C->Params.size() < ArgTypes.size())
      continue;
    const size_t Off = C->Params.size() - ArgTypes.size();
    for (size_t I = 0; I < ArgTypes.size(); ++I) {
      const TurfType *Param = C->Params[I + Off].Type.get();
      if (ArgTypes[I] && TypeChecker::isCopyOut(ArgTypes[I].get(), Param))
        return "Copy argument " + std::to_string(I + 1) + " out with `to`: it is a `" +
               ArgTypes[I]->getName() + "`, which refers to the `" + Param->getName() +
               "` the parameter takes, and `x to " + Param->getName() +
               "` passes an independent copy.";
      const auto *PA = dynamic_cast<const ArrayType *>(Param);
      const auto *AA = dynamic_cast<const ArrayType *>(ArgTypes[I].get());
      if (PA && AA && PA->isStoredView() && !AA->isStoredView() &&
          PA->getElementType()->isEquivalent(AA->getElementType()))
        return "Copy argument " + std::to_string(I + 1) + " with `.copy()`, which gives " +
               SpanLabels::aType(Param) +
               ": a `Slice` may outlive the call, and the array may not.";
      const auto *EU = dynamic_cast<const TurfErrorUnionType *>(ArgTypes[I].get());
      if (EU && Param && !Param->isErrorUnion() && EU->getSuccessType() &&
          typesCompatible(EU->getSuccessType(), Param))
        return "Argument " + std::to_string(I + 1) + " can fail, and " +
               SpanLabels::aType(ArgTypes[I].get()) + " is not " + SpanLabels::aType(Param) +
               ": unwrap it first with `try` (`try ...`, in a function that returns `!`) "
               "or `recover` (`... recover produce <value>`).";
    }
  }
  return "";
}
} // namespace

// LG-2: the type arguments written on a call's callee (`identity::<int>`,
// `module::f::<int>`), as the Resolver resolved them (F-S3b); empty when none
// are written.
static std::vector<TurfTypePtr> writtenTypeArgs(const ExprAST *Callee) {
  if (const auto *V = dynamic_cast<const VariableExprAST *>(Callee))
    return sem::resolvedWrittenList(*V, V->TypeArgs);
  if (const auto *S = dynamic_cast<const ScopeAccessExprAST *>(Callee))
    return sem::resolvedWrittenList(*S, S->TypeArgs);
  return {};
}

// LG-2: the parameters `::<...>` writes -- `Fn`'s type parameters without
// its size parameters, which an array argument or the target supplies.
static std::vector<std::string> writableTypeParams(const ResolverFunctionSymbol &Fn) {
  std::vector<std::string> Out;
  for (const auto &P : Fn.TypeParams)
    if (std::find(Fn.SizeParams.begin(), Fn.SizeParams.end(), P) == Fn.SizeParams.end())
      Out.push_back(P);
  return Out;
}

// LG-2: those parameters bound to the written type arguments, in declaration
// order. The caller has checked the counts agree.
static TypeWalk::SubstMap writtenSubst(const ResolverFunctionSymbol &Fn,
                                       const std::vector<TurfTypePtr> &Written) {
  TypeWalk::SubstMap Subst;
  const auto Params = writableTypeParams(Fn);
  for (size_t I = 0; I < Params.size() && I < Written.size(); ++I)
    Subst.emplace(Params[I], Written[I]);
  return Subst;
}

// The result type of a call, matched against @p Expected: `!T` against an
// `int` place binds `T = int`, since that is the success type a `try` or a
// `recover` around the call stores (TDP-2-010, decision 5).
static void unifyExpectedResult(const TurfTypePtr &Ret, const TurfTypePtr &Expected,
                                TypeWalk::SubstMap &Subst) {
  if (const auto *EU = dynamic_cast<const TurfErrorUnionType *>(Ret.get());
      EU && Expected && !Expected->isErrorUnion())
    TypeWalk::unify(EU->getSuccessTypePtr(), Expected, Subst);
  else
    TypeWalk::unify(Ret, Expected, Subst);
}

std::vector<std::string> TypeChecker::scopeStructParams(const ResolverFunctionSymbol &Fn,
                                                        const ScopeAccessExprAST *Scope) const {
  if (!Scope || !Symbols())
    return {};
  const auto T = Symbols()->LookupType(sem::leftName(*Scope));
  const auto *ST = dynamic_cast<const TurfStructType *>(T.get());
  if (!ST)
    return {};
  // Written type arguments (`Box<int>::make()`) are checked after the call
  // (E148 unless it builds), and a constructor's come from the type being
  // built: none is bound here.
  if (Scope->LeftType || sem::resolvedKind(*Scope) == ScopeAccessKind::ConstructorCall)
    return ST->getTypeParams();
  // A static method binds a struct parameter its return type mentions
  // (`static fn<T> Box.empty(): Box<T>`); one it never uses stays unbound.
  std::vector<std::string> FromReturn;
  TypeWalk::collectParamOrder(Fn.ReturnType, FromReturn);
  std::vector<std::string> Skip;
  for (const auto &P : ST->getTypeParams())
    if (std::find(FromReturn.begin(), FromReturn.end(), P) == FromReturn.end())
      Skip.push_back(P);
  return Skip;
}

bool TypeChecker::bindFromExpectedResult(const ResolverFunctionSymbol &Fn,
                                         const std::vector<std::string> &StructParams,
                                         const TurfTypePtr &Expected,
                                         const std::string &CalleeName,
                                         SourceLocation Loc, TypeWalk::SubstMap &Subst,
                                         const std::string &CallText, bool CanWrite) {
  auto isOpen = [&](const std::string &P) {
    return !Subst.count(P) &&
           std::find(StructParams.begin(), StructParams.end(), P) == StructParams.end();
  };
  bool Unbound = false;
  for (const auto &P : Fn.TypeParams)
    Unbound |= isOpen(P);
  if (!Unbound)
    return true;
  if (Expected)
    unifyExpectedResult(Fn.ReturnType, Expected, Subst);
  for (const auto &SP : Fn.SizeParams) {
    if (!isOpen(SP))
      continue;
    reportError(Loc, ErrCode::NothingToInfer,
                "I cannot tell the size `" + SP + "` of the array `" + CalleeName +
                    "` returns: no argument has it" +
                    (Expected ? ", and `" + Expected->getName() +
                                    "` is not an array of a fixed size."
                              : ", and nothing says what type the result is."),
                {},
                "Store the result where its type is written, e.g. `mut a: int[8] = " +
                    CalleeName + "(...);`.",
                "");
    return false;
  }
  for (const auto &TP : Fn.TypeParams) {
    if (!isOpen(TP))
      continue;
    const std::string Ret = Fn.ReturnType ? Fn.ReturnType->getName() : TP;
    reportError(Loc, ErrCode::NothingToInfer,
                "I cannot tell which type `" + TP + "` of `" + CalleeName +
                    "` stands for: no argument has it" +
                    (Expected ? ", and `" + spelledType(Expected.get()) +
                                    "`, the type the result goes into, does not say."
                              : ", and nothing says what type the result is."),
                {},
                (CanWrite ? "Write it, `" + CallText + "::<int>(...)`, or store "
                            "the result where its type is written, e.g. `mut x: "
                          : std::string("Store the result where its type is "
                                        "written, e.g. `mut x: ")) +
                    std::regex_replace(spelledType(substituteReturnType(Fn.ReturnType, Subst).get()),
                                       std::regex("\\b" + TP + "\\b"), "int") +
                    " = " + CallText + "(...);`.",
                "");
    return false;
  }
  return true;
}

void TypeChecker::visitFuncCall(FuncCallExprAST &Node) {
  // Read before the visit: the arguments' own visits set and restore these.
  const bool HasExpected = ExpectedCallSite_ == &Node && ExpectedCallType_ &&
                           !ExpectedCallType_->isGuess();
  visitFuncCallImpl(Node);
  rejectUnsettledLambdas(Node.getArgs());
  applyWrittenConstructedType(Node);
  if (!HasExpected)
    inferConstructedType(Node);
  // E200 (F-1 phase 2, FREEZE F-FN-3): C calls a function pointer with no
  // place for an environment, so a lambda written at a call to an `extern
  // fn` must capture nothing. A value from a variable is checked when the
  // call runs (FnValueToCPointer()).
  const ResolverFunctionSymbol *Target = sem::getResolvedCallTarget(Node);
  if (!Target || !Target->IsExtern)
    return;
  const auto Params = Target->paramTypes();
  for (size_t I = 0; I < Node.getArgs().size() && I < Params.size(); ++I) {
    const auto *Lambda = dynamic_cast<const VariableExprAST *>(Node.getArgs()[I].get());
    if (!Lambda || Lambda->CaptureReads.empty() || !Params[I] || !Params[I]->isFunc())
      continue;
#ifndef TYPECHECKER_NO_ERRORS
    std::string Captured;
    for (size_t C = 0; C < Lambda->CaptureReads.size(); ++C)
      Captured += (C ? "`, `" : "") + Lambda->CaptureReads[C]->getName();
    CapturingLambdaToCError(SpanLabels::spanOf(Lambda, Node.getLoc()), Target->BaseName, Captured)
        .raise();
#endif
  }
}

void TypeChecker::applyWrittenConstructedType(FuncCallExprAST &Node) {
  const auto *SC = dynamic_cast<const ScopeAccessExprAST *>(Node.getCallee());
  if (!SC || !SC->LeftType || !getType(&Node))
    return;
  const TurfTypePtr Left = sem::leftType(*SC);
  if (sem::resolvedKind(*SC) != ScopeAccessKind::DefaultConstruct &&
      sem::resolvedKind(*SC) != ScopeAccessKind::ConstructorCall) {
    reportError(SC->getLeftLoc(), ErrCode::WrongTypeArgumentCount,
                "Type arguments before `::" + SC->getRightName() +
                    "` only build a generic struct, and `" +
                    Left->getName() + "::" + SC->getRightName() +
                    "` is not a `::default()` or a `::new(...)`.",
                {},
                "Remove the type arguments: `" +
                    TypeIdentity::bareName(sem::leftName(*SC)) + "::" +
                    SC->getRightName() + "`. A generic function takes its own "
                    "after `::`, e.g. `f::<int>(...)`.",
                "");
    setType(&Node, nullptr);
    return;
  }
  noteConstructed(&Node, Left);
  setType(&Node, Left);
}

// LG-3 (TDP-2-010): `Box::new(42)` with no written type arguments and no
// type it goes into takes them from its arguments, as a generic function
// call does: the call is then exactly `Box<int>::new(42)`. A type parameter
// no argument binds leaves the bare template, and a `guess` declaration of
// it is still E129 (reportNothingToInferGeneric()).
void TypeChecker::inferConstructedType(FuncCallExprAST &Node) {
  const auto *SC = dynamic_cast<const ScopeAccessExprAST *>(Node.getCallee());
  if (!SC || SC->LeftType || sem::resolvedKind(*SC) != ScopeAccessKind::ConstructorCall ||
      sem::constructedType(Node) || !getType(&Node))
    return;
  const ResolverFunctionSymbol *Target = sem::getResolvedCallTarget(Node);
  if (!Target || Target->TypeParams.empty())
    return;
  std::vector<TurfTypePtr> Args;
  for (const auto &TP : Target->TypeParams) {
    auto It = sem::genericSubstitution(Node).find(TP);
    if (It == sem::genericSubstitution(Node).end() || !It->second || It->second->isNull() ||
        !isFullyConcreteType(It->second.get()))
      return;
    Args.push_back(It->second);
  }
  auto Built = TypeTable::generic(sem::leftName(*SC), std::move(Args));
  noteConstructed(&Node, Built);
  sem::setConstructedType(Node, sem::constructedType(Node), /*Inferred=*/true);
  setType(&Node, Built);
}

bool TypeChecker::inferredConstructionFits(const ExprAST *Val, const TurfType *Dest) {
  const auto *FC = dynamic_cast<const FuncCallExprAST *>(Val);
  const auto *Want = dynamic_cast<const GenericType *>(Dest);
  const auto *Have = FC && sem::constructedTypeInferred(*FC)
                         ? dynamic_cast<const GenericType *>(sem::constructedType(*FC).get())
                         : nullptr;
  return Have && Want && Have->getBaseName() == Want->getBaseName() &&
         Have->getTypeArgs().size() == Want->getTypeArgs().size();
}

void TypeChecker::visitFuncCallImpl(FuncCallExprAST &Node) {
  // The type this call's result goes into, read before the arguments are
  // visited (each sets its own).
  // A `guess` declaration has no type to give.
  const TurfTypePtr ExpectedResult =
      ExpectedCallSite_ == &Node && ExpectedCallType_ && !ExpectedCallType_->isGuess()
          ? ExpectedCallType_
          : nullptr;

  // 1. Visit callee expression so it gets a type annotation too.
  if (Node.getCallee())
    const_cast<ExprAST *>(Node.getCallee())->accept(*this);

  // 2. Visit all argument expressions bottom-up; collect inferred types.
  // Where the parameter types are already known -- one non-generic candidate,
  // or a call through a function value -- a function-typed parameter is the
  // expected type of its argument, so a generic function can be passed.
  std::vector<TurfTypePtr> ExpectedParams;
  const std::vector<TurfTypePtr> WrittenArgs = writtenTypeArgs(Node.getCallee());
  const std::vector<TurfTypePtr> *Written = WrittenArgs.empty() ? nullptr : &WrittenArgs;
  if (sem::callCandidates(Node).size() == 1 &&
      sem::callCandidates(Node)[0]->TypeParams.empty() &&
      sem::callCandidates(Node)[0]->Params.size() == Node.getArgs().size()) {
    for (const auto &P : sem::callCandidates(Node)[0]->Params)
      ExpectedParams.push_back(P.Type);
  } else if (Written && sem::callCandidates(Node).size() == 1 &&
             writableTypeParams(*sem::callCandidates(Node)[0]).size() == Written->size() &&
             sem::callCandidates(Node)[0]->Params.size() == Node.getArgs().size()) {
    // LG-2: `apply::<int>(double_it, 3)` -- the written type arguments make
    // the parameter types known, so a generic function can be an argument.
    const auto Subst = writtenSubst(*sem::callCandidates(Node)[0], *Written);
    for (const auto &P : sem::callCandidates(Node)[0]->Params)
      ExpectedParams.push_back(substituteReturnType(P.Type, Subst));
  } else if (sem::callCandidates(Node).empty() && Node.getCallee()) {
    TurfTypePtr CalleeTy = getType(Node.getCallee());
    if (CalleeTy && CalleeTy->isFunc())
      ExpectedParams = static_cast<const FuncType *>(CalleeTy.get())->getParamTypes();
  }
  std::vector<TurfTypePtr> ArgTypes;
  for (size_t I = 0; I < Node.getArgs().size(); ++I) {
    const ExprAST *Arg = Node.getArgs()[I].get();
    // LG-5: a lambda with types left out waits for the callee the other
    // arguments choose (settleLambdaArguments()).
    if (lambdaWithOmittedTypes(Arg) && !sem::callCandidates(Node).empty()) {
      ArgTypes.push_back(nullptr);
      continue;
    }
    visitWithExpectedType(Arg, I < ExpectedParams.size() ? ExpectedParams[I] : nullptr);
    ArgTypes.push_back(getType(Arg));
  }
  const int ArgCount = static_cast<int>(Node.getArgs().size());

  // 3. Determine the callee name for diagnostics and builtin lookup. Also
  // covers a `Left::Right(...)` callee (module call, static method,
  // StructName::new/default) -- previously only VariableExprAST was
  // handled here, leaving CalleeName empty for every qualified call's own
  // diagnostics (arity/type-mismatch messages below would print `''`
  // instead of e.g. `'new'`); Resolver::visitFuncCall and
  // Codegen::FuncCallExprAST::codegen() already derive it the same way.
  std::string CalleeName;
  const auto *ScopeCallee =
      dynamic_cast<const ScopeAccessExprAST *>(Node.getCallee());
  if (const auto *VE =
          dynamic_cast<const VariableExprAST *>(Node.getCallee())) {
    CalleeName = VE->getName();
  } else if (ScopeCallee) {
    CalleeName = ScopeCallee->getRightName();
  }

  // `StructName::default()` -- compiler-synthesized, no ResolverFunctionSymbol
  // at all (Resolver::visitFuncCall never populates callCandidates() for
  // this kind), so it must be short-circuited here before the ordinary
  // builtin/candidate paths below, which would otherwise treat it as an
  // unresolved call and leave its type null. `StructName::new(...)` needs
  // NO equivalent branch here -- Resolver already synthesizes a self-
  // stripped candidate with ReturnType overridden to the struct's own type,
  // so it flows through the ordinary "User-defined / Resolver-registered
  // call path" below completely unmodified.
  if (ScopeCallee && sem::resolvedKind(*ScopeCallee) == ScopeAccessKind::DefaultConstruct) {
    // LeftName is already the struct's TypeIdentity (Resolver::
    // resolveScopeLeftType(), FDN-003) -- marked resolved so that, flowing
    // into a generic call as an inferred `T`, it is never re-read as a
    // spelling in the template's own module.
    setType(&Node, makeResolvedNamedType(sem::leftName(*ScopeCallee)));
    std::vector<const TurfStructType *> InProgress, ValueChain;
    if (TurfTypePtr T = getType(&Node))
      if (auto [Outer, Cycle] = defaultReferenceCycle(T.get(), InProgress, ValueChain); Outer)
        reportError(ScopeCallee->getLeftLoc(), ErrCode::DefaultThroughReferenceCycle,
                    "`" + TypeIdentity::bareName(Outer->getName()) +
                        "` has no default: defaulting it gives every `&` field a "
                        "new default, and `" + TypeIdentity::bareName(Cycle->getName()) +
                        "` reaches itself through `&` fields, so that never ends.",
                    {},
                    "Make one of the fields on the cycle `&?" +
                        TypeIdentity::bareName(Cycle->getName()) +
                        "` (it defaults to `null`), or build it with `::new(...)`.");
    return;
  }

  // `ErrorType::Variant(args)` -- the construction of an error value: the
  // variant's payload fields in order, then optionally a trailing `string`
  // message (STD-002's, LEC-004's FREEZE.md §6.18); a variant with no fields
  // takes just the message. Resolver::visitFuncCall() already settled the
  // COUNT; what is checked here is each argument's TYPE. Short-circuited for
  // the identical reason DefaultConstruct is just above: Resolver never
  // populates callCandidates() for this kind (ResolverCall.cpp's
  // isErrorTypeName() branch), so the ordinary candidate-matching path below
  // would treat it as unresolved. Result type is the SAME TurfUserErrorType a
  // bare `ErrorType::Variant` reference already gets (visitScopeAccess()'s
  // ErrorVariantRef branch) -- a payload and a message change what data the
  // value carries, not what kind of value it is (Codegen's
  // ErrorVariantConstruct branch, CodegenFunc.cpp).
  if (ScopeCallee &&
      (sem::resolvedKind(*ScopeCallee) == ScopeAccessKind::ErrorVariantConstruct ||
       sem::resolvedKind(*ScopeCallee) == ScopeAccessKind::PayloadEnumConstruct)) {
    const std::string Full =
        TypeIdentity::bareName(sem::leftName(*ScopeCallee)) + "::" + CalleeName;
    const ErrorVariantInfo *Info = nullptr;
    if (Symbols())
      if (auto T = Symbols()->LookupType(sem::leftName(*ScopeCallee)))
        if (const auto *ET = dynamic_cast<const TurfVariantType *>(T.get()))
          Info = ET->getVariantInfo(CalleeName);
    const size_t FieldCount = Info ? Info->Fields.size() : 0;
    const size_t NArgs = Node.getArgs().size();

    for (size_t I = 0; I < FieldCount && I < NArgs; ++I) {
      const ErrorPayloadField &Field = Info->Fields[I];
      const ExprAST *Arg = Node.getArgs()[I].get();
      // An untyped literal acquires 'int32' directly (OVH-005), as it would
      // initialising a struct field or a variable of that type.
      if (ArgTypes[I] && Field.Type &&
          !typesCompatible(ArgTypes[I].get(), Field.Type.get()) &&
          !literalAcquiresType(Arg, Field.Type.get())) {
        ErrorPayloadError(
            Node.getLoc(),
            "The field `" + Field.Name + "` of `" + Full + "` is " +
                SpanLabels::aType(Field.Type) + ", and argument " +
                std::to_string(I + 1) + " is " + SpanLabels::aType(ArgTypes[I]) + ".",
            "Pass " + SpanLabels::aType(Field.Type) + " for `" + Field.Name +
                "`, as the variant declares it.")
            .raise();
      } else if (Field.Type) {
        checkLiteralRepresentable(Arg, Field.Type.get(), Node.getLoc());
        // `E::Full(List::default())`: the field's declared `List<int>` is the
        // only place the argument's instantiation is written. Without this
        // the bare template `List` reached Codegen ("Cannot allocate unsized
        // type", an internal compiler error), as it once did for a call
        // argument and a `return` (noteConstructedArgs()).
        noteConstructed(Arg, Field.Type);
      }
    }
    if (NArgs == FieldCount + 1 && ArgTypes[FieldCount] &&
        !ArgTypes[FieldCount]->isNamed("string")) {
      ErrorPayloadError(
          Node.getLoc(),
          "The last argument of `" + Full + "(...)` is its message, a `string`, "
          "and I found " + SpanLabels::aType(ArgTypes[FieldCount]) + ".",
          FieldCount == 0
              ? "Pass a `string` as the error's message."
              : "Pass a `string` message after the " + std::to_string(FieldCount) +
                    " payload field" + (FieldCount == 1 ? "" : "s") + " of `" +
                    Full + "`, or remove the extra argument.")
          .raise();
    }
    // The registered TurfUserErrorType itself, exactly what a bare reference
    // gets -- not a NamedType standing in for it. `err == E::V("msg")` needs
    // the real thing: inferRelationalType() allows `==` between an open
    // `AnyErrorType` and a value whose type isUserError(), which a NamedType
    // is not, so the comparison was a type error ("Cannot compare '<error>'
    // with 'E'") for as long as STD-002's construction returned the NamedType.
    TurfTypePtr ErrTy = Symbols()
                            ? Symbols()->LookupType(sem::leftName(*ScopeCallee))
                            : nullptr;
    setType(&Node, ErrTy ? ErrTy : makeResolvedNamedType(sem::leftName(*ScopeCallee)));
    return;
  }

  // ── Bare language intrinsic path ─────────────────────────────────────────
  // Only 'typeof' is a true bare intrinsic (callable without a module
  // qualifier and not registered as user functions).
  // Everything else that used to live here (abs, power, print, input,
  // malloc, lengthof…) now lives in lib/std and is resolved via the
  // Resolver's module registry (lengthof's replacement is
  // strings::length(s), part of the prelude).
  // LookupBuiltin() returns null for all stdlib functions since Issue #9.
  //
  // Gated on the Resolver's tag, not on the callee's spelling: the tag is set
  // only when no declared function of that name exists, so a program's own
  // `heap()` or `typeof()` is checked below like any other function.
  if (sem::resolvedIntrinsic(Node) != BareIntrinsic::None) {
    const BuiltinInfo *BI = LookupBuiltin(IntrinsicName(sem::resolvedIntrinsic(Node)));
    if (BI) {
      // Arity check using the canonical arity from Builtins.h.
      if (BI->Arity >= 0 && ArgCount != BI->Arity) {
        SLM::DiagnosticHints Hints;
        Hints.Construct = IntrinsicName(sem::resolvedIntrinsic(Node));
        reportError(Node.getLoc(), ErrCode::WrongArity,
                    "`" + CalleeName + "` takes " +
                        std::to_string(BI->Arity) + " argument" +
                        (BI->Arity == 1 ? "" : "s") + ", and this call passes " +
                        std::to_string(ArgCount) + ".",
                    {}, "Call `" + CalleeName + "` with exactly " +
                        std::to_string(BI->Arity) + " argument" +
                        (BI->Arity == 1 ? "" : "s") + ".",
                    "", Hints);
        setType(&Node, nullptr);
        return;
      }

      // ── typeof(x) → string ───────────────────────────────────────────────
      if (sem::isIntrinsic(Node, BareIntrinsic::TypeOf)) {
        if (!ArgTypes.empty() && ArgTypes[0] && !ArgTypes[0]->isGuess() &&
            !TypeWalk::containsOpenParam(ArgTypes[0].get(),
                                         TypeWalk::ParamScope::ThroughGenericArgs))
          sem::setTypeOfOperand(Node, ArgTypes[0]);
        setType(&Node, TurfString());
        return;
      }

      // ── hash_of(x) → int ──────────────────────────────────────────────
      // Any value has one (EmitStructuralHash(), CodegenCore.cpp); `void`
      // has nothing to hash.
      if (sem::isIntrinsic(Node, BareIntrinsic::HashOf)) {
        if (!ArgTypes.empty() && ArgTypes[0] && ArgTypes[0]->isVoid()) {
          reportError(Node.getLoc(), ErrCode::VoidValue,
                      "`hash_of(...)` has nothing to hash: its argument is `void`.",
                      {}, "Hash a variable or an expression with a value, not a call to a "
                          "function declared `: void`.",
                      "");
          setType(&Node, nullptr);
          return;
        }
        setType(&Node, TurfInt());
        return;
      }

      // ── gc_alloc(n) / gc_alloc_zeroed(n) / gc_realloc(p, n) → void* ────────
      // MEM-001. All three always evaluate to a raw `void*` -- exactly the
      // same "untyped result, caller casts" contract mem::alloc()/
      // mem::realloc() already have (see e.g. list.tr's
      // `mem::malloc(byteSize) to T*`, the pattern every rerouted call site
      // keeps using with gc_alloc/gc_realloc in its place). No argument-type
      // validation beyond the arity check above and the byte count's type:
      // it is passed as-is to the runtime's 64-bit size parameter, so anything
      // but `int` was invalid IR (`gc_alloc(0.0)`, found by turf-fuzz).
      if (sem::isIntrinsic(Node, BareIntrinsic::GcAlloc) ||
          sem::isIntrinsic(Node, BareIntrinsic::GcAllocZeroed) ||
          sem::isIntrinsic(Node, BareIntrinsic::GcRealloc)) {
        size_t SizeArg = sem::isIntrinsic(Node, BareIntrinsic::GcRealloc) ? 1 : 0;
        if (SizeArg < ArgTypes.size() && ArgTypes[SizeArg] &&
            !ArgTypes[SizeArg]->isInt()) {
          reportError(Node.getLoc(), ErrCode::ArgumentType,
                      "Argument " + std::to_string(SizeArg + 1) + " of `" +
                          CalleeName + "` is a byte count, so it is an `int`, and I found " +
                          SpanLabels::aType(ArgTypes[SizeArg]) + ".",
                      {}, "Convert the count with `to int`.");
          setType(&Node, nullptr);
          return;
        }
        setType(&Node, TypeTable::pointer(TurfVoid()));
        return;
      }

      // ── gc_collect() → void / gc_is_managed(p) → bool ──────────────────────
      // MEM-002. gc_collect() forces one mark-sweep cycle (turf_rt_collect);
      // gc_is_managed(p) is the exact-block-start query lib/std/mem/mem.tr's
      // checked free() uses to diagnose a cross-heap mem::free() call. Same
      // minimal-validation convention as gc_alloc's own branch above.
      if (sem::isIntrinsic(Node, BareIntrinsic::GcCollect)) {
        setType(&Node, TurfVoid());
        return;
      }
      if (sem::isIntrinsic(Node, BareIntrinsic::GcIsManaged)) {
        setType(&Node, TurfBool());
        return;
      }
      if (sem::isIntrinsic(Node, BareIntrinsic::GcCheckedFree)) {
        setType(&Node, TurfVoid());
        return;
      }

      // ── gc_pin(p) / gc_unpin(p) → void ──────────────────────────────────
      // OVH-010. Same minimal-validation convention as gc_checked_free's
      // own branch just above.
      if (sem::isIntrinsic(Node, BareIntrinsic::GcPin) || sem::isIntrinsic(Node, BareIntrinsic::GcUnpin)) {
        setType(&Node, TurfVoid());
        return;
      }

      // ── heap(expr) → &T ──────────────────────────────────────────────────
      // FDN-001 (docs/development/ROADMAP_v2.0.0.md, DEC-5): the only safe way
      // for ordinary Turf code to obtain a &T pointing at a GC-heap block --
      // previously the only safe &T came from &localVar, so a dynamically-
      // sized linked list/tree/graph was unbuildable without `unsafe`
      // (audit F-16). Unlike every other bare intrinsic above, the return
      // type is data-dependent: &T, where T is the OPERAND's own inferred
      // type, not a fixed signature -- so it's computed here from ArgTypes[0]
      // rather than a single setType(&Node, TurfXxx()) call.
      if (sem::isIntrinsic(Node, BareIntrinsic::Heap)) {
        TurfTypePtr ArgTy = ArgTypes.empty() ? nullptr : ArgTypes[0];
        if (!ArgTy) {
          setType(&Node, nullptr);
          return;
        }
        // void has no bits to copy onto the heap -- every other sized type
        // (struct, fixed array, primitive) is accepted with no further
        // validation, matching gc_alloc's own minimal-validation convention
        // above. A &U field inside T that itself dangles into a stack frame
        // is FDN-002's escape-analysis rule to catch (not yet implemented),
        // not this milestone's -- see FDN-001's own "Design" note in the
        // roadmap and FDN-002's Prereqs row.
        if (ArgTy->isVoid()) {
          reportError(Node.getLoc(), ErrCode::VoidValue,
                      "`heap(...)` has nothing to copy onto the heap: its argument is `void`.",
                      {}, "Pass a variable or an expression with a value to `heap(...)`, "
                          "not a call to a function declared `: void`.",
                      "");
          setType(&Node, nullptr);
          return;
        }
        setType(&Node, TypeTable::reference(ArgTy));
        return;
      }

      // assert/fail used to have bespoke branches here (assert needed a
      // special Arity == -1 sentinel to express its 1-or-2-arg signature,
      // since it isn't a single fixed count the generic check above can
      // express). Both are now ordinary, real overloaded Turf functions in
      // lib/std/test.tr -- LookupBuiltin() returns null for them (they're
      // not in g_builtins at all anymore), so they never reach this branch;
      // they resolve through the exact same "User-defined / Resolver-
      // registered call path" below as any other function, including
      // proper per-overload arity/type checking for free.

      // Any other name that hits LookupBuiltin() is unexpected — fall through.
    }
  }

  // ── User-defined / Resolver-registered call path ──────────────────────────
  if (!sem::callCandidates(Node).empty()) {
    // Step a: filter to candidates whose arity matches.
    // Vararg functions accept any ArgCount >= their declared param count.
    std::vector<std::shared_ptr<ResolverFunctionSymbol>> ArityMatches;
    for (const auto &Cand : sem::callCandidates(Node)) {
      if (Cand && (Cand->arity() == ArgCount ||
                   (Cand->isVarArg() && ArgCount >= Cand->arity())))
        ArityMatches.push_back(Cand);
    }

    // LG-2: written type arguments keep only the generic candidates that take
    // that many.
    if (Written && !ArityMatches.empty()) {
      std::vector<std::shared_ptr<ResolverFunctionSymbol>> Generic;
      for (const auto &Cand : ArityMatches)
        if (writableTypeParams(*Cand).size() == Written->size())
          Generic.push_back(Cand);
      if (Generic.empty()) {
        const size_t Want = writableTypeParams(*ArityMatches.front()).size();
        std::vector<RelatedLocation> Related;
        for (const auto &Cand : ArityMatches)
          Related.push_back({candidateLocation(*Cand), "declared: " + Cand->signature(), false});
        reportError(Node.getLoc(), ErrCode::WrongTypeArgumentCount,
                    "`" + CalleeName + "` " +
                        (Want == 0 ? std::string("is not generic, so it takes no type arguments")
                                   : "takes " + std::to_string(Want) + " type argument" +
                                         (Want == 1 ? "" : "s")) +
                        ", and " + std::to_string(Written->size()) + " " +
                        (Written->size() == 1 ? "is" : "are") + " written.",
                    Related,
                    Want == 0 ? "Remove the `::<...>` and call it as `" + CalleeName + "(...)`."
                              : "Write one type for each of its type parameters, in order.",
                    "");
        setType(&Node, nullptr);
        return;
      }
      ArityMatches = std::move(Generic);
    }

    if (ArityMatches.empty()) {
      // Build a human-readable list of known overloads for the error message.
      std::string Overloads;
      std::vector<RelatedLocation> Related;
      for (const auto &Cand : sem::callCandidates(Node)) {
        if (Cand) {
          if (!Overloads.empty()) Overloads += ", ";
          Overloads += Cand->signature();
          Related.push_back({candidateLocation(*Cand),
                             "overload: " + Cand->signature(), false});
        }
      }
      std::vector<std::vector<std::string>> Params;
      for (const auto &Cand : sem::callCandidates(Node))
        if (Cand)
          addOverloadParams(*Cand, Params);
      SLM::DiagnosticHints Hints;
      Hints.FixAlternatives = CompilerFixes::arityAlternatives(
          CalleeName, Node.ArgSpans, Params,
          anyName);
      reportError(Node.getLoc(), ErrCode::WrongArity,
                  "No overload of `" + CalleeName + "` takes " +
                      std::to_string(ArgCount) + " argument" +
                      (ArgCount == 1 ? "" : "s") + ". The overloads are " + Overloads + ".",
                  Related, "Pass the arguments one of the overloads above takes: " + Overloads + ".",
                  "", Hints);
      setType(&Node, nullptr);
      return;
    }

    // Step b: filter arity-matching candidates by type compatibility.
    // For vararg functions, only check the declared (named) params.
    // Extra args beyond Cand->arity() are passed raw per C ABI.
    std::vector<std::shared_ptr<ResolverFunctionSymbol>> TypeMatches;
    // DX-5: with one candidate, the first argument that does not fit it.
    int OnlyBadArg = -1;
    for (const auto &Cand : ArityMatches) {
      bool AllOk = true;
      int CheckCount = std::min(ArgCount, Cand->arity());
      const auto CandSubst = Written ? writtenSubst(*Cand, *Written) : TypeWalk::SubstMap{};
      for (int i = 0; i < CheckCount; ++i) {
        const TurfTypePtr WrittenParam =
            Written ? substituteReturnType(Cand->Params[i].Type, CandSubst) : nullptr;
        const TurfType *ParamTy = Written ? WrittenParam.get() : Cand->Params[i].Type.get();
        const TurfType *ArgTy   = ArgTypes[i].get();
        // OVH-005: an untyped literal argument acquires 'int32' directly --
        // see untypedLiteralAcquiresInt32()'s own doc comment. Matters most
        // here since int32 exists specifically for `extern fn` ABI
        // declarations (F-NUM-5), the overwhelmingly common place a
        // parameter is actually declared int32.
        if (ParamTy && ArgTy && !typesCompatible(ArgTy, ParamTy) &&
            !(Cand->IsExtern && isExternStringToPtrCoercion(ArgTy, ParamTy)) &&
            !literalAcquiresType(Node.getArgs()[i].get(), ParamTy)) {
          AllOk = false;
          if (ArityMatches.size() == 1)
            OnlyBadArg = i;
          break;
        }
      }
      if (AllOk)
        TypeMatches.push_back(Cand);
    }

    if (TypeMatches.empty()) {
      // Build argument-type string for the error.
      std::string ArgTypeStr;
      std::vector<RelatedLocation> Related;
      bool AnyNullArg = false;
      for (int i = 0; i < ArgCount; ++i) {
        if (i) ArgTypeStr += ", ";
        ArgTypeStr += (ArgTypes[i] ? ArgTypes[i]->getName() : "unknown");
        if (ArgTypes[i] && ArgTypes[i]->isNull())
          AnyNullArg = true;
      }
      // A call every candidate of which lives in ONE imported module
      // (`math::abs(true)`) is a module call: E025, and the message names the
      // module the way the user wrote it. E025 used to be raised only from the
      // `module.fn(...)` branch of visitMethodCall(), which the '.'-is-instance-
      // only rule (E048) made unreachable -- so the code, its page and its class
      // all described an error no program could produce.
      std::string CandidateModule;
      bool OneModule = true;
      for (const auto &Cand : ArityMatches) {
        if (!Cand)
          continue;
        Related.push_back({candidateLocation(*Cand),
                           "candidate: " + Cand->signature(), false});
        if (Cand->SourceModule.empty() ||
            (!CandidateModule.empty() && Cand->SourceModule != CandidateModule))
          OneModule = false;
        else
          CandidateModule = Cand->SourceModule;
      }
      const bool IsModuleCall = OneModule && !CandidateModule.empty();
      // Which variable each argument type came from, for the SLM: the message
      // lists the types in order, the candidates (Related) are the signatures
      // to match them against, and this ties each type to a name.
      SLM::DiagnosticHints Hints;
      for (const auto &Arg : Node.getArgs())
        addIdentifierTypes(Arg.get(), Hints);
      // DX-5: one candidate, so one argument is wrong: it is the primary
      // span, and its parameter's written type the secondary.
      SourceLocation At = Node.getLoc();
      if (OnlyBadArg >= 0 && ArgTypes[OnlyBadArg]) {
        const ExprAST *Arg = Node.getArgs()[OnlyBadArg].get();
        At = SpanLabels::spanOf(Arg, At);
        Hints.Label = SpanLabels::thisIs(ArgTypes[OnlyBadArg].get());
        const auto &Cand = ArityMatches.front();
        if (Cand && Cand->Decl &&
            OnlyBadArg < static_cast<int>(sem::params(*Cand->Decl).size())) {
          const ParamDecl P = sem::params(*Cand->Decl)[OnlyBadArg];
          if (P.TypeLoc.EndCol > P.TypeLoc.Col && P.TypeLoc.EndLine == P.TypeLoc.Line)
            Related.push_back({P.TypeLoc, "`" + P.Name + "` is " +
                                              SpanLabels::aType(P.Type.get()) +
                                              " because of this"});
        }
      }
      // SL-6: the one candidate's signature as Turf writes it, and the
      // structs its parameters and the arguments are.
      if (ArityMatches.size() == 1 && ArityMatches.front()) {
        Hints.Callee = turfSignature(*ArityMatches.front());
        for (const auto &P : ArityMatches.front()->Params)
          addStructDecl(P.Type.get(), Hints);
      }
      for (const auto &A : ArgTypes)
        addStructDecl(A.get(), Hints);
      if (Node.IsRange) {
        reportError(SpanLabels::spanOf(&Node, Node.getLoc()), ErrCode::TypeMismatch,
                    "A range used as a value counts in `int`s, and this one goes from `" +
                        (ArgTypes[0] ? ArgTypes[0]->getName() : "unknown") + "` to `" +
                        (ArgTypes[1] ? ArgTypes[1]->getName() : "unknown") + "`.",
                    {}, "Write whole numbers, as in `1..100`. A `for` loop can count in "
                    "`double`s: `for x in 0.0..1.0 step x += 0.25 { ... }`.", "");
        setType(&Node, nullptr);
        return;
      }
      reportError(At,
                  IsModuleCall ? ErrCode::ModuleArityOrType : ErrCode::ArgumentType,
                  "No overload of `" +
                      (IsModuleCall ? CandidateModule + "::" : std::string()) +
                      CalleeName +
                      "` takes the argument types (" + ArgTypeStr + ").",
                  Related,
                  AnyNullArg
                      ? "Pass something other than `null`: none of the overloads "
                        "takes a pointer or a `&?` reference here."
                      : copyOutArgHint(ArityMatches, ArgTypes),
                  "", Hints);
      setType(&Node, nullptr);
      return;
    }

    // Step c: narrow to the best match (if multiple, pick first — exact
    // matches will naturally appear before promotion matches because the
    // Resolver registers them in declaration order).
    // A future refinement can count implicit casts and pick fewest.
    auto Best = TypeMatches[0];
    if (TypeMatches.size() > 1) {
      // Prefer an exact-match candidate over a numeric-promotion one.
      for (const auto &Cand : TypeMatches) {
        bool ExactAll = true;
        int CheckCount = std::min(ArgCount, Cand->arity());
        for (int i = 0; i < CheckCount; ++i) {
          const TurfType *P = Cand->Params[i].Type.get();
          const TurfType *A = ArgTypes[i].get();
          if (P && A && !ranksExact(P, A)) {
            ExactAll = false;
            break;
          }
        }
        if (ExactAll) { Best = Cand; break; }
      }
    }

    if (hasOmittedLambda(Node.getArgs())) {
      const int Chosen = chooseForLambdaArguments(
          TypeMatches.size(), ArgTypes,
          [&](size_t K, size_t I) {
            return I < TypeMatches[K]->Params.size() ? TypeMatches[K]->Params[I].Type : nullptr;
          },
          [&](size_t K) { return TypeMatches[K].get(); }, CalleeName, Node.getLoc());
      if (Chosen >= 0)
        Best = TypeMatches[Chosen];
      if (Chosen < 0 ||
          !settleLambdaArguments(Node.getArgs(), Best->Params, 0,
                                 Written ? writtenSubst(*Best, *Written) : TypeWalk::SubstMap{},
                                 ArgTypes, CalleeName)) {
        setType(&Node, nullptr);
        return;
      }
    }

    sem::setResolvedCallTarget(Node, Best);

    // SEM-002 -- see visitVarDecl()'s identical comment (TypeCheckerDecl.cpp).
    checkCallArgsRepresentable(Node.getArgs(), Best->Params, Node.getLoc());
    noteConstructedArgs(Node.getArgs(), Best->Params, 0);
    noteSliceArguments(Node.getArgs(), nullptr, sem::resolvedCallTarget(Node), 0,
                       Node.getLoc()); // E141

    // If Best's return type mentions one of its own generic type parameters
    // (e.g. `fn<T> firstElem(arr: T[]): T`), report the CONCRETE type it was
    // instantiated to at this call site instead of the literal declared
    // TurfGenericParamType -- see TypeWalk::unify()'s doc comment (TypeWalk.h)
    // for the gap this closes. A no-op (empty substitution map) for the
    // overwhelming majority of calls, which aren't generic at all.
    // LG-2: written type arguments bind their parameters first; the
    // arguments then bind only what is left (a size parameter).
    std::unordered_map<std::string, TurfTypePtr> Subst;
    if (Written)
      for (auto &[Param, Ty] : writtenSubst(*Best, *Written))
        Subst.emplace(Param, Ty);
    int SubstCheckCount = std::min(ArgCount, Best->arity());
    std::vector<TurfTypePtr> Patterns;
    for (int i = 0; i < SubstCheckCount; ++i) {
      Patterns.push_back(Written ? substituteReturnType(Best->Params[i].Type, Subst)
                                 : Best->Params[i].Type);
      TypeWalk::unify(Patterns.back(), ArgTypes[i], Subst);
    }
    if (!checkConsistentTypeArguments(Patterns, ArgTypes, CalleeName,
                                      Node.getLoc())) {
      setType(&Node, nullptr);
      return;
    }
    // LG-4 (TDP-2-010): a type or size parameter that neither a written type
    // argument nor an argument binds comes from the type the result goes
    // into (`mut a: int[8] = fill(0);`, `mut x: int = make();`). It only
    // fills what is left: what the arguments bound stands.
    // A constructor's struct parameters (`Box::new`) come from the type
    // being built (noteConstructed()); a static method's (`Box::empty()`)
    // are its own, bound here like any other.
    if (!bindFromExpectedResult(
            *Best, scopeStructParams(*Best, ScopeCallee), ExpectedResult, CalleeName,
            Node.getLoc(), Subst,
            ScopeCallee ? TypeIdentity::bareName(sem::leftName(*ScopeCallee)) + "::" + CalleeName
                        : CalleeName,
            /*CanWrite=*/true)) {
      setType(&Node, nullptr);
      return;
    }
    checkSliceTypeArguments(Subst, CalleeName, Node.getLoc()); // E140

    // TYPE-002 (S11b): persist onto the node instead of letting Subst go
    // out of scope unread -- see FuncCallExprAST::GenericSubstitution's
    // doc comment (ASTAccess.h). Only when non-empty: an empty map means
    // this call isn't generic at all, and is not an instantiation request.
    if (!Subst.empty()) {
      sem::setGenericSubstitution(Node, Subst);
      // Report-only: feed the (opt-in, --dump-instantiations) collector.
      // A no-op whenever MonoCollector_ is null -- every ordinary compile.
      if (MonoCollector_) {
        std::vector<std::string> Order;
        for (int i = 0; i < SubstCheckCount; ++i)
          TypeWalk::collectParamOrder(Best->Params[i].Type, Order);
        // The arguments follow the declaration's own order, which is the
        // order the drain pairs them with (orderedTypeArgs()).
        std::vector<TurfTypePtr> TypeArgs =
            orderedTypeArgs(Best->TypeParams, Order, Subst);
        // TYPE-002 (S14a): only a FULLY CONCRETE substitution is a real
        // instantiation request -- found live, not anticipated: a generic
        // function calling ANOTHER generic function through its own STILL-
        // OPEN type parameter (`fn<T> outer(x: T): T { return inner(x); }`,
        // checked as part of `outer`'s own un-substituted TEMPLATE body,
        // before outer is ever cloned) unifies inner's T against outer's
        // OWN T -- a non-empty but NOT concrete "substitution" (one open
        // parameter mapped to another). Harmless under erasure (the
        // resulting bogus "inner<T>" clone was dead code nothing called,
        // and getLLVMType(TurfGenericParamType) silently returned ptr) --
        // but a hard INV-GEN-1 assertion failure once erasure is deleted,
        // since that bogus clone's own literal TurfGenericParamType
        // parameter now reaches Codegen for real. See
        // isFullyConcreteType()'s own doc comment (TypeCheckerInternal.h).
        bool AllConcrete = true;
        for (const auto &A : TypeArgs)
          if (!isFullyConcreteType(A.get())) { AllConcrete = false; break; }
        if (AllConcrete) {
          // Best->BaseName, not CalleeName: for an ordinary free function
          // call the two always agree, but for `Box::new(...)` (a
          // constructor call routed through this same free-function path --
          // see the Resolver's "self-stripped candidate" comment above)
          // CalleeName is the user-facing spelled name "new" while the real
          // declaration Best resolved to is named "Box.new" -- the ONLY name
          // the monomorphizer's declaration registry (built from
          // FuncDefExprAST::getName(), Monomorphize.cpp) can ever find it
          // under. Found live: `Box::new(42)` failed with "no generic
          // declaration found for 'new'" before this fix.
          MonoCollector_->record({Monomorphize::InstantiationKind::FreeFunction,
                                 Best->BaseName, Best->SourceModule,
                                 std::move(TypeArgs), Node.getLoc(), Best->Decl},
                                &Node);
        }
      }
    }

    setType(&Node, substituteReturnType(Best->ReturnType, Subst));
    return;
  }

  // ── Indirect call through a function-typed variable/parameter ───────────
  // `f(3)` where `f: fn(int): int` -- Resolver deliberately leaves
  // callCandidates()/ResolvedCallTarget empty for this shape (see
  // Resolver::visitFuncCall's function-value branch) and instead attaches an
  // ordinary ResolvedSymbol to the VariableExprAST callee, exactly like any
  // other variable read -- so step 1 above (visiting the callee) already
  // gave it the right type via the ordinary visitVariable path, and that IS
  // the FuncType to check this call's arguments against.
  //
  // A callee that is neither a name nor `Left::Right` -- `pick()("x")`,
  // `ops[0](1)` -- is the same call through a value: step 1 typed it, and a
  // function type is checked here exactly as a variable's is.
  // Node.indirectCalleeType() tells Codegen to call through the callee's value.
  {
    const auto *VE = dynamic_cast<const VariableExprAST *>(Node.getCallee());
    const bool ExprCallee = !VE && !ScopeCallee;
    if ((VE && sem::getResolvedSymbol(*VE)) || ExprCallee) {
      TurfTypePtr CalleeTy = getType(Node.getCallee());
      if (CalleeTy && CalleeTy->isFunc()) {
        const std::string Shown =
            ExprCallee ? "The called function" : "`" + CalleeName + "`";
        const std::string ShownIn =
            ExprCallee ? "the called function" : "`" + CalleeName + "`";
        const auto *FT = static_cast<const FuncType *>(CalleeTy.get());
        const auto &ParamTypes = FT->getParamTypes();
        if (static_cast<int>(ParamTypes.size()) != ArgCount) {
          reportError(Node.getLoc(), ErrCode::WrongArity,
                      Shown + " takes " +
                          std::to_string(ParamTypes.size()) + " argument" +
                          (ParamTypes.size() == 1 ? "" : "s") + ", and this call passes " +
                          std::to_string(ArgCount) + ".",
                      {}, "Pass exactly " +
                          std::to_string(ParamTypes.size()) + " argument" +
                          (ParamTypes.size() == 1 ? "" : "s") + " to " + ShownIn + ".",
                      "");
          setType(&Node, nullptr);
          return;
        }
        for (int i = 0; i < ArgCount; ++i) {
          if (ParamTypes[i] && ArgTypes[i] &&
              !typesCompatible(ArgTypes[i].get(), ParamTypes[i].get())) {
            reportError(Node.getLoc(), ErrCode::ArgumentType,
                        "Argument " + std::to_string(i + 1) + " of " +
                            ShownIn + " is " + SpanLabels::aType(ParamTypes[i]) +
                            ", and I found " + SpanLabels::aType(ArgTypes[i]) + ".",
                        {}, "Pass " + SpanLabels::aType(ParamTypes[i]) +
                            ", converting with `to` where the types differ.");
            setType(&Node, nullptr);
            return;
          }
        }
        if (ExprCallee)
          sem::setIndirectCalleeType(Node, CalleeTy);
        setType(&Node, FT->getReturnType());
        return;
      }
      // An inferred local reaches here unchecked (the Resolver cannot know
      // its type yet), so a `mut n = 3; n(1);` is rejected here instead. An
      // expression that is not a function is the next block's.
      if (!ExprCallee) {
        if (CalleeTy)
          reportError(Node.getLoc(), ErrCode::NotCallable,
                      "`" + CalleeName + "` is " + SpanLabels::aType(CalleeTy) +
                          ", not a function, so I cannot call it.",
                      {}, "Remove the `(...)` to use `" + CalleeName + "` itself.",
                      "");
        setType(&Node, nullptr);
        return;
      }
    }
  }

  // ── Call through an expression that is not a function: `5()` ───────────
  // Neither a name nor `Left::Right`, and its type is not a function type (a
  // function type is the indirect-call block's), so nothing can be called.
  if (!ScopeCallee && !dynamic_cast<const VariableExprAST *>(Node.getCallee())) {
    TurfTypePtr CalleeTy = getType(Node.getCallee());
    if (CalleeTy) {
      reportError(Node.getLoc(), ErrCode::NotCallable,
                  "This expression is " + SpanLabels::aType(CalleeTy) +
                      ", not a function, so I cannot call it.",
                  {}, "Remove the `(...)`, or call a function or a variable that holds one.",
                  "");
    }
    setType(&Node, nullptr);
    return;
  }

  // ── Unknown call (no builtin, no candidates) — be permissive. ─────────────
  // The Resolver should have caught truly unknown functions already.  Leave
  // the type as null so we don't cascade spurious errors.
  setType(&Node, nullptr);
}


bool TypeChecker::tryUFCSFallback(MethodCallExprAST &Node,
                                  const TurfTypePtr &BaseTy,
                                  std::vector<TurfTypePtr> ArgTypes,
                                  std::vector<const ResolverFunctionSymbol *> *OutNamedCandidates) {
  if (!BaseTy)
    return false;
  const std::string &MethodName = Node.getMethod();
  const int ArgCount = static_cast<int>(ArgTypes.size());

  // Gather candidates: self-file free functions + every module known/hoisted
  // anywhere in the compile (Option A visibility, same rule already applied
  // to `operator` resolution -- RFC §5.3 explicitly says "same rule as
  // operators").
  std::vector<const ResolverFunctionSymbol *> Candidates;
  for (const auto *S : RST_.lookupCurrentFileFunctions(MethodName))
    Candidates.push_back(S);
  for (const auto &M : RST_.findInModules(MethodName))
    if (M.Symbol)
      Candidates.push_back(M.Symbol);

  // LEC-002: call syntax must not bypass visibility -- a function another
  // module did not mark `pub` is not a UFCS candidate outside its module.
  // The hidden ones are kept aside only to tell "no such function" from
  // "there is one, but it is private" below.
  std::vector<const ResolverFunctionSymbol *> HiddenCandidates;
  {
    std::vector<const ResolverFunctionSymbol *> Visible;
    for (const auto *C : Candidates)
      (C->IsPublic || C->SourceModule == CurrentModule_ ? Visible : HiddenCandidates)
          .push_back(C);
    Candidates = std::move(Visible);
  }

  // Populated regardless of whether this call ultimately resolves -- a
  // caller with no other fallback left (the primitive-receiver path) needs
  // this even on failure, to tell "no such function anywhere" apart from
  // "it exists, just not for this receiver/arity" (see this parameter's
  // doc comment in TypeChecker.h).
  if (OutNamedCandidates)
    *OutNamedCandidates = Candidates;

  // LG-2: written type arguments (`x.f::<int>()`) keep only the generic
  // candidates that take that many, as they do for `f::<int>(x)`
  // (visitFuncCall()).
  const std::vector<TurfTypePtr> Written = sem::resolvedWrittenList(Node, Node.TypeArgs);
  if (!Written.empty()) {
    std::vector<const ResolverFunctionSymbol *> ArityMatches, Generic;
    for (const auto *C : Candidates)
      if (C->arity() == ArgCount + 1) {
        ArityMatches.push_back(C);
        if (writableTypeParams(*C).size() == Written.size())
          Generic.push_back(C);
      }
    if (!ArityMatches.empty() && Generic.empty()) {
      const size_t Want = writableTypeParams(*ArityMatches.front()).size();
      std::vector<RelatedLocation> Related;
      for (const auto *C : ArityMatches)
        Related.push_back({candidateLocation(*C), "declared: " + C->signature()});
      reportError(Node.getNameLoc(), ErrCode::WrongTypeArgumentCount,
                  "`" + MethodName + "` " +
                      (Want == 0 ? std::string("is not generic, so it takes no type arguments")
                                 : "takes " + std::to_string(Want) + " type argument" +
                                       (Want == 1 ? "" : "s")) +
                      ", and " + std::to_string(Written.size()) + " " +
                      (Written.size() == 1 ? "is" : "are") + " written.",
                  Related,
                  Want == 0 ? "Remove the `::<...>` and call it as `x." + MethodName + "(...)`."
                            : "Write one type for each of its type parameters, in order.",
                  "");
      setType(&Node, nullptr);
      return true; // reported -- the caller must not also report
    }
    Candidates = std::move(Generic);
  }

  // A generic candidate (`fn<T> twice(x: T): T`) binds its type parameters
  // before it is matched, as an ordinary call's does: the written type
  // arguments first, then the receiver and the arguments. Its parameters are
  // then compared SUBSTITUTED, so the receiver rule below is the same exact
  // match a concrete candidate gets: `T` binding to `int` is not a coercion.
  // A candidate with a parameter nothing binds does not match.
  std::unordered_map<const ResolverFunctionSymbol *, TypeWalk::SubstMap> Bound;
  auto bindTypeParams = [&](const ResolverFunctionSymbol *C) {
    if (C->TypeParams.empty() || Bound.count(C))
      return true;
    TypeWalk::SubstMap Subst =
        Written.empty() ? TypeWalk::SubstMap{} : writtenSubst(*C, Written);
    const TypeWalk::SubstMap FromWritten = Subst;
    TypeWalk::unify(substituteReturnType(C->Params[0].Type, FromWritten), BaseTy, Subst);
    for (int i = 0; i < ArgCount; ++i)
      if (ArgTypes[i])
        TypeWalk::unify(substituteReturnType(C->Params[i + 1].Type, FromWritten),
                        ArgTypes[i], Subst);
    // What a lambda with types left out may still bind (LG-5).
    std::vector<std::string> FromLambda;
    for (int i = 0; i < ArgCount; ++i)
      if (lambdaWithOmittedTypes(Node.getArgs()[i].get()))
        TypeWalk::collectParamOrder(C->Params[i + 1].Type, FromLambda);
    for (const auto &TP : C->TypeParams)
      if (!Subst.count(TP) &&
          std::find(FromLambda.begin(), FromLambda.end(), TP) == FromLambda.end())
        return false;
    Bound.emplace(C, std::move(Subst));
    return true;
  };
  // Parameter I of C, substituted when C is generic.
  auto paramType = [&](const ResolverFunctionSymbol *C, size_t I) {
    auto It = Bound.find(C);
    return It == Bound.end() ? C->Params[I].Type
                             : substituteReturnType(C->Params[I].Type, It->second);
  };
  // One type parameter stands for one type across the receiver (argument 1)
  // and the arguments; false once that is reported for a generic C.
  auto consistentTypeArgs = [&](const ResolverFunctionSymbol *C) {
    if (C->TypeParams.empty())
      return true;
    const TypeWalk::SubstMap FromWritten =
        Written.empty() ? TypeWalk::SubstMap{} : writtenSubst(*C, Written);
    std::vector<TurfTypePtr> Patterns{substituteReturnType(C->Params[0].Type, FromWritten)};
    std::vector<TurfTypePtr> Actuals{BaseTy};
    for (int i = 0; i < ArgCount; ++i) {
      Patterns.push_back(substituteReturnType(C->Params[i + 1].Type, FromWritten));
      Actuals.push_back(ArgTypes[i]);
    }
    return checkConsistentTypeArguments(Patterns, Actuals, MethodName, Node.getLoc());
  };
  auto receiverFits = [&](const ResolverFunctionSymbol *C) {
    return C->arity() == ArgCount + 1 && !C->Params.empty() && bindTypeParams(C) &&
           ufcsReceiverTypeMatches(paramType(C, 0).get(), BaseTy.get());
  };

  // Receiver (implicit self-argument) matching is EXACT-name-match only --
  // no numeric coercion -- RFC §5.4 (arrays get the same unsized-matches-
  // any-size leniency ordinary calls already have, see
  // ufcsReceiverTypeMatches()). Arity must also account for the receiver
  // occupying the first declared parameter slot.
  std::vector<const ResolverFunctionSymbol *> ReceiverMatches;
  for (const auto *C : Candidates)
    if (receiverFits(C))
      ReceiverMatches.push_back(C);
  // `fn f(a: int[3])` and `fn f(a: int[])` both accept an int[3] receiver;
  // the exact one wins, as it does for the ordinary call `f(a)` (whose
  // tie-break compares type names). Without this the UFCS form reported the
  // pair as ambiguous while `f(a)` quietly picked `int[3]`.
  {
    std::vector<const ResolverFunctionSymbol *> ExactReceiver;
    for (const auto *C : ReceiverMatches)
      if (const auto P = paramType(C, 0); P && P->getName() == BaseTy->getName())
        ExactReceiver.push_back(C);
    if (!ExactReceiver.empty() && ExactReceiver.size() < ReceiverMatches.size())
      ReceiverMatches = ExactReceiver;
  }
  if (ReceiverMatches.empty()) {
    // LEC-002: nothing visible fits -- but if a PRIVATE function would have,
    // say that instead of a bare "no such method", so the writer learns the
    // function exists and what to do about it.
    std::vector<const ResolverFunctionSymbol *> HiddenMatches;
    for (const auto *C : HiddenCandidates)
      if (receiverFits(C))
        HiddenMatches.push_back(C);
    if (!HiddenMatches.empty()) {
      filterVisibleCandidates(HiddenMatches, Node.getLoc(), MethodName, "");
      setType(&Node, nullptr);
      return true; // reported -- the caller must not also report
    }
    return false;
  }

  // The REMAINING, explicitly-written call arguments are not an implicit
  // binding -- they use the ordinary typesCompatible() coercion rules, same
  // as any other function call (RFC §5.4's "no coercion" language is scoped
  // to the receiver specifically, not the whole call).
  std::vector<const ResolverFunctionSymbol *> TypeMatches;
  for (const auto *C : ReceiverMatches) {
    bool AllOk = true;
    for (int i = 0; i < ArgCount; ++i) {
      const TurfTypePtr Param = paramType(C, i + 1);
      const TurfType *ParamTy = Param.get();
      const TurfType *ArgTy = ArgTypes[i].get();
      // OVH-005: see the identical exception in visitFuncCall() above.
      if (ParamTy && ArgTy && !typesCompatible(ArgTy, ParamTy) &&
          !literalAcquiresType(Node.getArgs()[i].get(), ParamTy)) {
        AllOk = false;
        break;
      }
    }
    if (AllOk)
      TypeMatches.push_back(C);
  }
  if (TypeMatches.empty()) {
    // `x.pick("s")` for `fn<T> pick(a: T, b: T)`: T is int from the receiver
    // and string from the argument. Say that, as `pick(x, "s")` does.
    for (const auto *C : ReceiverMatches)
      if (!consistentTypeArgs(C)) {
        setType(&Node, nullptr);
        return true; // reported
      }
    return false;
  }

  // Prefer an exact-match-on-remaining-args candidate over a numeric-
  // promotion one, matching visitFuncCall's identical tie-break -- but if
  // MORE THAN ONE candidate is exact on every remaining arg too, that's a
  // genuine identical-signature conflict (RFC §5.4's universal conflict
  // rule / §4.3), not a preference to silently resolve.
  const ResolverFunctionSymbol *Best = TypeMatches[0];
  std::vector<const ResolverFunctionSymbol *> ExactMatches;
  for (const auto *C : TypeMatches) {
    bool ExactAll = true;
    for (int i = 0; i < ArgCount; ++i) {
      const TurfTypePtr P = paramType(C, i + 1);
      const TurfType *A = ArgTypes[i].get();
      if (P && A && !ranksExact(P.get(), A)) {
        ExactAll = false;
        break;
      }
    }
    if (ExactAll)
      ExactMatches.push_back(C);
  }

  // The receiver type's own prelude module wins a TIE, the way an inherent
  // method beats an unrelated free function. Needed since `math` joined the
  // prelude (LEC-008 follow-up): it is now loaded in every compile, so its
  // public libm `floor`/`ceil`/`round` became UFCS candidates for every
  // `double` and tied with `double.tr`'s own, reporting `x.floor()` as
  // ambiguous in programs that never mention math. Both stay public and both
  // stay callable qualified; only the dot form needs a winner. Narrow on
  // purpose: exactly one candidate from the home module, and only on a tie --
  // two identical definitions elsewhere are still a genuine conflict.
  if (ExactMatches.size() > 1) {
    const std::string &Receiver = BaseTy->getName();
    const std::string Home = Receiver == "string" ? "strings" : Receiver;
    std::vector<const ResolverFunctionSymbol *> InHome;
    for (const auto *C : ExactMatches)
      if (IsPreludeModuleName(Home) && C->SourceModule == Home)
        InHome.push_back(C);
    if (InHome.size() == 1)
      ExactMatches = InHome;
  }
  if (ExactMatches.size() > 1) {
    reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                "More than one visible function `" + MethodName +
                    "` takes this receiver, so I cannot choose one.",
                {}, "Remove one of the conflicting functions or imports, or "
                    "call the one you mean as `module::" + MethodName + "(x, ...)`.",
                "");
    setType(&Node, nullptr);
    return true; // handled (as an error) -- caller must not also report
  }
  if (ExactMatches.size() == 1)
    Best = ExactMatches[0];
  if (hasOmittedLambda(Node.getArgs())) {
    const auto &Pool = ExactMatches.empty() ? TypeMatches : ExactMatches;
    const int Chosen = chooseForLambdaArguments(
        Pool.size(), ArgTypes, [&](size_t K, size_t I) { return paramType(Pool[K], I + 1); },
        [&](size_t K) { return Pool[K]; }, MethodName, Node.getLoc());
    if (Chosen >= 0)
      Best = Pool[Chosen];
    const auto It = Bound.find(Best);
    if (Chosen < 0 ||
        !settleLambdaArguments(Node.getArgs(), Best->Params, 1,
                               It == Bound.end() ? TypeWalk::SubstMap{} : It->second, ArgTypes,
                               MethodName)) {
      setType(&Node, nullptr);
      return true; // reported
    }
    // Bind again, now with the lambdas' types.
    Bound.erase(Best);
    bindTypeParams(Best);
  }

  // A generic Best: its type arguments must agree (consistentTypeArgs()),
  // and the call is an instantiation request
  // whose site is this node (Monomorphize's rewriteNewFuncCallSites() points
  // it at the clone). Requested only when fully concrete, as visitFuncCall()
  // does: inside a generic template's own body a binding can still be open.
  TypeWalk::SubstMap Subst;
  if (auto It = Bound.find(Best); It != Bound.end()) {
    Subst = It->second;
    if (!consistentTypeArgs(Best)) {
      setType(&Node, nullptr);
      return true; // reported
    }
    checkSliceTypeArguments(Subst, MethodName, Node.getLoc()); // E140
    if (MonoCollector_) {
      std::vector<TurfTypePtr> TypeArgs = orderedTypeArgs(Best->TypeParams, {}, Subst);
      bool AllConcrete = TypeArgs.size() == Best->TypeParams.size();
      for (const auto &A : TypeArgs)
        AllConcrete &= isFullyConcreteType(A.get());
      if (AllConcrete)
        MonoCollector_->record({Monomorphize::InstantiationKind::FreeFunction,
                                Best->BaseName, Best->SourceModule,
                                std::move(TypeArgs), Node.getLoc(), Best->Decl},
                               &Node);
    }
  }

  sem::setResolvedCallTarget(Node, std::make_shared<ResolverFunctionSymbol>(*Best));
  sem::setResolvedViaUFCS(Node, true);
  // SEM-002 -- see visitVarDecl()'s identical comment (TypeCheckerDecl.cpp).
  // ParamOffset=1 skips the receiver slot (Params[0]), which has no
  // corresponding entry in Node.getArgs() -- the explicit args start at
  // Params[1], per this function's own receiver-binding comments above.
  checkCallArgsRepresentable(Node.getArgs(), Best->Params, Node.getLoc(), 1);
  noteConstructedArgs(Node.getArgs(), Best->Params, 1);
  noteSliceArguments(Node.getArgs(), Node.getBase(), sem::resolvedCallTarget(Node),
                     1, Node.getLoc()); // E141
  setType(&Node, substituteReturnType(Best->ReturnType, Subst));
  return true;
}

bool TypeChecker::tryUFCSOnReceiver(MethodCallExprAST &Node,
                                    const TurfTypePtr &ReceiverTy,
                                    const TurfTypePtr &BaseTy,
                                    const std::vector<TurfTypePtr> &ArgTypes,
                                    std::vector<const ResolverFunctionSymbol *> *OutNamedCandidates) {
  sem::setUFCSLoadsReceiver(Node, false);
  // A generic struct's instance is matched as written, `Box<string>`: BaseTy
  // is the struct it was unwrapped to, which has lost its type arguments.
  if (ReceiverTy && dynamic_cast<const GenericType *>(ReceiverTy.get()))
    return tryUFCSFallback(Node, ReceiverTy, ArgTypes, OutNamedCandidates);
  if (!ReceiverTy || ReceiverTy == BaseTy ||
      !dynamic_cast<const TurfPointerType *>(ReceiverTy.get()))
    return tryUFCSFallback(Node, BaseTy, ArgTypes, OutNamedCandidates);
  if (tryUFCSFallback(Node, ReceiverTy, ArgTypes, OutNamedCandidates))
    return true;
  if (!dynamic_cast<const TurfStructType *>(BaseTy.get()))
    return false;
  // The pointer's own candidates already went to OutNamedCandidates; the
  // struct's are the same names, so this attempt need not report them.
  if (!tryUFCSFallback(Node, BaseTy, ArgTypes))
    return false;
  sem::setUFCSLoadsReceiver(Node, sem::resolvedViaUFCS(Node));
  return true;
}


bool TypeChecker::rejectNullableNonVariableUse(const ExprAST *Base,
                                               const TurfType *BaseTy,
                                               SourceLocation Loc,
                                               const std::string &Member,
                                               bool IsMethod) {
  if (!Base || !BaseTy || !BaseTy->isNullableReference())
    return false;
  if (dynamic_cast<const VariableExprAST *>(Base))
    return false; // flow-sensitive: NullabilityPass decides, per path
  // AN-4: a field path (`h.next.val`) is narrowed by `h.next != null` the
  // same way; NullabilityPass proves the marked base or reports E081.
  if (NullablePlace::isPlace(Base)) {
    markNeedsNonNull(Base->getNodeID());
    return false;
  }
#ifndef TYPECHECKER_NO_ERRORS
  // The receiver (`find()` in `find().val`) is what may be null.
  if (const auto *C = dynamic_cast<const FuncCallExprAST *>(Base))
    Loc = C->getLoc();
  else if (const auto *M = dynamic_cast<const MethodCallExprAST *>(Base))
    Loc = M->getLoc();
  else if (Base->getSpan().Line > 0)
    Loc = Base->getSpan();
  PossibleNullDereferenceError(
      Loc, PossibleNullDereferenceError::NotAVariable{}, BaseTy->getName(), Member,
      IsMethod ? PossibleNullDereferenceError::Member::Method
               : PossibleNullDereferenceError::Member::Field)
      .raise();
#else
  throw std::runtime_error("PossibleNullDereferenceError");
#endif
  return true;
}

void TypeChecker::visitMethodCall(MethodCallExprAST &Node) {
  visitMethodCallImpl(Node);
  rejectUnsettledLambdas(Node.getArgs());
  // LG-2's `obj.method::<T>(...)`: UFCS binds written type arguments to a
  // generic function (tryUFCSFallback()). A method of a generic struct takes
  // its type arguments from the receiver, so on a bound method they have
  // nothing to bind.
  if (!Node.TypeArgs.empty() && sem::getResolvedCallTarget(Node) && !sem::resolvedViaUFCS(Node)) {
    reportError(Node.getNameLoc(), ErrCode::WrongTypeArgumentCount,
                "`" + Node.getMethod() + "` is a method, and a method call "
                "takes no type arguments.",
                {},
                "Remove them: a method of a generic struct takes them from its "
                "receiver (`mut l = List<int>::default(); l." + Node.getMethod() +
                    "(...)`). Only a generic function called with `.` takes "
                    "them, e.g. `x.f::<int>()`.",
                "");
    setType(&Node, nullptr);
    return;
  }
  // After resolution, because only then is it known whether the receiver is
  // dereferenced: a bound method reads it as `self`; a UFCS callee declared
  // `fn f(p: &?Node)` just receives it (rejectNullableNonVariableUse()).
  if (sem::getResolvedCallTarget(Node) &&
      (!sem::resolvedViaUFCS(Node) || sem::ufcsLoadsReceiver(Node)) && Node.getBase()) {
    rejectNullableNonVariableUse(Node.getBase(), getType(Node.getBase()).get(),
                                 Node.getLoc(), Node.getMethod(),
                                 /*IsMethod=*/true);
    // A raw-pointer receiver is dereferenced as `self`, like `p.field`
    // (visitFieldAccess()), so it needs `unsafe` the same way. `self` itself
    // is never null and is exempt there too.
    const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase());
    if (!(BaseVar && BaseVar->getName() == "self"))
      checkUnsafeGate(getType(Node.getBase()).get(), Node.getLoc(), &Node);
  }
}

void TypeChecker::rejectUninstantiatedReceiver(const ExprAST *Base) {
  const auto *FC = dynamic_cast<const FuncCallExprAST *>(Base);
  const auto *SC = FC ? dynamic_cast<const ScopeAccessExprAST *>(FC->getCallee()) : nullptr;
  if (!SC || sem::resolvedKind(*SC) != ScopeAccessKind::DefaultConstruct || sem::constructedType(*FC) ||
      !Symbols())
    return;
  auto T = Symbols()->LookupType(sem::leftName(*SC));
  const auto *STy = dynamic_cast<const TurfStructType *>(T.get());
  if (!STy || STy->getTypeParams().empty())
    return;
  const std::string Bare = TypeIdentity::bareName(sem::leftName(*SC));
  std::string Example;
  for (size_t I = 0; I < STy->getTypeParams().size(); ++I)
    Example += I ? ", int" : "int";
  reportError(SC->getLeftLoc(), ErrCode::MissingTypeArguments,
              "`" + Bare + "` is generic, so `" + Bare +
                  "::default()` needs type arguments, and nothing here says which.",
              {},
              "Declare the value with its instantiation first, e.g. `mut b: " + Bare +
                  "<" + Example + "> = " + Bare + "::default();`, then use `b`.",
              "");
}

void TypeChecker::visitMethodCallImpl(MethodCallExprAST &Node) {
  // LG-4: the type this call's result goes into, read before the arguments
  // are visited.
  const TurfTypePtr ExpectedResult =
      ExpectedCallSite_ == &Node && ExpectedCallType_ && !ExpectedCallType_->isGuess()
          ? ExpectedCallType_
          : nullptr;
  // 1. Visit the base expression (e.g. `io` in io.printline(...)).
  if (Node.getBase()) {
    const_cast<ExprAST *>(Node.getBase())->accept(*this);
    rejectUninstantiatedReceiver(Node.getBase());
  }

  // 2. Visit all argument expressions bottom-up; collect inferred types.
  std::vector<TurfTypePtr> ArgTypes;
  for (const auto &Arg : Node.getArgs()) {
    // LG-5, as in visitFuncCallImpl().
    if (lambdaWithOmittedTypes(Arg.get())) {
      ArgTypes.push_back(nullptr);
      continue;
    }
    Arg->accept(*this);
    ArgTypes.push_back(getType(Arg.get()));
  }
  const int ArgCount = static_cast<int>(Node.getArgs().size());

  const std::string &MethodName = Node.getMethod();

  // 3. Detect whether the base is a module qualifier.
  //    The Resolver marks `io` in `io.printline(...)` by setting
  //    ResolvedModuleName on the VariableExprAST.
  std::string ModuleName;
  if (const auto *BaseVar =
          dynamic_cast<const VariableExprAST *>(Node.getBase())) {
    ModuleName = sem::resolvedModuleName(*BaseVar);
  }

  if (!ModuleName.empty()) {
    // 4. Module-qualified call: look up all matching overloads in that module.
    auto Matches = RST_.findInModules(MethodName);

    // Collect just the candidates from the right module.
    std::vector<const ResolverFunctionSymbol *> Candidates;
    for (const auto &M : Matches) {
      if (M.ModuleName == ModuleName && M.Symbol)
        Candidates.push_back(M.Symbol);
    }

    if (Candidates.empty()) {
      // Unknown module function — be permissive (Resolver should have caught).
      setType(&Node, nullptr);
      return;
    }

    // 5. Apply same arity → type-match → narrowing logic as visitFuncCall.
    //    a. Arity filter.
    std::vector<const ResolverFunctionSymbol *> ArityMatches;
    for (const auto *Cand : Candidates) {
      if (Cand->arity() == ArgCount)
        ArityMatches.push_back(Cand);
    }

    if (ArityMatches.empty()) {
      std::string Overloads;
      std::vector<RelatedLocation> Related;
      for (const auto *Cand : Candidates) {
        if (!Overloads.empty()) Overloads += ", ";
        Overloads += ModuleName + "::" + Cand->signature();
        Related.push_back({candidateLocation(*Cand),
                           "overload: " + ModuleName + "::" + Cand->signature(), false});
      }
      std::vector<std::vector<std::string>> Params;
      for (const auto *Cand : Candidates)
        addOverloadParams(*Cand, Params);
      SLM::DiagnosticHints Hints;
      Hints.FixAlternatives = CompilerFixes::arityAlternatives(
          ModuleName + "::" + MethodName, Node.ArgSpans, Params,
          anyName);
      reportError(Node.getLoc(), ErrCode::WrongArity,
                  "No overload of `" + ModuleName + "::" + MethodName + "` takes " +
                      std::to_string(ArgCount) + " argument" +
                      (ArgCount == 1 ? "" : "s") + ". The overloads are " + Overloads + ".",
                  Related, "Pass the arguments one of the overloads above takes: " + Overloads + ".",
                  "", Hints);
      setType(&Node, nullptr);
      return;
    }

    //    b. Type-compatibility filter.
    std::vector<const ResolverFunctionSymbol *> TypeMatches;
    for (const auto *Cand : ArityMatches) {
      bool AllOk = true;
      for (int i = 0; i < ArgCount; ++i) {
        const TurfType *ParamTy = Cand->Params[i].Type.get();
        const TurfType *ArgTy   = ArgTypes[i].get();
        // OVH-005: see the identical exception in visitFuncCall() above.
        if (ParamTy && ArgTy && !typesCompatible(ArgTy, ParamTy) &&
            !(Cand->IsExtern && isExternStringToPtrCoercion(ArgTy, ParamTy)) &&
            !literalAcquiresType(Node.getArgs()[i].get(), ParamTy)) {
          AllOk = false;
          break;
        }
      }
      if (AllOk)
        TypeMatches.push_back(Cand);
    }

    if (TypeMatches.empty()) {
      std::string ArgTypeStr;
      std::vector<RelatedLocation> Related;
      for (int i = 0; i < ArgCount; ++i) {
        if (i) ArgTypeStr += ", ";
        ArgTypeStr += (ArgTypes[i] ? ArgTypes[i]->getName() : "unknown");
      }
      for (const auto *Cand : ArityMatches)
        Related.push_back({candidateLocation(*Cand),
                           "candidate: " + ModuleName + "::" + Cand->signature(), false});
      reportError(Node.getLoc(), ErrCode::ModuleArityOrType,
                  "No overload of `" + ModuleName + "::" + MethodName +
                      "` takes the argument types (" + ArgTypeStr + ").",
                  Related, copyOutArgHint(ArityMatches, ArgTypes), "");
      setType(&Node, nullptr);
      return;
    }

    //    c. Pick best candidate.
    const ResolverFunctionSymbol *Best = TypeMatches[0];
    if (TypeMatches.size() > 1) {
      for (const auto *Cand : TypeMatches) {
        bool ExactAll = true;
        for (int i = 0; i < ArgCount; ++i) {
          const TurfType *P = Cand->Params[i].Type.get();
          const TurfType *A = ArgTypes[i].get();
          if (P && A && !ranksExact(P, A)) {
            ExactAll = false;
            break;
          }
        }
        if (ExactAll) { Best = Cand; break; }
      }
    }

    // Set ResolvedCallTarget so Codegen can read mangledName() directly
    // without any overload resolution.  We use a shared_ptr with a no-op
    // deleter because the symbol is owned by the ResolverSymbolTable; we
    // just need an owning handle that Codegen can call ->mangledName() on.
    sem::setResolvedCallTarget(Node, std::make_shared<ResolverFunctionSymbol>(*Best));
    // SEM-002 -- see visitVarDecl()'s identical comment (TypeCheckerDecl.cpp).
    checkCallArgsRepresentable(Node.getArgs(), Best->Params, Node.getLoc());
    noteConstructedArgs(Node.getArgs(), Best->Params, 0);
    noteSliceArguments(Node.getArgs(), nullptr, sem::resolvedCallTarget(Node), 0,
                       Node.getLoc()); // E141
    setType(&Node, Best->ReturnType);
    return;
  }

  // ── Struct method call (e.g. u.grow(), a.inc()) ──────────────────────────
  // The base is a variable whose type is a struct. Struct methods are
  // registered in the Resolver's CurrentFileFunctions_ with BaseName
  // "StructName.methodName" (e.g. "User.grow").
  {
    TurfTypePtr BaseTy = getType(Node.getBase());
    bool IsStaticMethod = false;
    if (auto *Var = dynamic_cast<const VariableExprAST *>(Node.getBase())) {
      if (sem::isStructName(*Var) && Symbols()) {
        IsStaticMethod = true;
        BaseTy = Symbols()->LookupType(Var->getName());
      }
    }

    // `arr.length()` on a fixed-size array (int[3], not a struct at all) is
    // a builtin Codegen already special-cases (MethodCallExprAST::codegen(),
    // `if (Method == "length") { if (isArrayType(BaseTy)) ... }`) -- there
    // was never a TypeChecker-side check for it at all; it only ever worked
    // by accident via the old "be permissive" fallback leaving
    // ResolvedCallTarget null and Codegen's special-case bypassing it
    // entirely. Once that fallback started raising a real error for
    // non-struct method calls (see StructMethodNotFoundError's sibling
    // check just below), this legitimate case needed its own explicit,
    // correct handling instead of continuing to rely on silence.
    if (BaseTy && isArrayType(BaseTy.get()) && MethodName == "length" &&
        ArgCount == 0) {
      setType(&Node, TurfInt());
      return;
    }
    // `arr.copy()` (any array: `T[N]`, a `T[]`, a slice expression) -- a
    // new array holding the same elements in storage of its own, so it can
    // be edited without touching `arr`. A `T[]` that may also become
    // a `Slice<T>` (kCopiedView), because a slice's length may
    // only be known at run time; its storage is on the GC heap
    // (MethodCallExprAST::codegen()). It is not a view of `arr`, so neither
    // E144 nor E141 follow it back to `arr` (rootVariable() stops at a call).
    if (BaseTy && isArrayType(BaseTy.get()) && MethodName == "copy" &&
        ArgCount == 0) {
      const auto *ArrTy = static_cast<const ArrayType *>(BaseTy.get());
      setType(&Node, makeArrayType(ArrTy->getElementTypePtr(), ArrayType::kCopiedView));
      return;
    }

    // Unwrap pointer-to-struct (self inside methods). UFCS still sees the
    // receiver as written (tryUFCSOnReceiver()).
    const TurfTypePtr ReceiverTy = BaseTy;
    if (BaseTy && !IsStaticMethod) {
      if (auto *PtrTy = dynamic_cast<const TurfPointerType *>(BaseTy.get()))
        BaseTy = PtrTy->getPointee();
    }
    // Resolve NamedType to TurfStructType
    if (BaseTy) {
      if (auto *NT = dynamic_cast<const NamedType *>(BaseTy.get())) {
        if (Symbols())
          BaseTy = Symbols()->LookupType(NT->getName());
      }
    }
    // Snapshot BaseTy here, BEFORE the bare-name GenericType->TurfStructType
    // lookup just below replaces it with the un-parameterized template type
    // -- this is the last point where BaseTy can still be a genuine
    // `GenericType` carrying real type arguments. The struct-generic-
    // substitution recovery further down (`Subst`) needs exactly this value
    // for a `self`-based call: `self`'s OWN declared/registered type is
    // always `TurfPointerType(GenericType(StructName, Args))` (see the
    // pointer-unwrap just above), never a bare GenericType, so re-deriving
    // it there via a second, independent `getType(Node.getBase())` call (as
    // this used to do) dynamic_casts a POINTER type to GenericType and
    // always fails silently -- `Subst` came back permanently empty for
    // every `self.method(...)` call specifically (an ordinary variable like
    // `b: Box<int>` was never affected: its own type already IS a bare
    // GenericType with no pointer wrapper to strip). This stayed invisible
    // whenever the CALLEE's own parameters happened to independently
    // mention the struct's type parameter (`MethodOwnSubst`, built below
    // from matching the callee's declared param types against the caller's
    // already-concrete arguments, filled the exact same map entries through
    // an unrelated path) -- it only surfaced as a real, user-reachable bug
    // for a generic-struct method whose parameters DON'T mention the
    // struct's type parameter at all (e.g. `fn<T> Box.bar(x: int): int`)
    // called via `self.bar(...)` from a sibling method: both substitution
    // sources came back empty, `CombinedSubst` was empty, the Method-kind
    // instantiation request was never recorded, no clone was ever
    // generated, and Codegen failed with "Internal error: LLVM function
    // '...' not found after successful name resolution" trying to call a
    // function that was never built. Minimal repro:
    // `struct Box<T> { v: T } fn<T> Box.bar(x: int): int { return 0; }
    // fn<T> Box.foo(x: int): int { return self.bar(x); }` -- confirmed to
    // reproduce with a non-generic-struct comparison
    // (`lib/std/json/json.tr`'s `Parser.skip_ws()`, called the identical
    // way from a sibling method, unaffected) ruling out every other
    // explanation first.
    TurfTypePtr UnwrappedGenericBaseTy = BaseTy;
    // Resolve GenericType (e.g. a `Box<int>`-typed variable) to its
    // underlying TurfStructType via the base name -- mirrors the NamedType
    // resolution just above. Without this, calling a method on a generic
    // struct instance (`b.get()` where `b: Box<int>`) fell all the way
    // through to "Non-module, non-struct method call — be permissive" at
    // the bottom of this function, leaving Node.resolvedCallTarget() null.
    // Codegen's MethodCallExprAST::codegen() then silently returned nullptr
    // with NO diagnostic (MangledName stays empty, CalleeF stays null, and
    // the struct-method-call branch just `return nullptr;`), which meant
    // any variable declared from that call's result was never registered
    // in Codegen's symbol table -- surfacing only as a confusing
    // "you're trying to use 'p' before telling me what it is" error the
    // next time that variable was actually referenced somewhere codegen
    // could reach (e.g. inside assert()), nowhere near the real cause.
    if (BaseTy) {
      if (auto *GT = dynamic_cast<const GenericType *>(BaseTy.get())) {
        if (Symbols())
          BaseTy = Symbols()->LookupType(GT->getBaseName());
      }
    }
    // ── Machine transition call (e.g. conn.transition(ConnectionState::X)) ──
    // Checked before the struct-method dynamic_cast just below so a machine
    // receiver never falls through to the permissive "no such method" UFCS
    // fallback with zero diagnostic -- same reasoning as the arr.length()
    // special case above. `transition` is deliberately NOT a reserved word
    // (see TurfMachineType's doc comment, src/sema/Types.h): a machine
    // receiver whose method name ISN'T "transition" falls straight through
    // to ordinary UFCS/struct dispatch below unchanged, so a user's own
    // unrelated `fn transition(...)` still works via UFCS on a non-machine
    // receiver.
    //
    // If an enclosing compare arm narrowed this call's receiver to one
    // specific state (TypeChecker::visitCompare()'s MachineNarrowStack_),
    // the edge is checked statically here instead of deferring to Codegen's
    // runtime switch+panic guard -- see MachineNarrowStack_'s doc comment
    // (src/sema/TypeChecker.h) for exactly which arm shapes qualify.
    if (BaseTy) {
      if (auto *MT = dynamic_cast<const TurfMachineType *>(BaseTy.get())) {
        if (MethodName == "transition") {
          if (ArgCount != 1) {
            reportError(Node.getLoc(), ErrCode::WrongArity,
                        "`transition` takes 1 argument, the target state, and "
                        "this call passes " + std::to_string(ArgCount) + ".",
                        {}, "Pass the state to move to, e.g. `m.transition(State::Next)`.",
                        "");
            setType(&Node, TurfVoid());
            return;
          }

          // The target must resolve to a state of THIS SAME machine type
          // (Color::Red-style ScopeAccess -- ArgTypes[0] is already the
          // TypeChecker-resolved type of that access, see visitScopeAccess()).
          const TurfType *TargetTy = ArgTypes[0].get();
          const auto *TargetMT =
              TargetTy ? dynamic_cast<const TurfMachineType *>(TargetTy) : nullptr;
          const auto *TargetAccess =
              dynamic_cast<const ScopeAccessExprAST *>(Node.getArgs()[0].get());
          const bool SameMachine =
              (TargetMT && TargetMT->getName() == MT->getName()) ||
              (TargetTy && TargetTy->getName() == MT->getName());
          if (SameMachine && !TargetAccess) {
            InvalidTransitionTargetError(
                Node.getLoc(), MT->getName(),
                InvalidTransitionTargetError::NotWrittenAsState{})
                .raise();
            setType(&Node, TurfVoid());
            return;
          }
          if (!TargetMT || TargetMT->getName() != MT->getName()) {
            InvalidTransitionTargetError(
                Node.getLoc(), MT->getName(),
                TargetTy ? TargetTy->getName() : "unknown")
                .raise();
            setType(&Node, TurfVoid());
            return;
          }

          // A transition changes the receiver, like an assignment.
          if (const auto *BaseVar =
                  dynamic_cast<const VariableExprAST *>(Node.getBase())) {
            rejectCaptureWrite(BaseVar, &Node, Node.getLoc());
            if (sem::resolvedSymbol(*BaseVar) && sem::resolvedSymbol(*BaseVar)->IsImmutable) {
              ImmutableAssignmentError(SpanLabels::spanOf(BaseVar, Node.getLoc()), BaseVar->getName())
                  .withRelated(toSourceLocation(sem::resolvedSymbol(*BaseVar)->DeclLoc),
                               "declared immutable here")
                  .withMutableDeclarationFix(
                      toSourceLocation(sem::resolvedSymbol(*BaseVar)->DeclLoc))
                  .raise();
              setType(&Node, TurfVoid());
              return;
            }
          }

          // The innermost frame for this variable decides; any outer frame
          // for it is stale once the value moves inside the inner arm.
          MachineNarrowFrame *Frame = nullptr;
          if (const auto *BaseVar =
                  dynamic_cast<const VariableExprAST *>(Node.getBase())) {
            for (auto It = MachineNarrowStack_.rbegin();
                 It != MachineNarrowStack_.rend(); ++It) {
              if (It->VarName != BaseVar->getName() ||
                  It->MachineName != MT->getName())
                continue;
              if (!Frame)
                Frame = &*It;
              else
                It->Known = false;
            }
          }

          if (Frame && Frame->Known) {
            if (LoopDepth_ > Frame->LoopDepth) {
              Frame->Known = false;
            } else {
              const std::string TargetState = TargetAccess->getVariant();
              if (!MT->hasEdge(Frame->StateName, TargetState)) {
                InvalidTransitionError(SpanLabels::spanOf(TargetAccess, Node.getLoc()), MT->getName(),
                                       Frame->StateName, TargetState)
                    .raise();
                setType(&Node, TurfVoid());
                return;
              }
              sem::setTransitionCompileTimeProven(Node, true);
              if (ControlDepth_ == Frame->Depth)
                Frame->StateName = TargetState;
              else
                Frame->Known = false;
            }
          }

          sem::setMachineTransition(Node, true);
          setType(&Node, TurfVoid());
          return;
        }
      }
    }

    if (BaseTy) {
      if (auto *STy = dynamic_cast<const TurfStructType *>(BaseTy.get())) {
        const std::string &StructName = STy->getName();
        // Struct methods declared in the SAME file are stored in
        // CurrentFileFunctions_ as "User.grow".
        auto Candidates = RST_.lookupCurrentFileFunctions(StructName + "." + MethodName);
        // Struct methods declared in an IMPORTED module (e.g. lib/std/list.tr's
        // `fn<T> List.push(...)`, found via `import list;`) are hoisted into
        // the MODULE registry instead (Resolver::hoistModuleBody() ->
        // registerFunctionSignature() -> registerModuleFunction(), since the
        // module name is non-empty there) -- lookupCurrentFileFunctions()
        // alone can never find them, regardless of struct name/arity/
        // anything else. Without this, EVERY method call on an instance of a
        // struct declared in an imported module (not just generic ones --
        // this is unrelated to the GenericType fix above) silently failed to
        // resolve: Node.resolvedCallTarget() stayed null, and Codegen's
        // MethodCallExprAST::codegen() then silently returned nullptr with
        // no diagnostic. Confirmed via `--emit-llvm`: a whole sequence of
        // `l.push(...)`/`l.pop()`/assert() calls on a `List<int>` imported
        // from lib/std/list.tr vanished ENTIRELY from the generated
        // `main()` body -- not a crash, not a compile error, just silently
        // absent -- while an unconditional `io.printline("list ok")` after
        // them still ran, making the whole test look like it passed.
        for (const auto &Match : RST_.findInModules(StructName + "." + MethodName))
          if (Match.Symbol)
            Candidates.push_back(Match.Symbol);
        // LEC-002: `x.method(...)` on a method its module did not mark `pub`.
        if (!filterVisibleCandidates(Candidates, Node.getLoc(), MethodName, StructName))
          return;
        // Recover the struct's own generic-parameter substitution (e.g.
        // `l: List<int>` => T=int) BEFORE picking a candidate, not just
        // after, so it can be used to check ARGUMENT type compatibility
        // too, not only the return type. See the (moved-down, unchanged)
        // doc comment below Subst's use for the full story on why this
        // scan-the-fields recovery technique is needed at all.
        std::unordered_map<std::string, TurfTypePtr> Subst;
        const auto *ReceiverGT = dynamic_cast<const GenericType *>(UnwrappedGenericBaseTy.get());
        if (ReceiverGT)
          Subst = TypeWalk::structTypeArgSubst(*STy, ReceiverGT->getTypeArgs(),
                                               isRegisteredTypeName);
        // Which of the method's type parameters stand for the struct's:
        // TypeWalk::methodStructParamSlots(), the rule Monomorphize's
        // cloneAndSubstituteSelfBound() also types `self` by (issue #399). A
        // method that names every one binds them by name; one that does not
        // (`fn<U> Wrap.pick(other: U)` on a `Wrap<int>`) binds its leading
        // ones by position, U to int. A method with fewer parameters than its
        // struct keeps the struct's own names for the rest.
        auto SubstFor = [&](const ResolverFunctionSymbol *C) {
          const auto &StructParams = STy->getTypeParams();
          if (!ReceiverGT || StructParams.empty())
            return Subst;
          const auto &Args = ReceiverGT->getTypeArgs();
          std::unordered_map<std::string, TurfTypePtr> Bound;
          if (C->TypeParams.size() < StructParams.size())
            Bound = Subst;
          const auto Slots = TypeWalk::methodStructParamSlots(StructParams, C->TypeParams);
          for (size_t J = 0; J < Slots.size() && J < Args.size(); ++J)
            if (Slots[J] < C->TypeParams.size())
              Bound[C->TypeParams[Slots[J]]] = Args[J];
          return Bound;
        };

        // Arity: struct methods have `self` as first param, user args = arity - 1 (unless static)
        int ExpectedArity = IsStaticMethod ? ArgCount : (ArgCount + 1);
        // A '.' call passes the receiver as `self`, so only a candidate that
        // takes one can match it (the parser keeps a struct method's leading
        // `self` and `static` in lockstep). Matching on the count alone let
        // `mu.square()` reach a `static` `square(x: int)`: the receiver
        // counted as `x`, and Codegen built a call passing a pointer as an
        // int (an internal compiler error; found by turf-fuzz's sanitized
        // tier 0).
        auto TakesSelf = [](const ResolverFunctionSymbol *C) {
          return !C->Params.empty() && C->Params[0].Name == "self";
        };
        std::vector<const ResolverFunctionSymbol *> ArityMatches;
        for (const auto *C : Candidates)
          if (C->arity() == ExpectedArity && (IsStaticMethod || TakesSelf(C)))
            ArityMatches.push_back(C);

        // Argument type compatibility -- previously MISSING entirely for
        // struct methods (unlike the module-call path above, which already
        // filters candidates by typesCompatible()). Concretely confirmed:
        // `l.push("hello")` on a `List<int>` compiled clean and, at
        // runtime, read the string's raw pointer bits back as an `int` on
        // the next `pop()` -- a genuine type-safety hole, not just a
        // missing diagnostic, because `push(item: T)`'s declared param type
        // is the generic placeholder T (type-erased to a bare 64-bit slot
        // at the struct-method level), which trivially "matched" any
        // argument type with no check at all. Each candidate's param types
        // are substituted through Subst (T -> int, from the base's own
        // `List<int>` instantiation) before comparing, exactly mirroring
        // how the return type is substituted below.
        std::vector<const ResolverFunctionSymbol *> TypeMatches;
        for (const auto *C : ArityMatches) {
          bool AllOk = true;
          int ParamOffset = IsStaticMethod ? 0 : 1; // skip 'self'
          const auto CSubst = SubstFor(C);
          for (int i = 0; i < ArgCount; ++i) {
            TurfTypePtr ParamTy = C->Params[i + ParamOffset].Type;
            if (!CSubst.empty())
              ParamTy = substituteReturnType(ParamTy, CSubst);
            // OVH-005: see the identical exception in visitFuncCall() above.
            if (ParamTy && ArgTypes[i] && !typesCompatible(ArgTypes[i].get(), ParamTy.get()) &&
                !literalAcquiresType(Node.getArgs()[i].get(), ParamTy.get())) {
              AllOk = false;
              break;
            }
          }
          if (AllOk)
            TypeMatches.push_back(C);
        }

        if (!ArityMatches.empty() && TypeMatches.empty()) {
          // Tier 1 (bound methods) is exhausted with zero matches for this
          // exact call -- right types don't exist for this arity. Try tier
          // 2 (UFCS) before reporting this as an error (RFC §5.2's tiering:
          // "this tier is exhausted in full before falling through").
          if (tryUFCSOnReceiver(Node, ReceiverTy, BaseTy, ArgTypes))
            return;

          // Method name and argument COUNT are both right, but no overload's
          // parameter types accept what was actually passed -- e.g.
          // List<int>.push("hello"). Distinct from "wrong number of
          // arguments" (WrongArityError, used below when Candidates aren't
          // even arity-compatible) and from "no method by this name"
          // (StructMethodNotFoundError).
          std::string ArgTypeStr;
          std::vector<RelatedLocation> Related;
          for (int i = 0; i < ArgCount; ++i) {
            if (i) ArgTypeStr += ", ";
            ArgTypeStr += (ArgTypes[i] ? ArgTypes[i]->getName() : "unknown");
          }
          for (const auto *Cand : ArityMatches)
            Related.push_back({candidateLocation(*Cand),
                               "candidate: " + Cand->signature(), false});
          reportError(Node.getLoc(), ErrCode::ArgumentType,
                      "No overload of `" + StructName + "." + MethodName +
                          "` takes the argument types (" + ArgTypeStr + ").",
                      Related, copyOutArgHint(ArityMatches, ArgTypes), "");
          setType(&Node, nullptr);
          return;
        }

        if (!TypeMatches.empty()) {
          const ResolverFunctionSymbol *Best = TypeMatches[0];
          if (hasOmittedLambda(Node.getArgs())) {
            const size_t Offset = IsStaticMethod ? 0 : 1;
            const int Chosen = chooseForLambdaArguments(
                TypeMatches.size(), ArgTypes,
                [&](size_t K, size_t I) {
                  return substituteReturnType(TypeMatches[K]->Params[I + Offset].Type,
                                              SubstFor(TypeMatches[K]));
                },
                [&](size_t K) { return TypeMatches[K]; },
                TypeIdentity::bareName(StructName) + "." + MethodName,
                Node.getLoc());
            if (Chosen >= 0)
              Best = TypeMatches[Chosen];
            if (Chosen < 0 ||
                !settleLambdaArguments(Node.getArgs(), Best->Params, Offset, SubstFor(Best),
                                       ArgTypes, TypeIdentity::bareName(StructName) + "." + MethodName)) {
              setType(&Node, nullptr);
              return;
            }
          }
          Subst = SubstFor(Best);
          sem::setResolvedCallTarget(Node, std::make_shared<ResolverFunctionSymbol>(*Best));
          // SEM-002 -- see visitVarDecl()'s identical comment
          // (TypeCheckerDecl.cpp). Same ParamOffset (skip 'self' for an
          // instance method) as the type-compatibility filter just above.
          checkCallArgsRepresentable(Node.getArgs(), Best->Params, Node.getLoc(),
                                     IsStaticMethod ? 0 : 1);
          noteConstructedArgs(Node.getArgs(), Best->Params, IsStaticMethod ? 0 : 1,
                              &Subst);
          noteSliceArguments(Node.getArgs(), nullptr, sem::resolvedCallTarget(Node),
                             IsStaticMethod ? 0 : 1, Node.getLoc()); // E141

          // Calling a method that mutates self through an immutable
          // variable was previously silently allowed -- direct field
          // assignment (`c.val = 5;`) already correctly raises
          // ImmutableAssignmentError, but `c.bump()` (where `bump()`
          // internally does `self.val += 1`) bypassed it entirely, since
          // this check simply didn't exist for method calls. See
          // ResolverFunctionSymbol::MutatesSelf's doc comment in
          // ResolverSymbolTable.h for how that's computed and why it's
          // conservative in the direction of never producing a false
          // positive here (a genuinely read-only method can never be
          // wrongly rejected).
          // MutatesSelf is the method's own body; the symbol table also knows
          // the methods that only reach a mutation through `self.m()` calls.
          if (!IsStaticMethod &&
              (Best->MutatesSelf || RST_.mutatesSelfTransitively(Best->Decl))) {
            // LEC-006: `outer[0].push(5)` mutates the copy `outer[0]`
            // returned, so the change vanishes. Not for a pointer-valued
            // receiver (`List<Node*>`'s `nodes[0].bump()` writes through it).
            // "Mutates self" is the same answer the immutable-variable check
            // just below uses: an assignment in the method's own body that
            // lands in self's value storage (ResolverCore.cpp's
            // MutatesSelfField), or a chain of `self.m()` calls reaching one.
            // It does NOT see a mutating call on a value FIELD
            // (`self.inner.bump()`), or aliasing.
            rejectOperatorTemporaryWrite(
                Node.getBase(), Node.getLoc(),
                "I cannot call `" + MethodName + "` on what an `operator[]` "
                "read returned: it changes its receiver, and the receiver is a "
                "copy, so the change would be lost.",
                /*PlaceIsStoreTarget=*/false);
            if (auto *BaseVarForImmut =
                    dynamic_cast<const VariableExprAST *>(Node.getBase())) {
              rejectCaptureWrite(BaseVarForImmut, &Node, Node.getLoc());
              if (sem::resolvedSymbol(*BaseVarForImmut) &&
                  sem::resolvedSymbol(*BaseVarForImmut)->IsImmutable) {
#ifndef TYPECHECKER_NO_ERRORS
                ImmutableAssignmentError(SpanLabels::spanOf(BaseVarForImmut, Node.getLoc()), BaseVarForImmut->getName())
                    .withRelated(
                        toSourceLocation(sem::resolvedSymbol(*BaseVarForImmut)->DeclLoc),
                        "declared immutable here")
                    .withMutableDeclarationFix(toSourceLocation(
                        sem::resolvedSymbol(*BaseVarForImmut)->DeclLoc))
                    .raise();
#else
                throw std::runtime_error("ImmutableAssignmentError: " +
                                         BaseVarForImmut->getName());
#endif
              }
            }
          } else if (!IsStaticMethod && Best->Decl) {
            // A method can also change self through a slice of one of its
            // array fields (`fill(self.data[..], 0)`, or a local view of
            // it) -- something MutatesSelf's direct scan can't see, and that
            // needs the method body's calls resolved. Deferred to
            // checkSliceWrites() with the E141 checks.
            if (auto *BaseVarForImmut =
                    dynamic_cast<const VariableExprAST *>(Node.getBase()))
              if (sem::resolvedSymbol(*BaseVarForImmut) &&
                  sem::resolvedSymbol(*BaseVarForImmut)->IsImmutable)
                PendingSelfSliceWrites_.push_back(
                    {Node.getLoc(), sem::resolvedSymbol(*BaseVarForImmut).get(),
                     BaseVarForImmut->getName(), sem::resolvedCallTarget(Node), 0});
          }

          // If the ORIGINAL (pre-struct-resolution) base type was a
          // GenericType (e.g. `l: List<int>`, T=int), substitute that
          // concrete type into the method's declared return type wherever
          // it mentions the struct's own type parameter -- e.g.
          // `fn<T> List.pop(): T` must report `int`, not the literal
          // TurfGenericParamType("T"), the same call-site-inference gap
          // fixed for free functions in visitFuncCall() (see
          // TypeWalk::unify()/substituteReturnType() above), but
          // via a different substitution SOURCE: a struct method's `self`
          // parameter is declared as a bare `StructName*` with no type
          // arguments of its own (see ParseFuncDef's self-parameter
          // construction), so there is nothing to unify against in
          // Best->Params the way a free function's own parameter list would
          // give us -- the concrete type argument only exists on the BASE
          // EXPRESSION's type. Since TurfStructType doesn't record its own
          // declared type-parameter NAMES, they're recovered above (Subst)
          // by scanning the struct's fields for NamedType occurrences that
          // don't resolve to any known struct/enum (through pointer/array
          // wrapping) in declaration order and pairing each distinct name
          // found with GT's type args positionally.
          //
          // TurfGenericParamType, as of OVH-006 -- Resolver::visitStructDecl()
          // now re-registers Symbols()'s TurfStructType for this
          // struct with the same substituted field list it writes onto the
          // AST node, so the Scan below hits the `GP` branch directly for an
          // ordinary generic struct field. (Before that fix, the registered
          // type was a SEPARATE object, built once at PARSE time directly
          // from the as-parsed Fields and never updated, so its fields were
          // permanently stuck as NamedType("T") -- the `NT` branch below,
          // which survives as a defensive fallback, used to be the one that
          // actually fired; see OVH-006's change record for the live bug
          // that produced and the fix.) Positional pairing (declaration
          // order, first-occurrence-per-name) is exact for every generic
          // struct in this language's stdlib today (all single-type-
          // parameter), though not fully general for a hypothetical
          // multi-parameter struct whose fields don't happen to mention
          // every parameter in declaration order.
          // TYPE-002 (S14a): a method generic IN ITS OWN RIGHT
          // (`fn<T> Box.echo(x: T): T`) needs a SEPARATE substitution from
          // Subst above -- Subst only ever recovers the STRUCT's own
          // generic parameter(s) from the receiver's GenericType (empty
          // for a non-generic struct like Box). This unifies the METHOD's
          // OWN parameter types (already TurfGenericParamType-typed, as the
          // Resolver records every fn<T> declaration's signature, struct-
          // bound or not -- Resolver::resolveWritten()) against the
          // ACTUAL call arguments, exactly mirroring how visitFuncCall()
          // does this for an ordinary free function. Disclosed live in
          // S12b as a gap this session closes: `b.echo(42)` where
          // `b: Box` (not `Box<...>`) previously fell straight through to
          // the plain `setType(&Node, Best->ReturnType)` path below with
          // NO substitution at all, reporting the call's type as the
          // literal, un-substituted TurfGenericParamType("T") instead of
          // `int` -- a real type-checking gap, not just a monomorphization
          // one.
          std::unordered_map<std::string, TurfTypePtr> MethodOwnSubst;
          {
            int ParamOffset = IsStaticMethod ? 0 : 1;
            std::vector<TurfTypePtr> Patterns;
            for (int i = 0; i < ArgCount; ++i) {
              Patterns.push_back(Best->Params[i + ParamOffset].Type);
              TypeWalk::unify(Patterns.back(), ArgTypes[i], MethodOwnSubst);
            }
            if (!checkConsistentTypeArguments(Patterns, ArgTypes, MethodName,
                                              Node.getLoc())) {
              setType(&Node, nullptr);
              return;
            }
            // LG-4: a type parameter of the method's own that only its
            // return type mentions (`fn<U> Plain.make(): U`) comes from the
            // type the result goes into. The struct's come from the receiver.
            TypeWalk::SubstMap Known = Subst;
            Known.insert(MethodOwnSubst.begin(), MethodOwnSubst.end());
            // A method takes no written type arguments (E148), so the
            // hint shows only the annotated declaration.
            const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase());
            if (!bindFromExpectedResult(*Best, STy->getTypeParams(), ExpectedResult,
                                        MethodName, Node.getLoc(), Known,
                                        (BaseVar ? BaseVar->getName() : std::string("x")) +
                                            "." + MethodName,
                                        /*CanWrite=*/false)) {
              setType(&Node, nullptr);
              return;
            }
            for (auto &KV : Known)
              if (!Subst.count(KV.first))
                MethodOwnSubst.insert(KV);
          }
          checkSliceTypeArguments(MethodOwnSubst, MethodName, Node.getLoc()); // E140

          std::unordered_map<std::string, TurfTypePtr> CombinedSubst = Subst;
          for (const auto &KV : MethodOwnSubst)
            CombinedSubst.insert(KV);

          if (!CombinedSubst.empty()) {
            // TYPE-002 (S11b): persist onto the node -- see
            // MethodCallExprAST::GenericSubstitution's doc comment
            // (ASTAccess.h).
            sem::setGenericSubstitution(Node, CombinedSubst);
            // Report-only: feed the (opt-in) collector, a no-op when null.
            if (MonoCollector_) {
              // UnwrappedGenericBaseTy, not a fresh getType(Node.getBase())
              // -- see that variable's own doc comment above (where BaseTy
              // is unwrapped from self's pointer type) for why a second,
              // independent re-fetch here used to silently miss a `self`-
              // based call's real GenericType too, which -- for a callee
              // whose own parameters don't separately reintroduce the
              // struct's type parameter -- meant this whole request never
              // got recorded even once CombinedSubst above was fixed to be
              // non-empty.
              if (auto *BaseGT = dynamic_cast<const GenericType *>(
                      UnwrappedGenericBaseTy.get())) {
                // Existing case (S12b/S13a): the RECEIVER's struct is
                // itself generic. Two requests, not one: the RECEIVER's
                // struct instantiation (e.g. List<int> itself must exist)
                // and the specific method being called on it (e.g.
                // List.push<int>) -- methods land before struct layout
                // does, so both are worth recording now. TypeArgs is
                // re-derived from the base expression's GenericType rather
                // than threaded out of the `if (auto *GT = ...)` scope
                // above it went out of scope in -- cheap, and keeps this
                // addition from having to restructure already-working code.
                //
                // TYPE-002 (S14a): only recorded when FULLY CONCRETE --
                // found live: a generic function's own body calling a
                // method on a `List<T>`-typed value (T the FUNCTION's own,
                // still-open type parameter) hits this same code path
                // during the TEMPLATE's own un-substituted type-check,
                // recording a bogus "List<T>"/"List.push<T>" request
                // otherwise -- see isFullyConcreteType()'s own doc comment
                // (TypeCheckerInternal.h) for the identical free-function
                // bug this mirrors.
                std::vector<TurfTypePtr> TypeArgsCopy = BaseGT->getTypeArgs();
                bool AllConcrete = true;
                for (const auto &A : TypeArgsCopy)
                  if (!isFullyConcreteType(A.get())) { AllConcrete = false; break; }
                if (AllConcrete) {
                  MonoCollector_->record({Monomorphize::InstantiationKind::Struct,
                                         BaseGT->getBaseName(),
                                         TypeIdentity::owningModule(BaseGT->getBaseName()),
                                         TypeArgsCopy, Node.getLoc()},
                                        &Node);

                  // TYPE-002 (S15/D6): the METHOD-kind request's TypeArgs
                  // must be positioned to match Best->TypeParams -- exactly
                  // how Monomorphize.cpp's drainMethodRequests()/
                  // cloneAndSubstituteSelfBound() pairs them against
                  // Template->getTypeParams() at drain time -- not just the
                  // RECEIVER's own struct type arguments. A method that
                  // declares type parameters of its own IN ADDITION to
                  // redeclaring the struct's (`fn<T, U> Wrap.pick(other: U):
                  // U`) has MORE TypeParams than the struct alone provides;
                  // using TypeArgsCopy verbatim there silently dropped every
                  // extra one (U stayed an un-substituted
                  // TurfGenericParamType, tripping INV-GEN-1's assertion at
                  // drain time -- see the change record's D6 entry). Falls
                  // back to the struct-only TypeArgsCopy when TypeParams
                  // doesn't name anything beyond what BaseGT already
                  // provides (the common case, unchanged behaviour) or if
                  // CombinedSubst is somehow missing a name (defensive; the
                  // struct/method Subst maps built above are the ONLY
                  // sources CombinedSubst is assembled from, so every name
                  // in Best->TypeParams is expected to be present).
                  std::vector<TurfTypePtr> MethodTypeArgs = TypeArgsCopy;
                  // `>=`, not `>`: a method with exactly as many
                  // parameters as its struct may list them in another order
                  // (`fn<V, K> M.f` on `M<K, V>`), and the clone pairs these
                  // with ITS order, not the struct's (issue #399).
                  if (Best->TypeParams.size() >= TypeArgsCopy.size()) {
                    std::vector<TurfTypePtr> Extended;
                    Extended.reserve(Best->TypeParams.size());
                    bool AllFound = true;
                    for (const auto &Name : Best->TypeParams) {
                      auto It = CombinedSubst.find(Name);
                      if (It == CombinedSubst.end()) { AllFound = false; break; }
                      Extended.push_back(It->second);
                    }
                    if (AllFound)
                      MethodTypeArgs = std::move(Extended);
                  }
                  bool MethodArgsConcrete = true;
                  for (const auto &A : MethodTypeArgs)
                    if (!isFullyConcreteType(A.get())) { MethodArgsConcrete = false; break; }
                  if (MethodArgsConcrete)
                    MonoCollector_->record({Monomorphize::InstantiationKind::Method,
                                           StructName + "." + MethodName,
                                           Best->SourceModule, std::move(MethodTypeArgs),
                                           Node.getLoc(), Best->Decl},
                                          &Node);
                }
              } else if (!MethodOwnSubst.empty()) {
                // New case (S14a): the receiver ISN'T a GenericType (Box
                // isn't generic), but the METHOD has its own type
                // parameters -- record using the METHOD's OWN ordered
                // TypeArgs (TypeWalk::collectParamOrder() recovers
                // declaration order the same way visitFuncCall() does for
                // an ordinary free function). No Struct-kind request: Box
                // itself needs no per-instantiation layout, only its
                // method does. Same concreteness gate as above, same reason.
                std::vector<std::string> Order;
                int ParamOffset = IsStaticMethod ? 0 : 1;
                for (int i = 0; i < ArgCount; ++i)
                  TypeWalk::collectParamOrder(Best->Params[i + ParamOffset].Type, Order);
                std::vector<TurfTypePtr> TypeArgs = orderedTypeArgs(Best->TypeParams, Order, MethodOwnSubst);
                bool AllConcrete = true;
                for (const auto &A : TypeArgs)
                  if (!isFullyConcreteType(A.get())) { AllConcrete = false; break; }
                if (AllConcrete) {
                  MonoCollector_->record({Monomorphize::InstantiationKind::Method,
                                         StructName + "." + MethodName,
                                         Best->SourceModule, std::move(TypeArgs),
                                         Node.getLoc(), Best->Decl},
                                        &Node);
                }
              }
            }
            setType(&Node, substituteReturnType(Best->ReturnType, CombinedSubst));
            return;
          }

          setType(&Node, Best->ReturnType);
          return;
        }

        // No overload matched -- tier 1 (bound methods) is exhausted with
        // zero matches (whether because the method name doesn't exist at
        // all, or exists but not at this arity). Try tier 2 (UFCS) before
        // reporting either error.
        if (tryUFCSOnReceiver(Node, ReceiverTy, BaseTy, ArgTypes))
          return;

        // Distinguish "this method doesn't exist on
        // this struct at all" from "it exists, but not with this many
        // arguments" -- see StructMethodNotFoundError's doc comment in
        // Errors.h for why this used to be silently permissive (both
        // TypeChecker AND Codegen), letting a call like
        // `l.nonexistentMethod(5)` vanish from the compiled program with
        // zero diagnostic anywhere.
        if (Candidates.empty()) {
          RankedSuggestions Suggestions;
          std::string Prefix = StructName + ".";
          std::vector<std::string> AllNames = RST_.getAllCurrentFileFunctionNames();
          std::vector<std::string> ModuleNames = RST_.getAllModuleFunctionNames();
          AllNames.insert(AllNames.end(), ModuleNames.begin(), ModuleNames.end());
          std::vector<std::string> BareMethodNames;
          for (const auto &N : AllNames)
            if (N.size() > Prefix.size() && N.compare(0, Prefix.size(), Prefix) == 0)
              BareMethodNames.push_back(N.substr(Prefix.size()));
          Suggestions.Local =
              SuggestionIndex::suggestVisible(MethodName, BareMethodNames);
          // The receiver's declaration goes to the SLM as its own field: the
          // methods a struct has are written outside it, but its fields are
          // what a method body may use, and the model cannot see them if the
          // struct is declared outside its code window.
          StructMethodNotFoundError(
              Node.getNameLoc(), StructName, MethodName, Suggestions,
              RST_.isTypeVisibleUnqualified(CurrentModule_, StructName))
              .withReceiverDecl(describeStruct(BaseTy.get()))
              .raise();
        } else if (!IsStaticMethod && [&] {
          // This '.' call expected every candidate's arity to be
          // ArgCount + 1 (an implicit self, see ExpectedArity above), and
          // NONE matched -- check whether every candidate's REAL declared
          // arity instead equals the raw argument count exactly, i.e. each
          // one would have matched perfectly if self weren't being assumed
          // at all. That's not "wrong number of arguments", it's a true
          // static method (no self parameter) reached through an instance
          // with '.' -- see StaticMethodCalledOnInstanceError's doc
          // comment for why the generic WrongArityError below is actively
          // self-contradictory for this specific case.
          // Whatever the argument count: every candidate is static.
          for (const auto *C : Candidates)
            if (TakesSelf(C)) return false;
          return true;
        }()) {
          StaticMethodCalledOnInstanceError Err(Node.getLoc(), StructName,
                                                MethodName);
          // The hint's `Struct::method(...)` replaces `receiver.method`. Only
          // when the receiver is a plain variable (nothing to evaluate, so
          // dropping it changes nothing) and the struct is a bare name in this
          // file (a module-qualified identity is not the spelling to write).
          const auto *RecvVar =
              dynamic_cast<const VariableExprAST *>(Node.getBase());
          const bool BareStruct =
              !StructName.empty() &&
              std::all_of(StructName.begin(), StructName.end(), [](char C) {
                return std::isalnum(static_cast<unsigned char>(C)) || C == '_';
              });
          if (RecvVar && BareStruct)
            Err.withDeterministicFix(
                RecvVar->getName() + "." + MethodName,
                StructName + "::" + MethodName,
                "`" + MethodName + "` is `static`, so it has no `self`: call it "
                "on the struct, `" + StructName + "::" + MethodName +
                    "(...)`, not through an instance.");
          Err.raise();
        } else {
          // Unlike module functions (whose BaseName is the bare method
          // name, with the module qualifier added by the import), a struct
          // method's own BaseName is already "StructName.methodName" (see
          // registerFunctionSignature() -- FuncDefExprAST::getName() for
          // `fn<T> List.push(...)` IS "List.push"), so signature() already
          // includes it. Prepending StructName again here previously
          // produced "List.List.push(...)".
          std::vector<std::string> KnownSigs;
          std::vector<RelatedLocation> Related;
          for (const auto *Cand : Candidates) {
            KnownSigs.push_back(Cand->signature());
            Related.push_back({candidateLocation(*Cand),
                               "candidate: " + Cand->signature(), false});
          }
          auto Err = WrongArityError(Node.getLoc(), StructName + "." + MethodName,
                                     ArgCount, KnownSigs);
          for (const auto &R : Related)
            Err.withRelated(R);
          std::vector<std::vector<std::string>> Params;
          for (const auto *Cand : Candidates)
            addOverloadParams(*Cand, Params);
          for (const auto &Alt : CompilerFixes::arityAlternatives(
                   StructName + "." + MethodName, Node.ArgSpans, Params,
                   anyName))
            Err.withFixAlternative(Alt);
          Err.raise();
        }
        setType(&Node, nullptr);
        return;
      }
      // BaseTy resolved to something real, but it's not a struct at all
      // (e.g. `x.foo()` where x: int, or a string, or a pointer to a
      // non-struct). Primitives have NO bound-method mechanism whatsoever
      // (STRING_UFCS_OPERATOR_CHAR_RFC.md §5.1) -- UFCS is the ONLY way
      // dot-call syntax can ever work on them, so this is the primary UFCS
      // entry point for primitive receivers, not just a struct-side
      // fallback. Previously fell all the way through to Codegen's
      // `MethodCallExprAST::codegen()`, which calls
      // `llvm::report_fatal_error("Internal error: method call on
      // unsupported type. This is a compiler bug.")` -- an abrupt process
      // abort (SIGABRT) reachable from ordinary, plausible user code (a
      // typo'd method call on a non-struct value), not an actual internal
      // invariant violation. Confirmed via `x.foo()` on an int, a string,
      // and an `int*`.
      std::vector<const ResolverFunctionSymbol *> NamedCandidates;
      if (tryUFCSOnReceiver(Node, ReceiverTy, BaseTy, ArgTypes, &NamedCandidates))
        return;
      // FREEZE §6.1: whether `T` has this method is known only per
      // instantiation; the clone's re-check resolves it. Its result is
      // left open here.
      if (isOpenTypeParam(BaseTy.get()) ||
          (BaseTy->isReference() &&
           isOpenTypeParam(static_cast<const TurfPointerType *>(BaseTy.get())
                               ->getPointee().get()))) {
        setType(&Node, isOpenTypeParam(BaseTy.get())
                           ? BaseTy
                           : static_cast<const TurfPointerType *>(BaseTy.get())->getPointee());
        return;
      }
      if (NamedCandidates.empty() && BaseTy->isArray()) {
        // An array is not a struct, but it does have two built-ins (handled
        // above, only with no arguments) -- say so instead of "only struct
        // instances have methods", which `a.length()` itself contradicts.
        const bool IsBuiltinName = MethodName == "length" || MethodName == "copy";
        reportError(Node.getLoc(), ErrCode::MethodOnNonStruct,
                    IsBuiltinName
                        ? "`" + MethodName + "()` on an array takes no "
                          "arguments, and this call passes " +
                              std::to_string(ArgCount) + "."
                        : "An array has no method `" + MethodName + "`.",
                    {},
                    IsBuiltinName
                        ? "Call `" + MethodName + "()` with no arguments" +
                              (MethodName == "copy"
                                   ? std::string(". To copy some of the elements, slice "
                                                 "first: `arr[1..3].copy()`.")
                                   : std::string("."))
                        : "Use one of the 2 methods of `" + BaseTy->getName() +
                              "`, `length()` and `copy()`, and slice first for some "
                              "of its elements: `arr[1..3].copy()`.",
                    "");
      } else if (NamedCandidates.empty()) {
        reportError(Node.getLoc(), ErrCode::MethodOnNonStruct,
                    "I cannot call the method `" + MethodName + "` on " +
                        SpanLabels::aType(ReceiverTy) + ": only a struct has methods.",
                    {}, "Call a function that takes " + SpanLabels::aType(ReceiverTy) +
                        " instead, or check the spelling and the import.",
                    "");
      } else {
        // A function named MethodName exists and IS visible for UFCS --
        // it just doesn't accept THIS receiver (wrong type -- UFCS's
        // receiver match is exact, no coercion, see tryUFCSFallback()'s
        // doc comment -- or wrong arity). Previously this fell into the
        // exact same "only struct instances have methods" message as
        // "no function by this name exists anywhere", which reads as
        // "primitives can never use UFCS at all" -- false, and the
        // opposite of what a near-miss like this actually means.
        std::vector<RelatedLocation> Related;
        for (const auto *Cand : NamedCandidates)
          Related.push_back({candidateLocation(*Cand),
                             "candidate: " + Cand->signature(), false});
        reportError(Node.getLoc(), ErrCode::ArgumentType,
                    "No visible `" + MethodName + "` takes " +
                        SpanLabels::aType(ReceiverTy) + " as its receiver: a call "
                        "with `.` matches the receiver's type exactly and never "
                        "converts it.",
                    Related,
                    "Convert the receiver with `to` before the call, or change "
                        "the type of the first parameter of `" + MethodName + "`.",
                    "");
      }
      setType(&Node, nullptr);
      return;
    }
  }
  // BaseTy itself is null here: the base expression has no type, because
  // something it names failed to resolve or type-check (an unknown variable,
  // a field whose declared type does not exist) and was reported where it is
  // written. Only when nothing was reported is the missing type the
  // compiler's own fault, and E121 keeps that from reaching Codegen's
  // fatal-error fallback with no diagnostic at all.
  //
  // A base reached through a template's open type parameter (`a.f.get()`
  // with `a: T`) has no type in the template on purpose: whether `T` has
  // the field `f` is checked per instantiation (FREEZE §6.1), and
  // visitFieldAccess() leaves the field's type open. The call is left open
  // the same way (turf-fuzz #34); the clone's own check reports a real
  // error.
  for (const ExprAST *E = Node.getBase(); E;) {
    TurfTypePtr ET = getType(E);
    if (ET && (isOpenTypeParam(ET.get()) ||
               (ET->isReference() &&
                isOpenTypeParam(static_cast<const TurfPointerType *>(ET.get())
                                    ->getPointee().get())))) {
      setType(&Node, nullptr);
      return;
    }
    if (ET)
      break; // a concrete type on the way: the gap is not the template's
    if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E))
      E = FA->getBase();
    else if (const auto *MC = dynamic_cast<const MethodCallExprAST *>(E))
      E = MC->getBase();
    else if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(E))
      E = AA->getBase();
    else
      break;
  }
  if (!DiagnosticEngine::hasErrors())
    reportError(Node.getLoc(), ErrCode::InternalCompilerError,
                "I could not work out the type of the expression before `." +
                    MethodName + "`. This is a compiler bug.",
                {}, "Report it at https://github.com/turf-lang/turf-lang/issues with "
                    "this program.");
  setType(&Node, nullptr);
}


// ─── Structs & field access ───────────────────────────────────────────────────

// The type a struct's field has for ONE instantiation of that struct.
//
// Substitutes the struct's own generic type parameter(s) into the field's
// declared type -- e.g. `data: T*` on a List<Entry>-typed base must report
// `Entry*`, not the bare, unsubstituted `T*`. Mirrors visitMethodCall()'s
// identical Subst-recovery technique (scan every field for a
// TurfGenericParamType/NamedType name -- see that function's own doc comment
// for why the NamedType branch is a defensive fallback, not the common case,
// since OVH-006). Without this, `someList.data[0].value`'s type came back as
// the generic placeholder instead of the real field type, and something
// depending on the real type downstream (e.g. `printline`'s overload pick)
// silently chose the wrong one instead of erroring -- confirmed live: printed
// a raw pointer bit pattern as a number instead of the actual string. Reuses
// the same substituteReturnType() helper visitMethodCall() already uses for
// return types. Then resolves a NamedType field type to the real registered
// type, so chained access (a.b.c) and nested patterns propagate.
//
// Extracted from visitFieldAccess() for LEC-003: a struct pattern reads the
// same fields and must see exactly the types `p.field` would, or
// `matches Pair { a, b }` over a `Pair<int, string>` would bind `a` as the
// bare `T`.
TurfTypePtr TypeChecker::instantiatedFieldType(
    const TurfStructType &STy, const std::vector<TurfTypePtr> &GenericTypeArgs,
    TurfTypePtr FieldTy) {
  if (FieldTy && !GenericTypeArgs.empty()) {
    std::unordered_map<std::string, TurfTypePtr> Subst =
        TypeWalk::structTypeArgSubst(STy, GenericTypeArgs, isRegisteredTypeName);
    if (!Subst.empty())
      FieldTy = substituteReturnType(FieldTy, Subst);
  }

  if (FieldTy) {
    if (auto *NT = dynamic_cast<const NamedType *>(FieldTy.get())) {
      if (Symbols()) {
        if (auto R = Symbols()->LookupType(NT->getName()))
          FieldTy = R;
      }
    }
  }
  return FieldTy;
}


void TypeChecker::visitFieldAccess(FieldAccessExprAST &Node) {
  if (Node.getBase()) {
    const_cast<ExprAST *>(Node.getBase())->accept(*this);
    rejectUninstantiatedReceiver(Node.getBase());
  }

#ifndef TYPECHECKER_NO_ERRORS
  // Resolve the base type and look up the field.
  // Symbols() is only available in the full build (not unit tests).
  TurfTypePtr BaseTy = getType(Node.getBase());

  // `unsafe { }` gate (issue #238): field/member access through a raw
  // ptr/T* base is the closest proxy this language has for a "dereference"
  // -- there's no explicit deref operator (see AddressOfExprAST's history)
  // -- so this is where that third gated "use" (declaration, cast,
  // dereference) is enforced. A `&T` base is exempt (isRawPointer()
  // already excludes it) -- auto-deref through a safe reference is always
  // allowed, the whole point of `&T`. `self` is ALSO exempt here even
  // though its synthesized type is still a raw TurfPointerType (ParserDecl.cpp's
  // implicit-self-param construction, unchanged by this issue -- `self` is
  // always non-null by construction, but retyping it to `&StructName`
  // wholesale risks disturbing method-mangled-name/dynamic_cast assumptions
  // across a huge amount of already-tested code for no behavioral gain).
  // `self` is a reserved keyword token (TOK_SELF, Lexer.h) -- a user can
  // never declare their own variable literally named "self" -- so a
  // VariableExprAST base named "self" unambiguously IS the method
  // receiver, not a name collision to worry about.
  bool IsSelfBase = false;
  if (const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase()))
    IsSelfBase = BaseVar->getName() == "self";
  if (!IsSelfBase)
    checkUnsafeGate(BaseTy.get(), Node.getLoc(), &Node);

  rejectNullableNonVariableUse(Node.getBase(), BaseTy.get(), Node.getLoc(),
                               Node.getFieldName(), /*IsMethod=*/false);

  // STD-002 (ARCHITECTURE_OVERHAUL.md §8/§15.6(c)): `err.message` --
  // `err`'s type (AnyErrorType) is never a struct, so this must be checked
  // BEFORE the struct-field machinery below, which would otherwise fall
  // through to "Cannot access field on non-struct type". Deliberately
  // scoped to AnyErrorType ONLY (not TurfUserErrorType) -- `err` inside
  // `recover as err run { ... }` is the sole way a user ever gets a value
  // to inspect (errors_and_recover.md §1.4.3); reading `.message` directly
  // off a bare `ErrorType::Variant("msg")` construction, with no `err`
  // binding involved, is not part of this scope.
  if (BaseTy && BaseTy->isAnyError()) {
    if (Node.getFieldName() == "message") {
      setType(&Node, TurfString());
    } else {
      reportError(Node.getNameLoc(), ErrCode::ErrorPayload,
                  "An error has no field `" + Node.getFieldName() +
                      "`: `message` is the only one.",
                  {}, "Use `.message` to read the `string` given at "
                      "`ErrorType::Variant(\"...\")`.",
                  "");
      setType(&Node, TurfString());
    }
    return;
  }

  // Unwrap pointer-to-struct (e.g. self in method bodies)
  if (BaseTy) {
    if (auto *PtrTy = dynamic_cast<const TurfPointerType *>(BaseTy.get()))
      BaseTy = PtrTy->getPointee();
  }

  // Resolve NamedType to TurfStructType via symbol table
  if (BaseTy) {
    if (auto *NT = dynamic_cast<const NamedType *>(BaseTy.get())) {
      if (Symbols())
        BaseTy = Symbols()->LookupType(NT->getName());
    }
  }
  // Resolve GenericType (e.g. a `Box<int>`-typed variable) to its underlying
  // TurfStructType via the base name -- mirrors the NamedType resolution
  // just above, and the identical fix in visitMethodCall()'s struct-method
  // path. Without this, TypeChecker::getType() for `b.val` (b: Box<int>)
  // came back null, silently skipping any further type checking that
  // depends on it (e.g. comparing `b.val` against another value).
  //
  // Captured BEFORE BaseTy is overwritten below, same reason
  // visitMethodCall() captures its own copy early: needed afterward to
  // substitute this struct's OWN generic parameter(s) into the field's
  // declared type (T -> Entry for a List<Entry>-typed base, say) -- see
  // the Subst-building block below.
  std::vector<TurfTypePtr> GenericTypeArgs;
  if (BaseTy) {
    if (auto *GT0 = dynamic_cast<const GenericType *>(BaseTy.get()))
      GenericTypeArgs = GT0->getTypeArgs();
  }
  // TYPE-002 (S13b): a direct field access on a GenericType-typed base is
  // ALSO a struct instantiation request, not just a VarDeclExprAST's own
  // declared type (TypeCheckerDecl.cpp's visitVarDecl) or a method call's
  // receiver (visitMethodCall, just above) -- e.g. `struct Holder { items:
  // List<int> }` then `h.items.data` with NO method ever called on `items`
  // and no separate `List<int>`-typed variable declared anywhere else.
  // Without this, drainStructRequests() (S13a) never drains this specific
  // instantiation, so CodegenStruct.cpp's now-per-instantiation field
  // access (this session, below) finds nothing registered under its
  // mangled name and falls through to the "Cannot access field on
  // non-struct type" diagnostic on a program that used to compile fine.
  // Mirrors visitMethodCall()'s identical recording just above -- same
  // absorb-a-duplicate-into-the-existing-entry behaviour via
  // InstantiationCollector::record(), so this costs nothing when the SAME
  // instantiation was already requested elsewhere.
  if (MonoCollector_ && BaseTy) {
    if (auto *GT0 = dynamic_cast<const GenericType *>(BaseTy.get())) {
      // TYPE-002 (S14a): only recorded when FULLY CONCRETE -- see
      // isFullyConcreteType()'s own doc comment (TypeCheckerInternal.h) for
      // why a non-concrete "substitution" (a still-open type parameter,
      // reached while type-checking a generic template's own body before
      // it's ever cloned) must never be recorded as a real instantiation.
      bool AllConcrete = true;
      for (const auto &A : GT0->getTypeArgs())
        if (!isFullyConcreteType(A.get())) { AllConcrete = false; break; }
      if (AllConcrete)
        MonoCollector_->record({Monomorphize::InstantiationKind::Struct,
                               GT0->getBaseName(),
                               TypeIdentity::owningModule(GT0->getBaseName()),
                               GT0->getTypeArgs(), Node.getLoc()},
                            &Node);
    }
  }
  if (BaseTy) {
    if (auto *GT = dynamic_cast<const GenericType *>(BaseTy.get())) {
      if (Symbols())
        BaseTy = Symbols()->LookupType(GT->getBaseName());
    }
  }

  if (BaseTy) {
    if (auto *STy = dynamic_cast<const TurfStructType *>(BaseTy.get())) {
      TurfTypePtr FieldTy = STy->getFieldType(Node.getFieldName());

      // No field by this name on the struct at all -- issue #241 Track D's
      // "Did You Mean?" extension to struct fields. Reuses the same
      // SuggestionIndex trie every other unknown-name diagnostic already
      // does, fed this struct's own field names as candidates. See
      // UnknownStructFieldError's own doc comment (ErrorsStruct.h) for why
      // this used to be a silent no-op here instead.
      if (!FieldTy) {
        std::vector<std::string> FieldNames;
        for (const auto &F : STy->getFields())
          FieldNames.push_back(F.Name);
        RankedSuggestions Suggestions;
        Suggestions.Local =
            SuggestionIndex::suggestVisible(Node.getFieldName(), FieldNames);
        UnknownStructFieldError(Node.getNameLoc(), STy->getName(),
                                Node.getFieldName(), Suggestions)
            .withReceiverDecl(describeStruct(STy))
            .raise();
        return;
      }

      // LEC-002: a field is private to the module that declared its struct
      // unless written `pub` -- even in a `pub struct`. Checked against
      // CurrentModule_, so the owning module's own methods (and their
      // monomorphized clones) still reach every field.
      for (const auto &F : STy->getFields()) {
        if (F.Name == Node.getFieldName() && !memberVisible(F.Vis, STy->getName())) {
          raisePrivateField(Node.getNameLoc(), *STy, F);
          return;
        }
      }

      setType(&Node, instantiatedFieldType(*STy, GenericTypeArgs, FieldTy));
      return;
    }
    // A concrete type that is not a struct has no fields at all. An open
    // generic parameter (a template's body, checked before it is cloned) is
    // left to its instantiations.
    if (Symbols() && isFullyConcreteType(BaseTy.get()) &&
        !dynamic_cast<const NamedType *>(BaseTy.get()) &&
        !dynamic_cast<const GenericType *>(BaseTy.get())) {
      UnknownStructFieldError(Node.getNameLoc(), UnknownStructFieldError::NotAStruct{BaseTy->isPayloadEnum()},
                              BaseTy->getName(), Node.getFieldName())
          .raise();
      return;
    }
  }
#endif
  // Field type unknown or TypeChecker running without struct registry.
  setType(&Node, nullptr);
}


// True if every path through `E` diverges (ends in `return`/`break`/
// `continue`) -- used to enforce errors_and_recover.md's "recover run { ... }`
// must not silently fall through" rule. Deliberately a direct, non-interprocedural
// structural check (same spirit/limitations as Resolver's MutatesSelfField
// -- see its doc comment) rather than a full CFG reachability analysis:
// only these three are recognized as diverging, so a block that only
// diverges via e.g. `sys::exit(1)` or `fail(...)` (ordinary function calls,
// not something the compiler can prove never returns) is conservatively
// treated as NOT diverging. This errs toward rejecting some valid code
// rather than silently accepting invalid code, matching this codebase's
// usual posture for a hard-error gate.
//
// `break`/`continue` count alongside `return`: a genuinely common recovery
// shape is `recover run { logError(); continue; }` inside a server's accept
// loop (retry on a bad connection instead of aborting the whole loop) --
// confirmed live while converting net.tr's TcpListener::accept() to `!T`.
// Both are only legal syntax inside a loop in the first place (an earlier,
// unrelated check already rejects a stray break/continue outside one), so
// by the time this function ever sees one, it's already known to genuinely
// divert control away from the rest of this block, same as `return`.
static bool AllPathsDiverge(const ExprAST *E) {
  if (!E)
    return false;
  if (dynamic_cast<const ReturnExprAST *>(E) ||
      dynamic_cast<const BreakExprAST *>(E) ||
      dynamic_cast<const ContinueExprAST *>(E))
    return true;
  if (auto *Blk = dynamic_cast<const BlockExprAST *>(E)) {
    for (const auto &Child : Blk->getExpressions())
      if (AllPathsDiverge(Child.get()))
        return true; // a diverging statement makes everything after it
                      // unreachable, so the block as a whole diverges too
    return false;
  }
  if (auto *If = dynamic_cast<const IfExprAST *>(E)) {
    if (!If->getElseBody())
      return false; // no 'else' -- the "no branch taken" path falls through
    for (const auto &B : If->getBranches())
      if (!AllPathsDiverge(B.Body.get()))
        return false;
    return AllPathsDiverge(If->getElseBody());
  }
  // LEC-004: a `compare` diverges when some arm is certain to run -- an
  // `otherwise`, or arms that provably cover every value (Exhaustive, set by
  // visitCompare() on this same, already-checked block) -- and every arm body,
  // `otherwise` included, itself diverges. Needed because reading an error's
  // payload IS a `compare` over `err` (`recover as err run { compare err {
  // matches IOError::NotFound(path): ... return 1; done otherwise: return 2; }
  // }`), and without this every such block needed a dead `return` after it.
  if (auto *Cmp = dynamic_cast<const CompareExprAST *>(E)) {
    if (!Cmp->getOtherBody() && !sem::fact(*Cmp, SemanticModel::Fact::Exhaustive))
      return false; // no arm need run -- falls through
    for (const auto &Arm : Cmp->getArms())
      if (!AllPathsDiverge(Arm.Body.get()))
        return false;
    return !Cmp->getOtherBody() || AllPathsDiverge(Cmp->getOtherBody());
  }
  return false; // while/for/anything else: conservatively assume it can fall through
}


void TypeChecker::visitRecoverExpr(RecoverExprAST &Node) {
  if (Node.getWrapped())
    const_cast<ExprAST *>(Node.getWrapped())->accept(*this);
  TurfTypePtr WrappedTy = getType(Node.getWrapped());

  if (!WrappedTy || !WrappedTy->isErrorUnion()) {
    reportError(SpanLabels::spanOf(Node.getWrapped(), Node.getLoc()), ErrCode::InvalidRecover,
               "`recover` follows a call that can fail, one that returns `!T`, "
               "and this expression cannot fail.",
               {},
               "Remove the `recover`, or call a function that returns `!T`.",
               "");
    setType(&Node, nullptr);
    return;
  }
  const auto *EU = static_cast<const TurfErrorUnionType *>(WrappedTy.get());
  TurfTypePtr SuccessTy = EU->getSuccessTypePtr();
  // Codegen can't derive T from the runtime FallibleValue (every `!T` lowers
  // to the same struct regardless of T) -- stash it directly on the node,
  // same cross-pass pattern as ResolvedKind/callCandidates() elsewhere.
  sem::setTypeFor(Node, SemanticModel::TypeRole::Success, SuccessTy);

  if (Node.getKind() == RecoverKind::Produce) {
    if (Node.getProduceExpr())
      const_cast<ExprAST *>(Node.getProduceExpr())->accept(*this);
    TurfTypePtr ProduceTy = getType(Node.getProduceExpr());
    // "A recover block must evaluate to the function's success type"
    // (errors_and_recover.md) -- e.g. `writeFile(...) recover produce 42;` is
    // invalid when writeFile's success type is void, exactly like the doc's own
    // example: typesCompatible() already rejects int-vs-void generically,
    // no special-casing needed here.
    if (ProduceTy && SuccessTy && !typesCompatible(ProduceTy.get(), SuccessTy.get()) &&
        !literalAcquiresType(Node.getProduceExpr(), SuccessTy.get())) {
      reportError(Node.getLoc(), ErrCode::TypeMismatch,
                  "`recover produce` gives " + SpanLabels::aType(ProduceTy) +
                      ", and this call succeeds with " + SpanLabels::aType(SuccessTy) + ".",
                  {}, "Produce " + SpanLabels::aType(SuccessTy) + " instead.");
    } else if (ProduceTy && SuccessTy && ProduceTy->isNumeric() && SuccessTy->isNumeric() &&
               !sameTypeExact(ProduceTy.get(), SuccessTy.get()) &&
               !untypedLiteralAcquiresInt32(Node.getProduceExpr(), SuccessTy.get())) {
      // The fallback stands in for the call's own value, so it has the call's
      // type exactly; an `int` for a `!double` is not widened (owner decision
      // 2026-10-13).
      reportError(Node.getLoc(), ErrCode::TypeMismatch,
                  "`recover produce` gives " + SpanLabels::aType(ProduceTy) +
                      ", and this call succeeds with " + SpanLabels::aType(SuccessTy) +
                      ": the fallback is not converted.",
                  {},
                  "Produce " + SpanLabels::aType(SuccessTy) +
                      (SuccessTy->isDouble() ? ", e.g. `0.0` or `(n to double)`." : "."));
    }
  } else {
    // Run / AsRun: per docs/architecture/errors_and_recover.md, a block that
    // doesn't `produce` a value must diverge on every path instead -- otherwise
    // there's no value for the recovered expression to have. EXCEPT when the
    // success type is `void`: errors_and_recover.md's own worked example shows
    // a plain `writeFile(...) recover run { io::printline("Write failed."); };`
    // (no 'return' at all) as explicitly VALID for a `!void` function -- there's
    // no value needed in that case, so simply running the block and falling
    // through is fine; only a non-void success type actually needs a value
    // to come from somewhere.
    if (const auto &Err = sem::resolvedSymbol(Node))
      Err->Errors = errorsOfCall(Node.getWrapped());
    const size_t AbandonedBefore = AbandonedStatements_;
    if (Node.getBlock()) {
      ControlScope Scope(*this, /*Loop=*/false);
      const_cast<ExprAST *>(Node.getBlock())->accept(*this);
    }
    if (!(SuccessTy && SuccessTy->isVoid()) && AbandonedStatements_ == AbandonedBefore &&
        !AllPathsDiverge(Node.getBlock())) {
      reportError(Node.getLoc(), ErrCode::InvalidRecover,
                  "A path through `recover " +
                      std::string(Node.getKind() == RecoverKind::AsRun
                                      ? "as " + Node.getBoundName() + " run"
                                      : "run") +
                      "` ends without a `return`, and the block gives the call "
                      "nothing to stand for.",
                  {},
                  "End every path through the block with `return`, or use "
                  "`recover produce <expression>;` instead.",
                  "");
    }
  }

  // All three forms recover to the success type T, not `!T` (confirmed).
  setType(&Node, SuccessTy);
}


// `try <expr>` (LEC-004, FREEZE.md §6.18): the operand must be a `!U`, the
// whole expression is a `U`, and on failure the operand's error is returned
// from the enclosing function -- which therefore has to return a `!V`. `V` is
// free: the error union is open, so the error passes through unchanged and
// nothing converts it. Whether a `try` is inside a `defer` is the Resolver's
// check (it counts enclosing `defer`s); this owns the two typing rules.
void TypeChecker::visitTry(TryExprAST &Node) {
  if (Node.getOperand())
    Node.getOperand()->accept(*this);
  TurfTypePtr OperandTy = getType(Node.getOperand());

  // The enclosing function: empty ReturnTypeStack_ means the top level.
  const TurfType *Declared =
      ReturnTypeStack_.empty() ? nullptr : ReturnTypeStack_.back().get();
  if (!Declared) {
    TryMisuseError(Node.getLoc(), "`try` returns an error from the function it "
                   "is in, and this one is outside every function.",
                   "Move it into a function that returns `!T`.")
        .raise();
    return;
  }
  if (Declared->isGuess()) { // LG-5: a return type is never read as `!T`
    TryMisuseError(Node.getLoc(),
                   "`try` returns an error from the lambda it is in, and this lambda does not "
                   "say that it returns `!T`.",
                   "Write its return type, as in `fn(x: int): !int { ... }`, or handle the "
                   "error here with `recover`.")
        .raise();
    return;
  }
  if (!Declared->isErrorUnion()) {
    const std::string Fn = CurrentFuncName_;
    if (Fn == "main") {
      TryMisuseError(
          Node.getLoc(),
          "`main` returns " + SpanLabels::aType(Declared) + ", so `try` has "
          "nowhere to return an error to.",
          "Declare `main` as `fn main(): !" + Declared->getName() + "`, and the program prints "
          "the error and exits with 1. Or handle it here with `f() recover as err run { ... "
          "}`, or `recover produce <expression>` for a fallback.")
          .raise();
    } else {
      TryMisuseError(
          Node.getLoc(),
          "This function returns " + SpanLabels::aType(Declared) + ", which "
          "cannot carry an error, so `try` has nowhere to return one to.",
          "Declare the function `!" + Declared->getName() +
              "` so an error can leave it, or handle the error here with "
              "`recover`.")
          .raise();
    }
    return;
  }

  if (!OperandTy || !OperandTy->isErrorUnion()) {
    TryMisuseError(
        Node.getLoc(),
        "`try` needs a call that can fail, one that returns `!T`, and this is " +
            (OperandTy ? SpanLabels::aType(OperandTy) : std::string("of an unknown type")) + ".",
        "Remove the `try`: this expression has no error to return.")
        .raise();
    return;
  }

  TurfTypePtr SuccessTy =
      static_cast<const TurfErrorUnionType *>(OperandTy.get())->getSuccessTypePtr();
  requireListedErrors(Node.getOperand(), Node.getLoc(), errorsOfCall(Node.getOperand()), true);
  // Codegen unboxes the success value with it; see TryExprAST::ResolvedSuccessType.
  sem::setTypeFor(Node, SemanticModel::TypeRole::Success, SuccessTy);
  setType(&Node, SuccessTy);
}


void TypeChecker::visitScopeAccess(ScopeAccessExprAST &Node) {
  // A module-qualified call's callee (`io::printline` inside
  // `io::printline(x)`) reaches here too -- visitFuncCall() visits every
  // callee expression to give it SOME type annotation, but a module-
  // function reference has no meaningful standalone type of its own; the
  // CALL's type comes from callCandidates()/ResolvedCallTarget instead
  // (computed by visitFuncCall itself, independent of the callee node).
  // Only the enum-variant meaning (Node.resolvedKind() set by the Resolver)
  // has a real type to assign here.
  if (sem::resolvedKind(Node) == ScopeAccessKind::ModuleConstantRef) {
    if (sem::resolvedConstant(Node))
      setType(&Node, sem::resolvedConstant(Node)->Type);
    return;
  }

  // `ErrorType::Variant` (docs/architecture/errors_and_recover.md) -- covers
  // both the bare, payload-less reference (this node visited directly as an
  // expression) and this node as the callee of a FuncCallExprAST construction
  // (the CALL's own type comes from callCandidates()/ResolvedCallTarget
  // instead, same as any other call -- this just gives the callee itself
  // SOME type too, harmlessly, exactly like the comment above already
  // describes for ModuleFunctionRef/StaticMethodRef).
  if (sem::resolvedKind(Node) == ScopeAccessKind::ErrorVariantRef ||
      sem::resolvedKind(Node) == ScopeAccessKind::PayloadEnumVariant) {
    if (Symbols()) {
      if (auto ET = Symbols()->LookupType(sem::leftName(Node)))
        setType(&Node, ET);
    }
    return;
  }

  if (sem::resolvedKind(Node) != ScopeAccessKind::EnumVariant)
    return;

  auto ET = Symbols() ? Symbols()->LookupType(sem::leftName(Node)) : nullptr;
  if (!ET) return; // Should not happen, Resolver catches this

  if (Node.getRightName() == "COUNT") {
    setType(&Node, TurfInt());
  } else if (Node.getRightName() == "VALUES") {
    setType(&Node, TypeTable::pointer(ET));
  } else if (Node.getRightName() == "NAMES") {
    setType(&Node, TypeTable::pointer(TurfString()));
  } else {
    setType(&Node, ET);
  }
}


void TypeChecker::visitArrayAccess(ArrayAccessExprAST &Node) {
  if (Node.getBase())
    const_cast<ExprAST *>(Node.getBase())->accept(*this);
  if (Node.getIndex())
    const_cast<ExprAST *>(Node.getIndex())->accept(*this);

  // Result is the element type of the base array
  TurfTypePtr BaseTy = getType(Node.getBase());
  TurfTypePtr IndexTy = getType(Node.getIndex());

  // `unsafe { }` gate (OVH-003): indexing into a raw ptr/T* base is a
  // "dereference" exactly like visitFieldAccess()'s `p.field` gate below it
  // -- there was no equivalent check here at all before this fix (2.7's own
  // "Known gaps" list named it explicitly), so `someList.data[i] = v;`
  // compiled with no `unsafe { }` and no capability, silently reaching an
  // out-of-bounds write from ordinary safe code the moment `i` was bad.
  // Mirrors visitFieldAccess()'s self-exemption verbatim: `self` is always
  // non-null by construction and a reserved token, so a VariableExprAST
  // base literally named "self" unambiguously is the method receiver, not
  // a name collision to worry about. A struct/string/array base never
  // `isRawPointer()`, so this is a no-op for every non-pointer case above
  // and below (operator[] overloads, T[N] arrays, string indexing).
  bool IsSelfBase = false;
  if (const auto *BaseVar = dynamic_cast<const VariableExprAST *>(Node.getBase()))
    IsSelfBase = BaseVar->getName() == "self";
  if (!IsSelfBase)
    checkUnsafeGate(BaseTy.get(), Node.getLoc(), &Node);

  // ── operator[] overload resolution (LANG-001) ────────────────────────────
  // Checked BEFORE the builtin array/string/pointer dispatch below, mirrors
  // visitBinary()'s identical ordering rationale: a struct base can never
  // ALSO be a real array/pointer/string, so there is no ambiguity to
  // resolve between the two paths -- exactly one of them can ever apply to
  // a given BaseTy. Exact-type-match only (F-OP-1).
  if (!sem::indexGetCandidates(Node).empty() && BaseTy && IndexTy) {
    TurfTypePtr ElemResultTy;
    for (const auto &C : sem::indexGetCandidates(Node)) {
      TurfTypePtr R;
      if (matchOperatorOverload(C, {BaseTy, IndexTy}, /*RelaxSelf=*/true, &Node,
                                Node.getLoc(), R)) {
        if (sem::indexGetTarget(Node)) {
          reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                      "More than one visible `operator[](" + BaseTy->getName() + ", " +
                          IndexTy->getName() + ")` matches here, so I cannot choose one.");
          break;
        }
        sem::setIndexGetTarget(Node, C);
        ElemResultTy = R;
      }
    }
    if (sem::indexGetTarget(Node)) {
      setType(&Node, ElemResultTy);
      return;
    }
  }

  // Builtin indexing (array, string, raw pointer) takes an integer. This was
  // never checked: `arr["one"]` and `arr[1.5]` compiled with no diagnostic at
  // all, while E002's `--explain` page told a beginner "the compiler stops you
  // here" (issue #263: found because that page described an error nothing
  // raised). A struct base with an `operator[]` overload has already been
  // resolved above and may take any index type, so it never reaches this.
  //
  // `char` is NOT accepted either. It used to be (as its byte value, for the
  // `freq[s[i]] += 1` character-count idiom), but a character is not a
  // position: the owner banned it before the public release, so a `char`
  // index now needs an explicit `(c to int)` like any other non-int value.
  // Anything that is not a whole number (a char, a string, a decimal, a bool,
  // a struct) is the mistake this reports.
  if (BaseTy && IndexTy && !IndexTy->isInt() && !IndexTy->isInt32() &&
      (BaseTy->isArray() || BaseTy->isString() ||
       dynamic_cast<const TurfPointerType *>(BaseTy.get()))) {
    reportError(Node.getLoc(), ErrCode::ArrayNonIntegerIndex,
                "An index into `" + BaseTy->getName() + "` must be an `int`, and I found " +
                    SpanLabels::aType(IndexTy) + ".",
                {}, "Convert the index with `to int`, e.g. `arr[(x to int)]`.",
                "");
  }

  if (BaseTy && BaseTy->isArray()) {
    const auto *ArrTy = dynamic_cast<const ArrayType *>(BaseTy.get());
    TurfTypePtr ElemTy = ArrTy ? ArrTy->getElementTypePtr() : nullptr;

#ifndef TYPECHECKER_NO_ERRORS
    // Issue #17 fix: if the element type is a NamedType (e.g. "User"), resolve
    // it to the actual TurfStructType via the symbol table. Without this,
    // arr[0].field fails because the type never becomes a struct.
    // Symbols() is only available in the full build (not unit tests).
    if (ElemTy) {
      if (const auto *NT = dynamic_cast<const NamedType *>(ElemTy.get())) {
        if (Symbols()) {
          if (auto Resolved = Symbols()->LookupType(NT->getName()))
            ElemTy = Resolved;
        }
      }
    }
#endif

    setType(&Node, ElemTy);
  } else if (BaseTy && BaseTy->isString()) {
    // FDN-004 (D17, ROADMAP_v2.0.0.md): `s[i]` yields `char`, not `int`.
    // `char` already exists and is one byte -- returning `int` was the
    // recorded inconsistency (audit F-17/C-7). Breaking, so after 2.0 this
    // can only change again in 3.0 (docs/development/changes/FDN-004.md).
    setType(&Node, TurfChar());
  } else if (BaseTy) {
    if (const auto *PtrTy = dynamic_cast<const TurfPointerType *>(BaseTy.get())) {
      // Pointer-style indexing (`p[i]` on a `T*`, as opposed to a fixed-
      // size Turf array `T[N]`) -- the exact idiom list.tr/stack.tr/
      // queue.tr all use internally for their own `data[i]` field, and any
      // caller reading a generic collection's public `data` field directly
      // (`someList.data[0]`) hits it too. This branch never existed at
      // all before -- `p[i]` always fell through to the final `else`
      // below and got type `nullptr`, so anything depending on its type
      // (an overload pick like `printline(p[i])`, a further `.field`
      // access) silently got the wrong answer instead of a diagnostic.
      // Confirmed live: `printline(someList.data[0].value)` (value: string)
      // printed the raw pointer bit pattern as a number -- the `int`
      // print() overload got picked because `.value`'s type came back
      // null here, not because anything about the VALUE itself was wrong.
      TurfTypePtr ElemTy = PtrTy->getPointee();
      // Only a raw `T*` is pointer arithmetic. A safe reference is indexed
      // like the array it refers to: a `&T[N]` by its N elements, and any
      // other `&T` as one element, so `r[0]` reads or writes through it (there
      // is no `*r`) and Codegen bounds-checks every other index. `r[i]` on a
      // `&int` once read and wrote past the int in safe code. A `&?T` has to
      // be narrowed first: the nullability pass checks member access, not
      // indexing.
      if (BaseTy->isReference() || BaseTy->isNullableReference()) {
        const auto *Arr = ElemTy ? dynamic_cast<const ArrayType *>(ElemTy.get()) : nullptr;
        if (BaseTy->isNullableReference() || (Arr && Arr->getSize() < 0)) {
          const std::string Pointee = ElemTy ? ElemTy->getName() : "T";
          reportError(Node.getLoc(), ErrCode::UnsupportedOperation,
                      "I cannot index " + SpanLabels::aType(BaseTy) + ".",
                      {},
                      BaseTy->isNullableReference()
                          ? "Check it is not `null`, then index a `&" + Pointee +
                                "` made from it: `r to &" + Pointee + "` after `r != null`."
                          : "Index a reference to a fixed-size array, e.g. `&int[3]`.");
          setType(&Node, nullptr);
          return;
        }
        if (Arr)
          ElemTy = Arr->getElementTypePtr();
      }
      if (ElemTy) {
        if (const auto *NT = dynamic_cast<const NamedType *>(ElemTy.get())) {
          if (Symbols()) {
            if (auto Resolved = Symbols()->LookupType(NT->getName()))
              ElemTy = Resolved;
          }
        }
        // `Stack<void>` lays out (it only points at its elements), but reading
        // an element, as `pop()` does, has no value to give.
        if (ElemTy->isVoid()) {
          reportError(Node.getLoc(), ErrCode::VoidTypeNotAllowed,
                      "I cannot index `" + BaseTy->getName() +
                          "`: its elements have the type `void`, which is only a "
                          "function's return type.",
                      {}, "Use an element type that has values, or a pointer such as `void*`.",
                      "'void' cannot be an element's type.");
          setType(&Node, nullptr);
          return;
        }
      }
      setType(&Node, ElemTy);
    } else {
      // Nothing above could index this value. A struct with only an
      // `operator[]=` reaches here too, but only legitimately as the TARGET of
      // a plain `box[i] = v` (the assignment path looks the setter up itself,
      // IndexWriteTarget_). Anywhere else the node is a READ and needs an
      // `operator[]` that accepts the index; a setter does not make a read
      // legal. Counting the setter here once let `box[0]` on a setter-only
      // type reach Codegen's "Base is not an array or pointer" fatal error
      // (found by turf-fuzz). An open generic parameter is judged once it is
      // instantiated. `n[0]` on an `int` is the same mistake and used to take
      // the same route (REL-004 fuzzer).
      //
      // The Resolver gathers `operator[]` candidates by NAME alone, from every
      // visible file, so "no candidates" is never true once the prelude is in
      // play. What decides it is whether any candidate is written for THIS
      // base type: its first parameter, with `&`/`*` and generic arguments
      // stripped, names the base. A primitive can never be one.
      auto Head = [](std::string N) {
        while (!N.empty() && (N.front() == '&' || N.front() == '*' || N.front() == '?'))
          N.erase(N.begin());
        return N.substr(0, N.find('<'));
      };
      const std::string BaseHead = Head(BaseTy->getName());
      auto DeclaredFor = [&](const std::vector<std::shared_ptr<ResolverFunctionSymbol>> &Cs) {
        for (const auto &C : Cs)
          if (C && !C->Params.empty() && C->Params[0].Type &&
              (Head(C->Params[0].Type->getName()) == BaseHead ||
               C->Params[0].Type->isGenericParam()))
            return true;
        return false;
      };
      const bool Primitive = BaseTy->isNumeric() || BaseTy->isChar() || BaseTy->isInt32() ||
                             BaseTy->isVoid();
      const bool IsRead = &Node != IndexWriteTarget_;
      if (IsRead && !BaseTy->isGenericParam()) {
        if (Primitive || !DeclaredFor(sem::indexGetCandidates(Node))) {
          reportError(Node.getLoc(), ErrCode::UnsupportedOperation,
                      "I cannot index " + SpanLabels::aType(BaseTy) + ".",
                      {}, "Index an array, a `string` or a pointer, or declare an "
                          "`operator []` for `" + BaseTy->getName() + "`.");
        } else if (IndexTy && !TypeWalk::containsOpenParam(BaseTy.get(), TypeWalk::ParamScope::ThroughGenericArgs) &&
                   !TypeWalk::containsOpenParam(IndexTy.get(), TypeWalk::ParamScope::ThroughGenericArgs)) {
          // The type does declare an `operator[]`, but none takes this index
          // type (exact match only, F-OP-1). Same shape as the `[]=` message
          // in visitAssign().
          reportError(Node.getLoc(), ErrCode::ArgumentType,
                      "No `operator[]` matches `" + BaseTy->getName() +
                          "[" + IndexTy->getName() + "]`.",
                      {}, "Declare an `operator[]` that takes these types, or "
                          "convert the index with `to`.");
        }
      }
      setType(&Node, nullptr);
    }
  } else {
    setType(&Node, nullptr);
  }
}


bool TypeChecker::checkConsistentTypeArguments(
    const std::vector<TurfTypePtr> &Patterns,
    const std::vector<TurfTypePtr> &ArgTypes, const std::string &CalleeName,
    SourceLocation Loc) {
  struct Binding {
    TurfTypePtr Ty;
    size_t Arg;
  };
  std::unordered_map<std::string, Binding> First;
  for (size_t i = 0; i < Patterns.size() && i < ArgTypes.size(); ++i) {
    std::unordered_map<std::string, TurfTypePtr> One;
    TypeWalk::unify(Patterns[i], ArgTypes[i], One);
    for (const auto &[Name, Ty] : One) {
      auto [It, Inserted] = First.emplace(Name, Binding{Ty, i});
      if (Inserted || !Ty || !It->second.Ty ||
          sameTypeExact(It->second.Ty.get(), Ty.get()))
        continue;
      reportError(Loc, ErrCode::ArgumentType,
                  "`" + Name + "` in `" + CalleeName + "` is " +
                      SpanLabels::aType(It->second.Ty) + " from argument " +
                      std::to_string(It->second.Arg + 1) + " and " +
                      SpanLabels::aType(Ty) + " from argument " + std::to_string(i + 1) +
                      ". One type parameter stands for one type.",
                  {},
                  "Convert one argument so both have the same type, e.g. `x to " +
                      It->second.Ty->getName() + "`.",
                  "");
      return false;
    }
  }
  return true;
}
