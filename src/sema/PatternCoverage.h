#ifndef TURF_PATTERN_COVERAGE_H
#define TURF_PATTERN_COVERAGE_H

/**
 * @file PatternCoverage.h
 * @brief Which values the headers of a `compare` cover (F-14, FREEZE.md §6.17 / F-PAT-2).
 *
 * @details TypeChecker::visitCompare() asks two questions: is there a value no
 *          unguarded header matches (exhaustiveness, E093), and does a header
 *          match nothing the ones above it leave (an unreachable arm, E094).
 *          Both are one search, for a value that a pattern matches and a list
 *          of others do not, and the answer is that value, written as the
 *          pattern the reader should add: `Shape::Circle(_)`, `10..`.
 *
 *          Patterns are read after checkPattern() accepted them. One this
 *          cannot reason about (a header that is an arbitrary expression)
 *          covers nothing, so the answer errs towards "not covered".
 */

#include "sema/ErrorSet.h"
#include "sema/Types.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class ExprAST;

class PatternCoverage {
public:
  /// @p Subject is the type of the value matched, resolved (not a NamedType).
  /// @p Listed is for an error of any type: the ones that can arrive, or null
  /// when any can (ErrorSet.h).
  explicit PatternCoverage(TurfTypePtr Subject, const ErrorSetPtr &Listed = nullptr);
  ~PatternCoverage();

  /// Adds an UNGUARDED header. A guarded one may fail, so it covers nothing.
  void add(const ExprAST *Pattern);

  /// Whether the headers added so far match every value @p Pattern does.
  bool covers(const ExprAST *Pattern) const;

  /// What the headers added so far leave out, as patterns: one per enum
  /// variant or `bool` value, one per gap between ranges, `_` for a type whose
  /// values cannot be listed. Empty when they cover everything.
  std::vector<std::string> missing() const;

  /// The value of an integer or `char` literal, a leading `-` included.
  /// Nothing for any other expression, or an integer outside `int`.
  static std::optional<int64_t> literalValue(const ExprAST *E);

  struct Pat;
  struct ShapeSet;

private:
  TurfTypePtr Subject_;
  std::shared_ptr<const ShapeSet> Listed_;
  std::vector<std::shared_ptr<Pat>> Rows_;
};

#endif
