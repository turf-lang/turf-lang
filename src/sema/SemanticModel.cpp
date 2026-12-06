#include "sema/SemanticModel.h"

#include "frontend/AST.h"

#include <cstdio>
#include <cstdlib>

// Not an instance: the compilation owns its model, and this only names the
// innermost live scope's (SemanticModel.h).
static SemanticModel *CurrentModel = nullptr;

SemanticModel::SemanticModel() = default;
SemanticModel::~SemanticModel() = default;

const std::vector<ParamDecl> *SemanticModel::params(uint64_t NodeId) const {
  auto It = Params_.find(NodeId);
  return It != Params_.end() ? &It->second : nullptr;
}

void SemanticModel::setParams(uint64_t NodeId, std::vector<ParamDecl> Params) {
  Params_[NodeId] = std::move(Params);
}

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

const std::shared_ptr<VariableSymbol> &SemanticModel::symbol(uint64_t NodeId,
                                                            SymbolSlot S) const {
  static const std::shared_ptr<VariableSymbol> None;
  auto It = Symbols_.find(NodeId * 2 + static_cast<uint64_t>(S));
  return It != Symbols_.end() ? It->second : None;
}

const std::shared_ptr<ResolverFunctionSymbol> &SemanticModel::function(uint64_t NodeId) const {
  static const std::shared_ptr<ResolverFunctionSymbol> None;
  auto It = Functions_.find(NodeId);
  return It != Functions_.end() ? It->second : None;
}

const std::string &SemanticModel::moduleName(uint64_t NodeId) const {
  static const std::string None;
  auto It = ModuleNames_.find(NodeId);
  return It != ModuleNames_.end() ? It->second : None;
}

const std::vector<LambdaCapture> &SemanticModel::captures(uint64_t NodeId) const {
  static const std::vector<LambdaCapture> None;
  auto It = Captures_.find(NodeId);
  return It != Captures_.end() ? It->second : None;
}

const std::vector<TurfTypePtr> &SemanticModel::fieldTypes(uint64_t NodeId) const {
  static const std::vector<TurfTypePtr> None;
  auto It = FieldTypes_.find(NodeId);
  return It != FieldTypes_.end() ? It->second : None;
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
