/**
 * @file TypeCheckerLambda.cpp
 * @brief LG-5 (TDP-2-009): the types a lambda leaves out, `fn(x) { ... }`.
 *
 * The parser gives a type left out the type `guess`. It is read from the
 * function type the lambda goes into (FREEZE F-FN-7):
 *
 *  - A declaration, an assignment, a `return`, an array element or a call
 *    through a function value has that type in hand: visitWithExpectedType().
 *  - A call to a named function chooses its callee from the other arguments
 *    first, and those bind the callee's type parameters. Only then is the
 *    lambda visited: settleLambdaArguments().
 *
 * A parameter's type always comes from there. A return type does too, unless
 * the callee leaves it open (`U` in `fn<T, U> List.map(f: fn(T): U)`); then
 * the body is checked at once and its `return`s give it.
 *
 * What is found is recorded as the lambda's resolved signature, exactly what
 * the Resolver records for a written one, so no later pass knows the
 * difference. In a generic function's template the types may mention its
 * type parameters, and the monomorphizer substitutes them like any others.
 */
#include "sema/TypeChecker.h"

#include "diagnostics/ErrorCodes.h"
#include "diagnostics/Errors.h"
#include "frontend/AST.h"
#include "sema/Decisions.h"
#include "sema/Monomorphize.h"
#include "sema/SpanLabels.h"
#include "sema/TypeCheckerInternal.h"

#include <algorithm>

bool hasOmittedTypes(const FuncDefExprAST &Lambda) {
  if (const TurfType *Ret = sem::returnType(Lambda); Ret && Ret->isGuess())
    return true;
  for (const auto &P : sem::params(Lambda))
    if (P.Type && P.Type->isGuess())
      return true;
  return false;
}

const FuncDefExprAST *lambdaWithOmittedTypes(const ExprAST *E) {
  const auto *Var = dynamic_cast<const VariableExprAST *>(E);
  const auto *Ref = Var ? sem::resolvedFunctionRef(*Var).get() : nullptr;
  const FuncDefExprAST *Lambda = Ref ? Ref->Decl : nullptr;
  return Lambda && Lambda->IsLambda && hasOmittedTypes(*Lambda) ? Lambda : nullptr;
}

bool hasOmittedLambda(const std::vector<std::unique_ptr<ExprAST>> &Args) {
  return std::any_of(Args.begin(), Args.end(),
                     [](const auto &A) { return lambdaWithOmittedTypes(A.get()) != nullptr; });
}

static const char *const WriteTypesHint =
    "Write the lambda's types, as in `fn(x: int): int { ... }`.";

// The type parameters of the callee that @p T mentions and @p Subst lacks.
static std::string firstOpenParam(const TurfTypePtr &T, const TypeWalk::SubstMap &Subst) {
  std::vector<std::string> Names;
  TypeWalk::collectParamOrder(T, Names);
  for (const auto &N : Names)
    if (!Subst.count(N))
      return N;
  return "";
}

