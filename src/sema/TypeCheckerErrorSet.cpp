/**
 * @file TypeCheckerErrorSet.cpp
 * @brief Closed error sets (F-15b, #406, FREEZE.md §6.18 / F-ERR-4): which
 *        errors an expression can give, and whether the function lists them.
 */

#include "diagnostics/Errors.h"
#include "frontend/AST.h"
#include "resolve/SymbolTable.h"
#include "sema/Decisions.h"
#include "sema/SpanLabels.h"
#include "sema/TypeChecker.h"
#include "sema/TypeCheckerInternal.h"

namespace {

std::shared_ptr<ResolverFunctionSymbol> calleeOf(const ExprAST *E) {
  if (const auto *C = dynamic_cast<const FuncCallExprAST *>(E))
    return sem::resolvedCallTarget(*C);
  if (const auto *C = dynamic_cast<const MethodCallExprAST *>(E))
    return sem::resolvedCallTarget(*C);
  if (const auto *B = dynamic_cast<const BinaryExprAST *>(E))
    return sem::operatorTarget(*B);
  if (const auto *U = dynamic_cast<const UnaryExprAST *>(E))
    return sem::operatorTarget(*U);
  if (const auto *A = dynamic_cast<const ArrayAccessExprAST *>(E))
    return sem::indexGetTarget(*A);
  return nullptr;
}

std::shared_ptr<const TurfVariantType> variantsOf(const std::string &Type) {
  return Symbols() ? std::dynamic_pointer_cast<const TurfVariantType>(Symbols()->LookupType(Type))
                   : nullptr;
}

// What of Found is not in Allowed. A whole type counts as listed when each of
// its variants is, and only the variants left out are named when some are.
std::vector<ErrorSet::Item> unlisted(const ErrorSet &Found, const ErrorSet &Allowed) {
  std::vector<ErrorSet::Item> Out;
  for (const auto &Item : Found.Items) {
    if (Allowed.lists(Item.Type, Item.Variant))
      continue;
    const auto Type = Item.Variant.empty() ? variantsOf(Item.Type) : nullptr;
    std::vector<ErrorSet::Item> Missing;
    if (Type)
      for (const auto &V : Type->getVariants())
        if (!Allowed.lists(Item.Type, V))
          Missing.push_back({Item.Type, V});
    if (!Type || Missing.size() == Type->getVariants().size())
      Out.push_back(Item);
    else
      Out.insert(Out.end(), Missing.begin(), Missing.end());
  }
  return Out;
}

std::string listed(const ErrorSet &Names, const std::vector<ErrorSet::Item> &Items) {
  std::string Out;
  for (size_t I = 0; I < Items.size(); ++I)
    Out += (I == 0 ? "`" : I + 1 == Items.size() ? " and `" : ", `") + Names.shown(Items[I]) + "`";
  return Out;
}

// An error the set lists, written as the value a `return` takes.
std::string exampleOf(const ErrorSet &Set) {
  if (Set.Items.empty())
    return "...";
  const auto &Item = Set.Items.front();
  const auto Type = variantsOf(Item.Type);
  if (!Type || Type->getVariants().empty())
    return Set.shown(Item);
  const std::string Variant = Item.Variant.empty() ? Type->getVariants().front() : Item.Variant;
  const auto *Info = Type->getVariantInfo(Variant);
  return Set.shown({Item.Type, Variant}) + (Info && !Info->Fields.empty() ? "(...)" : "");
}

} // namespace

ErrorSetPtr TypeChecker::errorsOfCall(const ExprAST *Call) const {
  const auto Callee = calleeOf(Call);
  return Callee ? Callee->Errors : nullptr;
}

ErrorSetPtr TypeChecker::errorsOfSubject(const ExprAST *Subject) const {
  const auto *V = dynamic_cast<const VariableExprAST *>(Subject);
  const auto &Sym = V ? sem::resolvedSymbol(*V) : nullptr;
  return Sym ? Sym->Errors : nullptr;
}

