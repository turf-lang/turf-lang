/**
 * @file ResolverErrorSet.cpp
 * @brief What the names in a function's error set mean (F-15b, #406,
 *        FREEZE.md §6.18 / F-ERR-4).
 */

#include "diagnostics/Errors.h"
#include "diagnostics/SuggestionIndex.h"
#include "resolve/Resolver.h"
#include "sema/Decisions.h"

namespace {

void raiseInvalidSet(SourceLocation Loc, const std::string &Problem, const std::string &Hint) {
  TypeError(Loc, ErrCode::InvalidErrorSet, Problem, Hint).raise();
}

} // namespace

ErrorSetPtr Resolver::resolveErrorSet(const FuncDefExprAST &Node, const std::string &Module,
                                      bool Report) const {
  if (!Node.ErrorSet)
    return nullptr;
  const WrittenErrorSet &Written = *Node.ErrorSet;
  auto Set = std::make_shared<ErrorSet>();

  if (Report) {
    const TurfType *Ret = sem::returnType(Node);
    if (Ret && !Ret->isErrorUnion()) {
      raiseInvalidSet(Written.Loc,
                      "This function returns `" + Ret->getName() +
                          "`, so it returns no error, and an error set lists the errors it can return.",
                      "Declare it as `: !" + Ret->getName() + " error { ... }`, or delete the set.");
      return nullptr;
    }
    if (Written.Entries.empty()) {
      raiseInvalidSet(Written.Loc, "This error set is empty, and a `!T` function can return an error.",
                      "List an error type or a variant, as in `error { ConfigError }`, or delete the set.");
      return nullptr;
    }
  }

  // The type a name means, error type or not. A name this file does not see
  // bare is read as `E::V` in an expression is (resolveScopeLeftType()): the
  // one public type of that name.
  auto TypeNamed = [&](const std::string &Qualifier, const std::string &Name) -> std::string {
    if (auto Id = tryResolveTypeSpelling(Qualifier, Name, Module))
      return *Id;
    if (!Qualifier.empty())
      return "";
    const auto All = SymTable_.identitiesWithBareName(Name);
    return All.size() == 1 && SymTable_.isTypeVisibleFrom(All.front(), Module) ? All.front() : "";
  };

  for (const auto &Entry : Written.Entries) {
    const auto &Path = Entry.Path;
    std::string Qualifier, Name, Variant;
    if (Path.size() == 3) {
      Qualifier = Entry.ModuleKey, Name = Path[1], Variant = Path[2];
    } else if (Path.size() == 2 && TypeNamed("", Path[0]).empty() &&
               SymTable_.hasModule(Entry.ModuleKey)) {
      Qualifier = Entry.ModuleKey, Name = Path[1];
    } else {
      Name = Path[0], Variant = Path.size() == 2 ? Path[1] : "";
    }

    std::string Type = TypeNamed(Qualifier, Name);
    if (!Report) {
      if (SymTable_.isErrorTypeName(Type))
        Set->Items.push_back({Type, Variant});
      continue;
    }

    if (Type.empty()) {
      const auto TypeParams = Node.getTypeOnlyParams();
      if (Path.size() == 1 &&
          std::find(TypeParams.begin(), TypeParams.end(), Name) != TypeParams.end()) {
        raiseInvalidSet(Entry.Loc,
                        "`" + Name + "` is a type parameter, and an error set lists error types by name.",
                        "List the error types the function returns, or delete the set.");
        continue;
      }
      // A variant without its type, the likely slip: every type it could be of.
      std::vector<std::string> Qualified, ErrorTypes;
      for (const auto &Id : SymTable_.getAllErrorTypeNames()) {
        if (!SymTable_.isTypeVisibleFrom(Id, Module))
          continue;
        ErrorTypes.push_back(TypeIdentity::bareName(Id));
        if (const auto ET = SymTable_.lookupErrorType(Id);
            Path.size() == 1 && ET && !ET->isBareForm() && ET->hasVariant(Name))
          Qualified.push_back("`" + TypeIdentity::bareName(Id) + "::" + Name + "`");
      }
      if (!Qualified.empty()) {
        std::sort(Qualified.begin(), Qualified.end());
        std::string Choices;
        for (size_t I = 0; I < Qualified.size(); ++I)
          Choices += (I == 0 ? "" : I + 1 == Qualified.size() ? " or " : ", ") + Qualified[I];
        raiseInvalidSet(Entry.Loc, "`" + Name + "` is a variant, and an error set names its error type too.",
                        "Write " + Choices + ".");
        continue;
      }
      const auto Id = resolveSpellingOrReport(Qualifier, Name, ErrorTypes, Entry.Loc);
      if (!Id)
        continue;
      Type = *Id;
    }
    if (!SymTable_.isErrorTypeName(Type)) {
      raiseInvalidSet(Entry.Loc, "`" + TypeIdentity::bareName(Type) + "` is not an error type.",
                      "List types declared with `error`, as in `error ConfigError { ... }`, or their variants.");
      continue;
    }
    const auto ET = SymTable_.lookupErrorType(Type);
    if (!Variant.empty() && ET && !ET->hasVariant(Variant)) {
      RankedSuggestions Suggestions;
      Suggestions.Local = SuggestionIndex::suggestVisible(Variant, ET->getVariantNames());
      NoSuchVariantError(Entry.Loc, "error", Type, Variant, Suggestions).raise();
      continue;
    }
    bool Repeated = false;
    for (const auto &Earlier : Set->Items) {
      const ErrorSet::Item This{Type, Variant};
      if (Earlier.Type != Type || (Earlier.Variant != Variant && !Earlier.Variant.empty() && !Variant.empty()))
        continue;
      const bool Same = Earlier.Variant == Variant;
      raiseInvalidSet(Entry.Loc,
                      Same ? "This error set lists `" + Set->shown(This) + "` twice."
                           : "This error set lists `" + TypeIdentity::bareName(Type) +
                                 "`, which is all of its variants, and `" +
                                 Set->shown(Variant.empty() ? Earlier : This) + "` too.",
                      Same ? "Delete one of the two." : "Keep the whole type, or only the variants you mean.");
      Repeated = true;
      break;
    }
    if (Repeated)
      continue;
    if (Node.isPublic()) {
      const std::string Shown = TypeIdentity::bareName(sem::functionName(Node));
      checkNoPrivateInPublic(Entry.Loc, Shown.find('.') != std::string::npos ? "method" : "function",
                             Shown, {TypeTable::named(Type).get()});
    }
    Set->Items.push_back({Type, Variant});
  }
  return Set;
}
