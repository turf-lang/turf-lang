#ifndef ANALYSIS_FACTS_H
#define ANALYSIS_FACTS_H

// Facts the semantic passes record about AST nodes for the passes after them,
// keyed by ExprAST::getNodeID() instead of flags on the nodes (F-S4a's side
// table, docs/planning/ARCHITECTURE_SIMPLIFICATION.md). Owned by a compilation
// like its symbol table (F-S2): the driver's compile and each query-facade
// analysis own one and make it current with an AnalysisFactsScope, so a nested
// analysis (a compiler fix's re-check) never sees the outer one's facts.

#include "frontend/Lexer.h" // SourceLocation

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class FuncDefExprAST;

// Where the reference a function returns points, when every `return` that is
// not `null` returns one parameter or an address reached from it: the
// parameter's name, and the paths below it ("" for the parameter itself, `.f`,
// `.a[*]`). Param is empty when there is no such parameter. The paths are not
// checked against types: one may cross a reference and leave the object.
struct ReturnedFrom {
  std::string Param;
  std::unordered_set<std::string> Paths;
};

// What a function leaves behind in the objects its parameters refer to: each
// store of one parameter's reference (From, or for ByValue a reference inside
// a struct parameter, at FromPath) into what another one refers to (Into, at
// IntoPath), on some path through the function. A path is as in ReturnedFrom,
// with two segments of its own: `.?` for an unknown number of steps (`cur =
// cur.next` in a loop) and `.(kept)` for the inside of a collection. Into is
// empty for a store into a payload, with IntoPath `.(error)` for an error's.
struct StoredParam {
  std::string From, FromPath;
  bool ByValue = false;
  std::string Into, IntoPath;
  SourceLocation Loc;
};
struct StoredFrom {
  std::vector<StoredParam> Stores;
  // The (parameter, path) places every call overwrites with something else.
  std::set<std::pair<std::string, std::string>> Cleared;
};

struct AnalysisFacts {
  // EscapePass's fact about what a callee returns (F-MEM-5), found once per
  // function.
  std::unordered_map<const FuncDefExprAST *, ReturnedFrom> Returned;
  // Its other one: the parameters a callee stores (F-MEM-5).
  std::unordered_map<const FuncDefExprAST *, StoredFrom> Stored;

  // AN-6 (E181): an `int` expression converted to `double`, explicitly (`x to
  // double`) or implicitly (stored into, passed as, or returned as a double).
  // The value-range walk warns at each one it cannot prove within +-2^53.
  std::unordered_set<uint64_t> IntToDouble;

  // NM-2: the expressions the TypeChecker gave type `int` every time it
  // checked them. The value-range analysis trusts a range only for these: a
  // comparison against a `double` or an operand of unknown type narrows
  // nothing. A node also seen with another type (a generic body checked once
  // per instantiation) is never in IntExprs.
  std::unordered_set<uint64_t> IntExprs;
  std::unordered_set<uint64_t> NotIntExprs;

  void noteType(uint64_t Id, bool IsInt) {
    if (IsInt && !NotIntExprs.count(Id)) {
      IntExprs.insert(Id);
    } else if (!IsInt) {
      IntExprs.erase(Id);
      NotIntExprs.insert(Id);
    }
  }
  bool isInt(uint64_t Id) const { return IntExprs.count(Id) > 0; }

  // OPT-002 / NM-2: checks ValueRangePass proved can
  // never fire, so Codegen emits none (F-OPT-2: removal by proof only, never
  // by `-O` level). ProvenNoOverflow: a checked `int` `+`, `-`, `*`, `<<`,
  // unary `-`, `op=` or `++`/`--`, emitted as plain `nsw` arithmetic.
  // ProvenInBounds: an index into a fixed-size array, emitted without its
  // bounds check. A clone (a monomorphized body) has new node ids and is
  // marked by its own analysis.
  std::unordered_set<uint64_t> ProvenNoOverflow;
  std::unordered_set<uint64_t> ProvenInBounds;

  // F-S4a: the functions (FuncDefExprAST node ids) whose flow passes the
  // phase before Codegen already ran (runProgramFlowPasses()).
  std::unordered_set<uint64_t> FlowChecked;
  // Those among them whose CFG could not be built: a statement after a
  // `return`, or a `break` outside a loop. Codegen generates no body for one.
  std::unordered_set<uint64_t> MalformedFlow;
  // F-S4a: the `mut`/`immut` declarations whose shadowing (E152) the phase
  // before Codegen already checked.
  std::unordered_set<uint64_t> ShadowChecked;
  // Issue #362: the function locations ("file:line:col") E196 already
  // reported, so a generic function's instantiations warn once.
  std::unordered_set<std::string> EmptyBodyReported;
  // AN-4: a `&?T` variable or field path (`h.next`) the TypeChecker let
  // through where it must not be null -- passed, returned or stored as a
  // `&T`, or a field path read or called through. NullabilityPass proves it
  // non-null at that point or reports it (E081/E082). A clone has new ids
  // and is marked when it is checked.
  std::unordered_set<uint64_t> NeedsNonNull;
  // The `recover` expressions whose run block CFGBuilder made part of the
  // function's CFG (a branch from just before the statement holding it); a
  // pass walking that statement leaves the block to the CFG.
  std::unordered_set<uint64_t> RecoverBlockInCFG;
};

// The current compilation's facts, or null outside any.
AnalysisFacts *Facts();

// Whether the node with this id was proven to need no overflow / bounds
// check (false outside a compilation).
inline bool provenNoOverflow(uint64_t Id) {
  const AnalysisFacts *F = Facts();
  return F && F->ProvenNoOverflow.count(Id);
}
inline bool shadowChecked(uint64_t Id) {
  const AnalysisFacts *F = Facts();
  return F && F->ShadowChecked.count(Id);
}
inline bool flowChecked(uint64_t Id) {
  const AnalysisFacts *F = Facts();
  return F && F->FlowChecked.count(Id);
}
inline bool malformedFlow(uint64_t Id) {
  const AnalysisFacts *F = Facts();
  return F && F->MalformedFlow.count(Id);
}
inline bool needsNonNull(uint64_t Id) {
  const AnalysisFacts *F = Facts();
  return F && F->NeedsNonNull.count(Id);
}
// Records that the node with this id must be proven non-null (AN-4).
inline void markNeedsNonNull(uint64_t Id) {
  if (AnalysisFacts *F = Facts())
    F->NeedsNonNull.insert(Id);
}
inline bool recoverBlockInCFG(uint64_t Id) {
  const AnalysisFacts *F = Facts();
  return F && F->RecoverBlockInCFG.count(Id);
}
inline void markRecoverBlockInCFG(uint64_t Id) {
  if (AnalysisFacts *F = Facts())
    F->RecoverBlockInCFG.insert(Id);
}
inline bool provenInBounds(uint64_t Id) {
  const AnalysisFacts *F = Facts();
  return F && F->ProvenInBounds.count(Id);
}

class AnalysisFactsScope {
public:
  explicit AnalysisFactsScope(AnalysisFacts *F);
  ~AnalysisFactsScope();
  AnalysisFactsScope(const AnalysisFactsScope &) = delete;
  AnalysisFactsScope &operator=(const AnalysisFactsScope &) = delete;

private:
  AnalysisFacts *Saved;
};

#endif