ErrorSetPtr TypeChecker::errorsOfValue(const ExprAST *E) const {
  // `E::V`, or `E::V(...)` with its payload or message.
  const auto *Made = dynamic_cast<const FuncCallExprAST *>(E);
  const auto *Variant =
      dynamic_cast<const ScopeAccessExprAST *>(Made ? Made->getCallee() : E);
  if (Variant && sem::resolvedKind(*Variant) == ScopeAccessKind::ErrorVariantRef)
    return std::make_shared<const ErrorSet>(
        ErrorSet{{{sem::leftName(*Variant), Variant->getRightName()}}});

  // `c give a otherwise b`: either.
  if (const auto *If = dynamic_cast<const IfExprAST *>(E); If && If->getElseBody()) {
    auto All = std::make_shared<ErrorSet>();
    std::vector<const ExprAST *> Values{If->getElseBody()};
    for (const auto &B : If->getBranches())
      Values.push_back(B.Body.get());
    for (const ExprAST *V : Values) {
      const auto One = errorsOfValue(V);
      if (!One)
        return nullptr;
      All->Items.insert(All->Items.end(), One->Items.begin(), One->Items.end());
    }
    return All;
  }

  // A value of a declared error type is any of its variants. Else an `err`.
  const TurfTypePtr T = getType(E);
  if (T && !T->isAnyError())
    return std::make_shared<const ErrorSet>(ErrorSet{{{T->getName(), ""}}});
  return errorsOfSubject(E);
}

void TypeChecker::requireListedErrors(const ExprAST *E, SourceLocation Loc,
                                      const ErrorSetPtr &Found, bool Passed) {
  const FuncDefExprAST *Fn = FuncStack_.empty() ? nullptr : FuncStack_.back();
  const ErrorSetPtr Allowed = Fn ? sem::errorSet(*Fn) : nullptr;
  if (!Allowed)
    return;
  const auto Unlisted = Found ? unlisted(*Found, *Allowed) : std::vector<ErrorSet::Item>{};
  if (Found && Unlisted.empty())
    return;

  const std::string Name = "`" + TypeIdentity::bareName(sem::sourceName(*Fn)) + "`";
  const auto Callee = Passed ? calleeOf(E) : nullptr;
  const std::string Called =
      Callee ? "`" + TypeIdentity::bareName(Callee->BaseName) + "`" : "this call";
  const std::string Convert = "`... recover as err run { return " + exampleOf(*Allowed) + "; }`";

  std::string Problem, Hint;
  if (!Found) {
    Problem = Passed ? "This passes on any error " + Called + " returns, because " + Called +
                           " does not list its errors, and " + Name + " lists the only ones it returns."
                     : "This can be any error, because the call it came from does not list its errors, and " +
                           Name + " lists the only ones it returns.";
    Hint = "Return an error the set lists instead, as in " + Convert +
           (Callee ? ", or give " + Called + " an error set too." : ".");
  } else {
    const bool One = Unlisted.size() == 1;
    Problem = (Passed ? "This passes on " + listed(*Found, Unlisted) + " from " + Called
                      : "This returns " + listed(*Found, Unlisted)) +
              ", and " + Name + " does not list " + (One ? "it." : "them.");
    Hint = "Add " + listed(*Found, Unlisted) + " to the error set of " + Name +
           (Passed ? ", or return an error it lists instead, as in " + Convert + "."
                   : ", or return an error it lists.");
  }
  std::vector<RelatedLocation> Related;
  if (Fn->ErrorSet)
    Related.push_back({Fn->ErrorSet->Loc, Name + " lists its errors here"});
  reportError(SpanLabels::spanOf(E, Loc), ErrCode::ErrorOutsideSet, Problem, Related, Hint, "");
}

void TypeChecker::rejectUnlistedPattern(const ExprAST *Pat, const ErrorSet &Listed,
                                        SourceLocation Where) {
  if (const auto *Or = dynamic_cast<const OrPatternExprAST *>(Pat)) {
    for (const auto &A : Or->getAlternatives())
      rejectUnlistedPattern(A.get(), Listed, Where);
    return;
  }
  const auto *EV = dynamic_cast<const ErrorVariantPatternExprAST *>(Pat);
  const auto *Head = EV ? dynamic_cast<const ScopeAccessExprAST *>(EV->getHead()) : nullptr;
  if (!Head)
    return;
  const ErrorSet::Item Item{sem::leftName(*Head), Head->getRightName()};
  const auto Type = variantsOf(Item.Type);
  if (!Type || !Type->isUserError() || !Type->hasVariant(Item.Variant) ||
      Listed.lists(Item.Type, Item.Variant))
    return;
  InvalidPatternError(SpanLabels::spanOf(Pat, Where),
                      "This pattern can never match, because the call it handles does not list `" +
                          TypeIdentity::bareName(Item.Type) + "::" + Item.Variant + "`.",
                      "Delete it. The call lists only " + listed(Listed, Listed.Items) + ".")
      .raise();
}