bool TypeChecker::inferLambdaSignature(VariableExprAST &Node) {
  const auto Ref = sem::resolvedFunctionRef(Node);
  auto *Lambda = const_cast<FuncDefExprAST *>(Ref->Decl);
  if (!Lambda || !Lambda->IsLambda)
    return true;

  if (hasOmittedTypes(*Lambda)) {
    // Its own error is the one to show, not what the body makes of `guess`.
    if (!SettledLambdas_.insert(Lambda).second)
      return false;
    const FuncType *Want =
        (ExpectedFnSite_ == &Node && ExpectedFnType_ && ExpectedFnType_->isFunc())
            ? static_cast<const FuncType *>(ExpectedFnType_.get())
            : nullptr;
    if (!Want) {
      reportError(Node.getLoc(), ErrCode::NothingToInfer,
                  "This lambda leaves out a type, and nothing here says which function "
                  "type it has.",
                  {}, WriteTypesHint);
      return false;
    }
    // A generic function's lambda is one template, typed where the function's
    // own template is checked. That never happens for one with a size
    // parameter, so an instantiation is the first to get here.
    const bool InTemplate = !FuncStack_.empty() && !FuncStack_.back()->getTypeParams().empty();
    if (!Lambda->getTypeParams().empty() && !InTemplate) {
      reportError(Node.getLoc(), ErrCode::NothingToInfer,
                  "I cannot read this lambda's types from its place, because the function "
                  "around it has a size parameter.",
                  {}, WriteTypesHint);
      return false;
    }

    std::vector<ParamDecl> Params = sem::params(*Lambda);
    const auto &WantParams = Want->getParamTypes();
    if (Params.size() != WantParams.size()) {
      reportError(Node.getLoc(), ErrCode::WrongArity,
                  "This lambda takes " + std::to_string(Params.size()) + " parameter" +
                      (Params.size() == 1 ? "" : "s") + ", and this place needs " +
                      SpanLabels::aType(ExpectedFnType_) + ", which takes " +
                      std::to_string(WantParams.size()) + ".",
                  {}, "Give the lambda exactly " + std::to_string(WantParams.size()) +
                          " parameter" + (WantParams.size() == 1 ? "" : "s") + ".");
      return false;
    }
    auto &Symbols = sem::lambdaParams(*Lambda);
    for (size_t I = 0; I < Params.size(); ++I) {
      if (Params[I].Type && Params[I].Type->isGuess()) {
        Params[I].Type = WantParams[I];
        if (I < Symbols.size() && Symbols[I])
          Symbols[I]->Type = WantParams[I];
      } else if (Params[I].Type && WantParams[I] &&
                 !sameTypeExact(Params[I].Type.get(), WantParams[I].get())) {
        reportError(Params[I].TypeLoc.Line > 0 ? Params[I].TypeLoc : Node.getLoc(),
                    ErrCode::TypeMismatch,
                    "The lambda's parameter `" + Params[I].Name + "` is " +
                        SpanLabels::aType(Params[I].Type) + ", and this place needs " +
                        SpanLabels::aType(WantParams[I]) + " there.",
                    {}, "Write `" + Params[I].Name + ": " + WantParams[I]->getName() +
                            "`, or leave the type out.");
        return false;
      }
    }

    TurfTypePtr Ret = sem::returnTypePtr(*Lambda);
    const TurfTypePtr WantRet = Want->getReturnType() ? Want->getReturnType() : TurfVoid();
    if (Ret && Ret->isGuess() && !WantRet->isGuess()) {
      Ret = WantRet;
    } else if (Ret && !Ret->isGuess() && !WantRet->isGuess() &&
               !sameTypeExact(Ret.get(), WantRet.get())) {
      reportError(Lambda->RetTypeLoc.Line > 0 ? Lambda->RetTypeLoc : Node.getLoc(),
                  ErrCode::TypeMismatch,
                  "This lambda returns " + SpanLabels::aType(Ret) + ", and this place needs one "
                      "that returns " + SpanLabels::aType(WantRet) + ".",
                  {}, "Write `: " + WantRet->getName() + "`, or leave the return type out.");
      return false;
    }
    sem::setResolvedSignature(*Lambda, Params, Ret);
    if (Ret && Ret->isGuess()) {
      Ret = inferLambdaReturn(*Lambda);
      if (!Ret)
        return false;
      sem::setResolvedSignature(*Lambda, std::move(Params), Ret);
      checkReturnTypePlacement(*Lambda);
    } else {
      SettledLambdas_.erase(Lambda); // its body is checked where it is hoisted
    }
  }

  // The symbols made before the types were known, and the ones a clone's
  // Resolver copies from the symbol table, still say `guess`.
  const bool Stale =
      (Ref->ReturnType && Ref->ReturnType->isGuess()) ||
      std::any_of(Ref->Params.begin(), Ref->Params.end(),
                  [](const FunctionParam &P) { return P.Type && P.Type->isGuess(); });
  if (!Stale)
    return true;
  auto settle = [&](ResolverFunctionSymbol &Sym) {
    const auto Params = sem::params(*Lambda);
    for (size_t I = 0; I < Sym.Params.size() && I < Params.size(); ++I)
      Sym.Params[I].Type = Params[I].Type;
    Sym.ReturnType = sem::returnTypePtr(*Lambda);
  };
  auto Settled = std::make_shared<ResolverFunctionSymbol>(*Ref);
  settle(*Settled);
  if (const auto &Def = sem::resolvedDef(*Lambda))
    settle(*Def);
  sem::setResolvedFunctionRef(Node, Settled);
  // typeGenericFunctionValue() matches a generic function's lambda against
  // the expected type, where an open return type is `guess`.
  if (ExpectedFnSite_ == &Node)
    ExpectedFnType_ = TypeTable::function(Settled->ReturnType, Settled->paramTypes());
  return true;
}

