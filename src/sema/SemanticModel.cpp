#include "sema/SemanticModel.h"

#include <cstdio>
#include <cstdlib>

// Not an instance: the compilation owns its model, and this only names the
// innermost live scope's (SemanticModel.h).
static SemanticModel *CurrentModel = nullptr;

const FunctionSymbolList &SemanticModel::candidates(uint64_t NodeId,
                                                   OverloadSite S) const {
  static const FunctionSymbolList None;
  auto It = Candidates_.find(key(NodeId, S));
  return It != Candidates_.end() ? It->second : None;
}

const std::shared_ptr<ResolverFunctionSymbol> &
SemanticModel::target(uint64_t NodeId, OverloadSite S) const {
  static const std::shared_ptr<ResolverFunctionSymbol> None;
  auto It = Targets_.find(key(NodeId, S));
  return It != Targets_.end() ? It->second : None;
}

const GenericSubstitutionMap &SemanticModel::substitution(uint64_t NodeId) const {
  static const GenericSubstitutionMap None;
  auto It = Substitutions_.find(NodeId);
  return It != Substitutions_.end() ? It->second : None;
}

SemanticModel *Model() { return CurrentModel; }

SemanticModelScope::SemanticModelScope(SemanticModel *M) : Saved(CurrentModel) {
  CurrentModel = M;
}

SemanticModelScope::~SemanticModelScope() { CurrentModel = Saved; }

const SemanticModel &ReadModel() {
  static const SemanticModel Empty;
  return CurrentModel ? *CurrentModel : Empty;
}

SemanticModel &WriteModel() {
  if (!CurrentModel) {
    std::fputs("internal error: a semantic decision recorded outside any "
               "compilation (no SemanticModel in scope)\n", stderr);
    std::abort();
  }
  return *CurrentModel;
}
