#include "sema/SemanticModel.h"

// Not an instance: the compilation owns its model, and this only names the
// innermost live scope's (SemanticModel.h).
static SemanticModel *CurrentModel = nullptr;

SemanticModel *Model() { return CurrentModel; }

SemanticModelScope::SemanticModelScope(SemanticModel *M) : Saved(CurrentModel) {
  CurrentModel = M;
}

SemanticModelScope::~SemanticModelScope() { CurrentModel = Saved; }
