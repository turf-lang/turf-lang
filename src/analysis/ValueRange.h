#ifndef VALUE_RANGE_H
#define VALUE_RANGE_H

#include "analysis/CFG.h"
#include "resolve/SymbolTable.h"
#include <optional>
#include <unordered_map>
#include <vector>

// Simple value-range (constant) propagation pass. Tracks per-symbol constant
// values when they can be determined; otherwise marks them as unknown.
class ValueRangePass {
public:
  // Run the pass on the CFG: its warnings and errors, then the checks it
  // proves can never fire (AnalysisFacts::ProvenInBounds / ProvenNoOverflow),
  // which Codegen does not emit -- F-OPT-2: removal by proof only,
  // independent of the `-O` level. Both read one solution of the ranges.
  // `InitialAssigned` contains symbol IDs considered initialized (e.g.
  // parameters).
  void runOnCFG(CFG &Cfg, const std::vector<SymbolID> &InitialAssigned);

  // The second half alone, raising nothing: for a function the flow phase
  // left to Codegen (runProgramFlowPasses()), whose warnings and errors are
  // reported after its body is generated but whose proofs the body needs.
  // runOnCFG() on the same CFG then does not record them again.
  void markElidableChecks(CFG &Cfg);
};

#endif