TurfTypePtr TypeChecker::inferLambdaReturn(FuncDefExprAST &Lambda) {
  // The body is checked in the middle of the statement the lambda is in, and
  // sees nothing of it: what it reads from outside are its captures.
  struct Scope {
    TypeChecker &TC;
    StatementState State;
    std::vector<MachineNarrowFrame> Narrow;
    std::vector<InferredReturn> *Returns;
    int Control, Loop;
    Scope(TypeChecker &TC, std::vector<InferredReturn> *Mine)
        : TC(TC), State(TC.saveStatementState()), Narrow(std::move(TC.MachineNarrowStack_)),
          Returns(TC.LambdaReturns_), Control(TC.ControlDepth_), Loop(TC.LoopDepth_) {
      TC.MachineNarrowStack_.clear();
      TC.LoopVarTypes_.clear();
      TC.UnsafeDepth_ = 0;
      TC.ControlDepth_ = TC.LoopDepth_ = 0;
      TC.LambdaReturns_ = Mine;
    }
    ~Scope() {
      TC.MachineNarrowStack_ = std::move(Narrow);
      TC.restoreStatementState(State);
      TC.ControlDepth_ = Control;
      TC.LoopDepth_ = Loop;
      TC.LambdaReturns_ = Returns;
    }
  };
  std::vector<InferredReturn> Returns;
  const size_t AbandonedBefore = AbandonedStatements_;
  {
    Scope S(*this, &Returns);
    checkFuncDef(Lambda);
  }
  if (AbandonedStatements_ != AbandonedBefore)
    return nullptr; // the body's own error explains it

  auto cannotTell = [&](SourceLocation Loc, const std::string &Why) -> TurfTypePtr {
    reportError(Loc, ErrCode::NothingToInfer,
                "I cannot tell what this lambda returns: " + Why, {},
                "Write its return type, as in `fn(x: int): int { ... }`.");
    return nullptr;
  };
  if (std::none_of(Returns.begin(), Returns.end(), [](const auto &R) { return R.Val; }))
    return TurfVoid();

  const InferredReturn &First = Returns.front();
  for (const auto &R : Returns) {
    const SourceLocation At = SpanLabels::spanOf(R.Val, R.Loc);
    if (!R.Val || !First.Val)
      return cannotTell(R.Loc, "one `return` gives a value and another gives nothing.");
    if (!R.Type)
      return cannotTell(At, "this value's type depends on something I do not know yet.");
    if (R.Type->isNull())
      return cannotTell(At, "`null` does not say which reference type it is.");
    if (R.Type->isErrorUnion() || R.Type->isUserError() || R.Type->isAnyError())
      return cannotTell(At, "a `return` that can carry an error needs a written `!T`.");
    if (const TurfStructType *St = defaultStructOf(R.Type.get());
        St && !St->getTypeParams().empty() && !dynamic_cast<const GenericType *>(R.Type.get()))
      return cannotTell(At, "`" + TypeIdentity::bareName(St->getName()) +
                                "` is generic, and nothing here gives its type arguments.");
    if (!sameTypeExact(settledType(First.Type).get(), settledType(R.Type).get())) {
      reportError(At, ErrCode::ReturnTypeMismatch,
                  "This lambda returns " + SpanLabels::aType(R.Type) + " here and " +
                      SpanLabels::aType(First.Type) + " earlier, so I cannot choose its "
                      "return type.",
                  {{SpanLabels::spanOf(First.Val, First.Loc),
                    "this returns " + SpanLabels::aType(First.Type)}},
                  "Write the return type you want, as in `fn(x: int): double { ... }`, or "
                  "return the same type everywhere.");
      return nullptr;
    }
    checkLiteralRepresentable(R.Val, R.Type.get(), R.Loc);
  }
  return settledType(First.Type);
}

