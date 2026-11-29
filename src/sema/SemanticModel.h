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

#include "sema/Types.h"

#include <cstdint>
#include <unordered_map>

class SemanticModel {
public:
  // The type the TypeChecker inferred for an expression, or null when it has
  // none (not checked, or the check failed). A node checked twice keeps the
  // last answer.
  TurfTypePtr typeOf(uint64_t NodeId) const {
    auto It = ExprTypes_.find(NodeId);
    return It != ExprTypes_.end() ? It->second : nullptr;
  }
  bool hasType(uint64_t NodeId) const { return ExprTypes_.count(NodeId) > 0; }
  void setType(uint64_t NodeId, TurfTypePtr Ty) { ExprTypes_[NodeId] = std::move(Ty); }

private:
  std::unordered_map<uint64_t, TurfTypePtr> ExprTypes_;
};

// The current compilation's model, or null outside any.
SemanticModel *Model();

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