bool TypeChecker::settleLambdaArguments(const std::vector<std::unique_ptr<ExprAST>> &Args,
                                        const std::vector<FunctionParam> &Params,
                                        size_t ParamOffset, TypeWalk::SubstMap Subst,
                                        std::vector<TurfTypePtr> &ArgTypes,
                                        const std::string &CalleeName) {
  for (size_t I = 0; I < Args.size() && I + ParamOffset < Params.size(); ++I)
    if (ArgTypes[I])
      TypeWalk::unify(Params[I + ParamOffset].Type, ArgTypes[I], Subst);

  for (size_t I = 0; I < Args.size(); ++I) {
    const FuncDefExprAST *Lambda = lambdaWithOmittedTypes(Args[I].get());
    if (!Lambda)
      continue;
    const TurfTypePtr Pattern =
        I + ParamOffset < Params.size() ? Params[I + ParamOffset].Type : nullptr;
    const auto *Fn = dynamic_cast<const FuncType *>(Pattern.get());
    if (!Fn) {
      visitWithExpectedType(Args[I].get(), nullptr); // E129
      return false;
    }
    const auto Written = sem::params(*Lambda);
    const auto &Wanted = Fn->getParamTypes();
    if (Written.size() == Wanted.size()) {
      // A type that is written binds a type parameter like any argument's.
      for (size_t P = 0; P < Wanted.size(); ++P)
        if (Written[P].Type && !Written[P].Type->isGuess())
          TypeWalk::unify(Wanted[P], Written[P].Type, Subst);
      for (size_t P = 0; P < Wanted.size(); ++P) {
        const std::string Open = firstOpenParam(Wanted[P], Subst);
        if (Open.empty())
          continue;
        reportError(Written[P].Loc, ErrCode::NothingToInfer,
                    "I cannot tell the type of `" + Written[P].Name + "`: it depends on `" + Open +
                        "` of `" + CalleeName + "`, and no other argument says what that is.",
                    {}, "Write it, as in `fn(" + Written[P].Name + ": int) { ... }`.");
        return false;
      }
    }
    std::vector<TurfTypePtr> ParamTypes;
    for (const auto &P : Wanted)
      ParamTypes.push_back(Monomorphize::substituteConcreteTypes(P, Subst));
    TurfTypePtr Ret = Fn->getReturnType() ? Fn->getReturnType() : TurfVoid();
    if (const TurfTypePtr Own = sem::returnTypePtr(*Lambda); Own && !Own->isGuess())
      TypeWalk::unify(Ret, Own, Subst);
    const bool FromBody = !firstOpenParam(Ret, Subst).empty();
    const TurfTypePtr WantRet = FromBody ? TurfGuess()
                                         : Monomorphize::substituteConcreteTypes(Ret, Subst);
    visitWithExpectedType(Args[I].get(), TypeTable::function(WantRet, std::move(ParamTypes)));
    ArgTypes[I] = getType(Args[I].get());
    const auto *Got = dynamic_cast<const FuncType *>(ArgTypes[I].get());
    if (!Got)
      return false; // reported
    if (FromBody) {
      if (!Got->getReturnType() || Got->getReturnType()->isVoid()) {
        reportError(Args[I]->getSpan().Line > 0 ? Args[I]->getSpan() : Lambda->getLoc(),
                    ErrCode::VoidValue,
                    "`" + CalleeName + "` uses what this lambda returns, and the lambda "
                    "returns nothing.",
                    {}, "End the lambda with a `return` that gives a value.");
        return false;
      }
      TypeWalk::unify(Ret, Got->getReturnType(), Subst);
      // `fn(T): List<U>` against a lambda that returns an `int`.
      const TurfTypePtr Settled = Monomorphize::substituteConcreteTypes(Ret, Subst);
      if (!firstOpenParam(Ret, Subst).empty() ||
          !sameTypeExact(Settled.get(), Got->getReturnType().get())) {
        reportError(Lambda->getLoc(), ErrCode::ArgumentType,
                    "`" + CalleeName + "` needs a lambda that returns " + SpanLabels::aType(Ret) +
                        ", and this one returns " + SpanLabels::aType(Got->getReturnType()) + ".",
                    {}, "Return " + SpanLabels::aType(Ret) + " from the lambda.");
        return false;
      }
    }
  }
  return true;
}

int TypeChecker::chooseForLambdaArguments(
    size_t Count, const std::vector<TurfTypePtr> &ArgTypes,
    const std::function<TurfTypePtr(size_t, size_t)> &ParamType,
    const std::function<const ResolverFunctionSymbol *(size_t)> &Symbol,
    const std::string &CalleeName, SourceLocation Loc) {
  if (Count == 1)
    return 0;
  std::vector<size_t> Exact;
  for (size_t K = 0; K < Count; ++K) {
    bool All = true;
    for (size_t I = 0; I < ArgTypes.size() && All; ++I) {
      const TurfTypePtr P = ArgTypes[I] ? ParamType(K, I) : nullptr;
      All = !P || P->getName() == ArgTypes[I]->getName();
    }
    if (All)
      Exact.push_back(K);
  }
  if (Exact.size() == 1)
    return static_cast<int>(Exact.front());
  std::vector<RelatedLocation> Related;
  for (size_t K = 0; K < Count; ++K)
    Related.push_back({candidateLocation(*Symbol(K)), "candidate: " + Symbol(K)->signature(),
                       false});
  reportError(Loc, ErrCode::AmbiguousCall,
              "More than one `" + CalleeName + "` takes the other arguments of this call, and "
              "a lambda with types left out does not say which one you mean.",
              Related, WriteTypesHint);
  return -1;
}

void TypeChecker::rejectUnsettledLambdas(const std::vector<std::unique_ptr<ExprAST>> &Args) {
  for (const auto &A : Args)
    if (const auto *Lambda = lambdaWithOmittedTypes(A.get()); Lambda && !SettledLambdas_.count(Lambda))
      visitWithExpectedType(A.get(), nullptr);
}
