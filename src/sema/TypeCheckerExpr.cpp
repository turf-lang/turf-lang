/**
 * @file TypeCheckerExpr.cpp
 * @brief Literal and operator-expression type checking: numbers, binary/unary/cast/assignment/compare.
 * @details Part of the TypeChecker pass (Issue #7), split from the original
 *          monolithic TypeChecker.cpp by category (mirrors AST.h's
 *          ASTExpr/ASTStmt/ASTDecl/ASTAccess split -- see
 *          docs/architecture/compiler_pipeline.md).
 *
 * @author a2ys
 * @copyright Copyright (c) 2026 TurfLang contributors.  Apache License.
 */

#include "frontend/Parser.h" // IsLibStdWarningLocation
#include "sema/Monomorphize.h"
#include "sema/Decisions.h"
#include "sema/PatternCoverage.h"
#include "sema/NullablePlace.h"
#include "sema/TypeChecker.h"
#include "analysis/AnalysisFacts.h"
#include "sema/SpanLabels.h"

// AST.h is needed for the full definition of every node type.
// It drags in LLVM headers, but TypeChecker itself does not use any LLVM API.
#include "frontend/AST.h"

#include "resolve/SymbolTable.h"

#include "diagnostics/Errors.h"
#include "diagnostics/SuggestionIndex.h"

#include "sema/Builtins.h"

#include "sema/TypeCheckerInternal.h"
#include "sema/TypeWalk.h" // SMP-002: shared containsOpenParam() walker

#include "llvm/ADT/SmallString.h" // `compare` pattern-key exact-value fingerprinting

#include <algorithm>
#include <cctype>
#include <cassert>
#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

// The hint for changing a module constant (`export immut` / `pub immut`):
// a module-level variable is always a constant, so `mut` is no answer there.
static std::string constantHint(const std::string &Name) {
  std::string Local = Name;
  for (char &C : Local)
    C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
  if (Local == Name)
    Local += "_copy";
  return "`" + Name + "` is a module constant, and a module-level variable is always one. "
         "Copy it into a local to change the value, as in `mut " + Local + " = " + Name + ";`.";
}

namespace {

// What `s to int` / `s to double` accept at run time
// (runtime/turfrt_convert.c, the same rules as strings::parse_int and
// parse_double), so a string literal that would always panic there is
// rejected here instead (E149).
bool isDigitChar(char C) { return C >= '0' && C <= '9'; }

bool literalConvertsToInt(const std::string &S) {
  size_t I = 0;
  bool Neg = false;
  if (I < S.size() && S[I] == '-') {
    Neg = true;
    ++I;
  }
  if (I == S.size())
    return false;
  // Accumulated as a negative number: INT64_MIN has no positive twin.
  const long long MinDiv10 = INT64_MIN / 10;
  const int MinLastDigit = -(INT64_MIN % 10);
  long long R = 0;
  for (; I < S.size(); ++I) {
    if (!isDigitChar(S[I]))
      return false;
    int D = S[I] - '0';
    if (R < MinDiv10 || (R == MinDiv10 && D > MinLastDigit))
      return false;
    R = R * 10 - D;
  }
  return Neg || R != INT64_MIN;
}

bool literalConvertsToDouble(const std::string &S) {
  size_t I = 0, Digits = 0;
  if (I < S.size() && S[I] == '-')
    ++I;
  while (I < S.size() && isDigitChar(S[I])) {
    ++I;
    ++Digits;
  }
  if (I < S.size() && S[I] == '.') {
    ++I;
    while (I < S.size() && isDigitChar(S[I])) {
      ++I;
      ++Digits;
    }
  }
  if (Digits == 0)
    return false;
  if (I < S.size() && (S[I] == 'e' || S[I] == 'E')) {
    ++I;
    if (I < S.size() && (S[I] == '+' || S[I] == '-'))
      ++I;
    size_t ExpDigits = 0;
    while (I < S.size() && isDigitChar(S[I])) {
      ++I;
      ++ExpDigits;
    }
    if (ExpDigits == 0)
      return false;
  }
  return I == S.size();
}

const VariableExprAST *findRootVariable(const ExprAST *Base) {
  while (Base) {
    if (auto *Var = dynamic_cast<const VariableExprAST *>(Base)) {
      return Var;
    } else if (auto *ArrAccess =
                   dynamic_cast<const ArrayAccessExprAST *>(Base)) {
      Base = ArrAccess->getBase();
    } else if (auto *Sl = dynamic_cast<const SliceExprAST *>(Base)) {
      // `nums[1..][0] = v` writes nums itself: a slice is a view.
      Base = Sl->getBase();
    } else if (auto *FieldAccess =
                   dynamic_cast<const FieldAccessExprAST *>(Base)) {
      Base = FieldAccess->getBase();
    } else {
      break;
    }
  }
  return nullptr;
}

// The only expression kinds Codegen knows how to produce a store address
// for (see each class's codegenLValue() override in AST.h/ASTAccess.h --
// everything else inherits the base class's `return nullptr`). Checked here,
// at TypeCheck time, so an invalid target (`true = 5;`, `break = 5;`) gets
// one clear, specific diagnostic instead of either a nonsensical generic
// type-mismatch message (see InvalidAssignmentTargetError's doc comment) or
// silently falling through to a null Value* deep in Codegen.
bool isAssignableLValue(const ExprAST *E) {
  return dynamic_cast<const VariableExprAST *>(E) ||
         dynamic_cast<const ArrayAccessExprAST *>(E) ||
         dynamic_cast<const FieldAccessExprAST *>(E);
}

// LANG-001: true for an ArrayAccessExprAST base type that can ONLY ever be
// indexed through `operator[]`/`operator[]=` -- i.e. everything except the
// three builtin-indexable kinds (real array, pointer, string). Deliberately
// NOT `T->isStruct() || T->isEnum()`: a monomorphized generic instantiation
// like `List<int>`/`Set<int>`/`Map<string, int>` is a GenericType (Types.h),
// a SIBLING of TurfStructType, not a subclass of it -- isStruct() is false
// for one, so that narrower check silently let a struct/enum-shaped
// diagnostic here miss every stdlib collection type entirely (confirmed
// live: fail_stdlib_set_no_index_set.tr crashed with Codegen's "Internal
// error: Base is not an array or pointer" ICE instead of raising the clean
// error this function exists to produce, until this widened to "not a
// builtin-indexable kind" instead of "is one of these two specific kinds").
bool needsOperatorIndex(const TurfType *T) {
  return T && !T->isArray() && !T->isPointer() && !T->isString();
}

// A short, human-readable description of what non-lvalue expression kind
// was found on the LHS of '=', for InvalidAssignmentTargetError's message.
std::string describeNonLValue(const ExprAST *E) {
  if (dynamic_cast<const BoolExprAST *>(E)) return "a boolean literal";
  if (dynamic_cast<const NumberExprAST *>(E)) return "a numeric literal";
  if (dynamic_cast<const StringExprAST *>(E)) return "a string literal";
  if (dynamic_cast<const CharExprAST *>(E)) return "a character literal";
  if (dynamic_cast<const NullExprAST *>(E)) return "`null`";
  if (dynamic_cast<const BreakExprAST *>(E)) return "the `break` keyword";
  if (dynamic_cast<const ContinueExprAST *>(E)) return "the `continue` keyword";
  if (dynamic_cast<const FuncCallExprAST *>(E) ||
      dynamic_cast<const MethodCallExprAST *>(E))
    return "a function call's result";
  return "this expression";
}

} // namespace


// ─── Literal visitors ─────────────────────────────────────────────────────────

void TypeChecker::visitNumber(NumberExprAST &Node) {
  // SEM-002 (FREEZE.md §6.2 row 8): a float literal whose decimal->binary
  // rounding overflowed to +/-inf is a hard error UNCONDITIONALLY --
  // unlike the int-literal-range checks (checkLiteralRepresentable()),
  // this doesn't depend on what destination the literal is acquiring, so
  // it belongs here rather than at each acquires-a-type call site.
  if (!Node.isInteger() && Node.overflowed()) {
#ifndef TYPECHECKER_NO_ERRORS
    FloatLiteralOverflowError(Node.getLoc(), Node.getSpelling()).raise();
#else
    throw std::runtime_error("FloatLiteralOverflowError");
#endif
  }
  setType(&Node, Node.isInteger() ? TurfInt() : TurfDouble());
}


void TypeChecker::visitBool(BoolExprAST &Node) {
  setType(&Node, TurfBool());
}


void TypeChecker::visitChar(CharExprAST &Node) {
  setType(&Node, TurfChar());
}


void TypeChecker::visitString(StringExprAST &Node) {
  setType(&Node, TurfString());
}


void TypeChecker::visitNull(NullExprAST &Node) {
  setType(&Node, TurfNull());
}


// ─── Variables & declarations ─────────────────────────────────────────────────

void TypeChecker::visitVariable(VariableExprAST &Node) {
  const std::string &Name = Node.getName();

  // A size parameter's read in an instantiation: the constant length.
  if (Node.SizeValue) {
    setType(&Node, TurfInt());
    return;
  }

  // LG-2: `name::<T>` names a generic function. On anything else the type
  // arguments have nothing to bind. (As a call's callee the name has neither
  // a symbol nor a function reference; visitFuncCall() checks the count.)
  if (!Node.TypeArgs.empty() &&
      !(sem::resolvedFunctionRef(Node) && !sem::resolvedFunctionRef(Node)->TypeParams.empty()) &&
      (sem::resolvedFunctionRef(Node) || sem::resolvedSymbol(Node) || sem::resolvedConstant(Node) ||
       LoopVarTypes_.count(Name))) {
    reportError(Node.getLoc(), ErrCode::WrongTypeArgumentCount,
                "`" + Name + "` " +
                    (sem::resolvedFunctionRef(Node)
                         ? std::string("is not generic, so it takes no type arguments.")
                         : std::string("is a variable, not a generic function, so it "
                                       "takes no type arguments.")),
                {}, "Remove the `::<...>` after `" + Name + "`.",
                "");
    setType(&Node, nullptr);
    return;
  }

  // 1. Check loop variable environment first (for-loop induction variables).
  //    These are not tracked by the Resolver's scope stack but are registered
  //    directly by visitFor() into LoopVarTypes_.
  auto LoopIt = LoopVarTypes_.find(Name);
  if (LoopIt != LoopVarTypes_.end()) {
    setType(&Node, LoopIt->second);
    return;
  }

  // 2. Read the type from the ResolvedSymbol pointer that the Resolver already
  //    attached to this node (Issue #5).  This is the primary lookup path
  //    in production (after the Resolver has run):
  if (sem::resolvedSymbol(Node) && sem::resolvedSymbol(Node)->Type) {
    setType(&Node, sem::resolvedSymbol(Node)->Type);
    return;
  }

  // 2a. An `export immut` constant (no ResolvedSymbol -- see its field's
  //     doc comment in AST.h; the Resolver sets ResolvedConstant instead).
  if (sem::resolvedConstant(Node) && sem::resolvedConstant(Node)->Type) {
    setType(&Node, sem::resolvedConstant(Node)->Type);
    return;
  }

  // 2b. A first-class function reference -- a bare name resolved by the
  //     Resolver to a real `fn` used as a VALUE (see ResolvedFunctionRef's
  //     doc comment in AST.h). Its type is the FuncType matching that
  //     function's own signature.
  if (sem::resolvedFunctionRef(Node)) {
    typeCaptureReads(Node);
    if (!inferLambdaSignature(Node)) {
      setType(&Node, nullptr);
      return;
    }
    if (!sem::resolvedFunctionRef(Node)->TypeParams.empty()) {
      typeGenericFunctionValue(Node);
      return;
    }
    setType(&Node, TypeTable::function(sem::resolvedFunctionRef(Node)->ReturnType,
                                              sem::resolvedFunctionRef(Node)->paramTypes()));
    return;
  }

  // 2b. Fallback: try a direct RST lookup.  This covers two cases:
  //     (a) Unit tests that call RST.declareVariable() directly without a
  //         Resolver pass (in production the RST scope stack is empty here).
  //     (b) Any variable the Resolver somehow missed but that the TypeChecker
  //         can still find in the remaining scope.
  if (auto Sym = RST_.lookupVariable(Name)) {
    setType(&Node, Sym->Type);
    return;
  }

  // 3. Module qualifier (e.g. `io` in `io.printline(...)`).
  //    Module names have no variable type — leave the type as null (unknown).
  if (!sem::resolvedModuleName(Node).empty()) {
    setType(&Node, nullptr);
    return;
  }

  // 4. Unknown variable — Resolver should have caught this already.
  //    Be permissive: insert nullptr so we don't emit a cascade error.
  setType(&Node, nullptr);
}


void TypeChecker::typeCaptureReads(VariableExprAST &Node) {
  if (Node.CaptureReads.empty())
    return;
  for (auto &Read : Node.CaptureReads) {
    Read->accept(*this);
#ifndef TYPECHECKER_NO_ERRORS
    const TurfTypePtr T = getType(Read.get());
    if (const auto *AT = dynamic_cast<const ::ArrayType *>(T.get()); AT && AT->isBorrowedView())
      StackReferenceCaptureError(SpanLabels::spanOf(&Node, Node.getLoc()), Read->getName(),
                                 /*IsView=*/true)
          .withRelated(toSourceLocation(sem::resolvedSymbol(*Read)->DeclLoc), "declared here")
          .raise();
#endif
  }
  auto *Lambda = const_cast<FuncDefExprAST *>(sem::resolvedFunctionRef(Node)->Decl);
  if (!Lambda || sem::captures(*Lambda).size() != Node.CaptureReads.size())
    return;
  // A generic lambda's captures are typed where its template is written (in
  // the generic function's own template, so `T` where `T` is captured); an
  // instantiation's clone gets them substituted, so a reference checked in
  // an instantiation of the function must not retype the template.
  const bool InTemplate = !FuncStack_.empty() && !FuncStack_.back()->getTypeParams().empty();
  if (!Lambda->getTypeParams().empty() && !InTemplate) {
    // An instantiation of the function: these are the clone's types.
    std::vector<TurfTypePtr> Types;
    for (const auto &Read : Node.CaptureReads)
      Types.push_back(getType(Read.get()));
    Monomorphize::recordLambdaCaptureTypes(Lambda, sem::resolvedWrittenList(Node, Node.TypeArgs),
                                           std::move(Types));
    return;
  }
  for (size_t I = 0; I < Node.CaptureReads.size(); ++I)
    if (TurfTypePtr T = getType(Node.CaptureReads[I].get()))
      sem::mutCaptures(*Lambda)[I].Type = T;
}

bool TypeChecker::isHandleType(const TurfType *T) {
  if (!T)
    return false;
  if (T->isReference() || T->isNullableReference() || T->isPointer() ||
      T->isNamed("ptr") || dynamic_cast<const OpaquePointerType *>(T))
    return true;
  // FREEZE F-COLL-1: a collection value names one shared collection.
  static const char *const Collections[] = {"List", "Map", "Set", "Stack", "Queue"};
  std::string Base;
  if (const auto *G = dynamic_cast<const GenericType *>(T))
    Base = G->getBaseName();
  else
    Base = T->getName();
  Base = Base.substr(0, Base.find('<'));
  if (const size_t P = Base.rfind("::"); P != std::string::npos)
    Base = Base.substr(P + 2);
  for (const char *C : Collections)
    if (Base == C)
      return true;
  return false;
}

void TypeChecker::rejectCaptureWrite(const VariableExprAST *Root, const ExprAST *Target,
                                     SourceLocation Loc) {
  if (!Root || !sem::resolvedSymbol(*Root) || !sem::resolvedSymbol(*Root)->IsCapture)
    return;
  if (Target != Root && isHandleType(sem::resolvedSymbol(*Root)->Type.get()))
    return;
#ifndef TYPECHECKER_NO_ERRORS
  CapturedVariableAssignmentError(SpanLabels::spanOf(Root, Loc), Root->getName())
      .withRelated(toSourceLocation(sem::resolvedSymbol(*Root)->DeclLoc), "declared here")
      .raise();
#else
  throw std::runtime_error("CapturedVariableAssignmentError: " + Root->getName());
#endif
}


void TypeChecker::visitBinary(BinaryExprAST &Node) {
  // Visit children first (bottom-up)
  if (Node.getLHS())
    const_cast<ExprAST *>(Node.getLHS())->accept(*this);
  if (Node.getRHS())
    const_cast<ExprAST *>(Node.getRHS())->accept(*this);

  // SL-6: an error from here on is about these operands (OperandScope_).
  OperandScopeGuard Scope(*this, &Node, Node.getLHS(), Node.getRHS());
  const TurfType *LhsTy = getType(Node.getLHS()).get();
  const TurfType *RhsTy = getType(Node.getRHS()).get();
  int Op = Node.getOp();

  // ── Unary `operator!` resolution (LANG-001) ──────────────────────────────
  // Checked BEFORE the ordinary `operator!=`/builtin '!=' handling below --
  // if this node is a user-written `!x` (IsDesugaredNot) and the operand's
  // type declares a unary `operator!`, that ALWAYS takes it: `!x` means
  // "apply unary not", never "compare x to the literal true" once a type
  // opts into its own unary-not meaning. See notOperatorCandidates()'s
  // doc comment (ASTExpr.h) for why this is layered onto the existing
  // desugared shape instead of a real UnaryExprAST('!', ...) node.
  if (Node.IsDesugaredNot && !sem::notOperatorCandidates(Node).empty() && LhsTy) {
    TurfTypePtr NotResultTy;
    for (const auto &C : sem::notOperatorCandidates(Node)) {
      TurfTypePtr R;
      if (matchOperatorOverload(C, {getType(Node.getLHS())}, /*RelaxSelf=*/false,
                                &Node, Node.getLoc(), R)) {
        if (sem::notOperatorTarget(Node)) {
          reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                      "More than one visible `operator!(" + LhsTy->getName() +
                          ")` matches here, so I cannot choose one.");
          break;
        }
        sem::setNotOperatorTarget(Node, C);
        NotResultTy = R;
      }
    }
    if (sem::notOperatorTarget(Node)) {
      setType(&Node, NotResultTy);
      return;
    }
  }

  // FREEZE §6.1: an operation on a template's own `T` is judged per
  // instantiation, when the clone is re-checked with `T` substituted
  // (Monomorphize.cpp), and reported at the call that asked for it.
  if (Node.IsDesugaredNot && isOpenTypeParam(LhsTy)) {
    setType(&Node, TurfBool());
    return;
  }

  // Without a user `operator!`, `!x` is logical not and needs a bool, though
  // its desugared `x != true` shape would otherwise compare any numeric `x`.
  if (Node.IsDesugaredNot && !sem::notOperatorTarget(Node) && LhsTy &&
      !LhsTy->isBool()) {
    reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                "I cannot use `!` on " + SpanLabels::aType(LhsTy) +
                    ": its operand must be a `bool`.",
                {},
                LhsTy->isErrorUnion()
                    ? std::string("A `") + LhsTy->getName() +
                          "` reports a failure as an error, not as `false`: handle it with "
                          "`recover`, as in `f() recover run { ... };`."
                : (LhsTy->isPointer() || LhsTy->isReference() || LhsTy->isNullableReference())
                    ? std::string("Write a comparison, e.g. `p == null` instead of `!p`.")
                    : std::string("Write a comparison, e.g. `n == 0` instead of `!n`."));
    setType(&Node, TurfBool());
    return;
  }

  // ── Operator overload resolution ─────────────────────────────────────────
  // Checked BEFORE the builtin bitwise/relational/exponent/arithmetic
  // dispatch below, for every whitelisted operator token. Safe to check
  // first rather than "builtin fast path first" (RFC §4.2's stated order):
  // Resolver::validateOperatorDecl() already hard-rejects any `operator`
  // declaration where BOTH operand types are builtin, so a user overload can
  // never shadow a builtin match here -- there is no ordering ambiguity to
  // resolve. Exact-type-match only (sameTypeExact, no numeric coercion).
  if (isOverloadableBinaryOp(Op) && !sem::operatorCandidates(Node).empty() &&
      LhsTy && RhsTy) {
    TurfTypePtr OpResultTy;
    for (const auto &C : sem::operatorCandidates(Node)) {
      TurfTypePtr R;
      if (matchOperatorOverload(C, {getType(Node.getLHS()), getType(Node.getRHS())},
                                /*RelaxSelf=*/false, &Node, Node.getLoc(), R)) {
        if (sem::operatorTarget(Node)) {
          // Two visible candidates with an identical operand-type signature
          // -- RFC §4.3's universal conflict rule, enforced here at the call
          // site (declaration-site detection needs RFC step 5's
          // TurfModule::registerFunction origin-tracking fix, out of scope
          // for this pass).
          reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                      "More than one visible `operator " + OpToDisplayString(Op) +
                          "(" + LhsTy->getName() + ", " + RhsTy->getName() +
                          ")` matches here, so I cannot choose one.");
          break;
        }
        sem::setOperatorTarget(Node, C);
        OpResultTy = R;
      }
    }
    if (sem::operatorTarget(Node)) {
      setType(&Node, OpResultTy);
      return;
    }
  }

  // FREEZE §6.1: no constraint syntax, so whether `T` supports `<`, `+` or
  // `&` is known only per instantiation; the clone's re-check decides. In
  // the template a comparison is a `bool` and anything else has the type of
  // its open operand, which is compatible with everything there.
  if (isOpenTypeParam(LhsTy) || isOpenTypeParam(RhsTy)) {
    const bool IsComparison = Op == '<' || Op == '>' || Op == TOK_EQ || Op == TOK_NEQ ||
                              Op == TOK_LEQ || Op == TOK_GEQ || Op == TOK_AND ||
                              Op == TOK_OR;
    setType(&Node, IsComparison ? TurfBool()
                                : getType(isOpenTypeParam(LhsTy) ? Node.getLHS()
                                                                 : Node.getRHS()));
    return;
  }

  // Determine operator category
  // Relational / logical: < > <= >= == != && ||
  // We encode multi-char tokens via the token enum (negative values) —
  // the parser uses the raw ASCII for single-char ops and negative token IDs
  // for compound ones.  We map the common ones here.
  //
  // Single-char relational: '<' (60) '>' (62)
  // Compound (token enum values, negative integers):
  //   TOK_EQ (-9), TOK_NEQ (-10), TOK_LEQ (-11), TOK_GEQ (-12)
  //   TOK_AND (-20), TOK_OR (-21)

  auto isRelational = [](int op) -> bool {
    return op == '<' || op == '>' ||
           op == -9  /*EQ*/  || op == -10 /*NEQ*/ ||
           op == -11 /*LEQ*/ || op == -12 /*GEQ*/ ||
           op == -20 /*AND*/ || op == -21 /*OR*/;
  };

  // Bitwise binary operators: &, |, ^, <<, >> — require integer operands.
  auto isBitwise = [](int op) -> bool {
    return op == '&' || op == '|' || op == '^' ||
           op == -79 /*TOK_LSHIFT*/ || op == -80 /*TOK_RSHIFT*/;
  };

  if (isBitwise(Op)) {
    bool lhsOk = !LhsTy || LhsTy->isNamed("int");
    bool rhsOk = !RhsTy || RhsTy->isNamed("int");

    if (!lhsOk) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "A bitwise operator needs `int` operands, and the left one is " +
                      SpanLabels::aType(LhsTy) + ".",
                  {}, "Convert the operand with `to int`, or use an arithmetic operator.");
    }
    if (!rhsOk) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "A bitwise operator needs `int` operands, and the right one is " +
                      SpanLabels::aType(RhsTy) + ".",
                  {}, "Convert the operand with `to int`, or use an arithmetic operator.");
    }
    setType(&Node, TurfInt());
    return;
  }

  if (isRelational(Op)) {
    TurfTypePtr Result = inferRelationalType(Node.getLoc(), Op, LhsTy, RhsTy);
    setType(&Node, Result ? Result : TurfBool());
    return;
  }

  // Exponentiation: ** (TOK_POWER = -78) — numeric operands. A double on
  // either side makes it double (llvm.pow); otherwise it is an exact,
  // overflow-checked int (EmitCheckedIntPow(), owner decision 2026-10-12:
  // pow() on doubles was wrong above 2^53).
  if (Op == -78 /*TOK_POWER*/) {
    if (LhsTy && !LhsTy->isNumeric()) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "`**` needs number operands, and the left one is " +
                      SpanLabels::aType(LhsTy) + ".",
                  {}, "Use an `int` or a `double` on each side of `**`.");
      setType(&Node, nullptr);
      return;
    }
    if (RhsTy && !RhsTy->isNumeric()) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "`**` needs number operands, and the right one is " +
                      SpanLabels::aType(RhsTy) + ".",
                  {}, "Use an `int` or a `double` on each side of `**`.");
      setType(&Node, nullptr);
      return;
    }
    bool AnyDouble = (LhsTy && LhsTy->isDouble()) || (RhsTy && RhsTy->isDouble());
    setType(&Node, AnyDouble ? TurfDouble() : TurfInt());
    return;
  }

  // Arithmetic / string: + - * / %
  TurfTypePtr Result;
  if (!inferArithmeticType(Node.getLoc(), Op, LhsTy, RhsTy, Result)) {
    setType(&Node, nullptr); // error already reported
    return;
  }
  setType(&Node, Result ? Result : TurfInt()); // fallback to int
}


void TypeChecker::visitUnary(UnaryExprAST &Node) {
  if (Node.getOperand())
    const_cast<ExprAST *>(Node.getOperand())->accept(*this);

  TurfTypePtr OperandTy = getType(Node.getOperand());
  int Op = Node.getOpcode();

  // ── Operator overload resolution ─────────────────────────────────────────
  // Mirrors visitBinary()'s identical block above -- checked BEFORE the
  // builtin numeric/bool/bitwise dispatch below, for the same reason:
  // Resolver::validateOperatorDecl() already hard-rejects an all-builtin
  // operand, so a user overload can never shadow a builtin match here.
  // Exact-type-match only (F-OP-1, sameTypeExact, no numeric coercion).
  if (isOverloadableUnaryOp(Op) && !sem::operatorCandidates(Node).empty() &&
      OperandTy) {
    TurfTypePtr OpResultTy;
    for (const auto &C : sem::operatorCandidates(Node)) {
      TurfTypePtr R;
      if (matchOperatorOverload(C, {OperandTy}, /*RelaxSelf=*/false, &Node,
                                Node.getLoc(), R)) {
        if (sem::operatorTarget(Node)) {
          reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                      "More than one visible `operator " + OpToDisplayString(Op) + "(" +
                          OperandTy->getName() + ")` matches here, so I cannot choose one.");
          break;
        }
        sem::setOperatorTarget(Node, C);
        OpResultTy = R;
      }
    }
    if (sem::operatorTarget(Node)) {
      setType(&Node, OpResultTy);
      return;
    }
  }

  // FREEZE §6.1: judged per instantiation (see visitBinary()).
  if (isOpenTypeParam(OperandTy.get())) {
    setType(&Node, Op == '!' ? TurfBool() : OperandTy);
    return;
  }

  if (Op == '-' || Op == '+') {
    // Negation / unary plus: operand must be numeric. Unary '+' is a no-op
    // on every numeric type (added purely for symmetry with '-' -- e.g.
    // `+5` next to `-5`); still type-checked the same way so `+"str"` is
    // rejected rather than silently passing the string through.
    if (OperandTy && !OperandTy->isNumeric()) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "The unary `" + std::string(1, static_cast<char>(Op)) +
                      "` needs a number, and I found " +
                      SpanLabels::aType(OperandTy) + ".",
                  {}, "Use it on an `int` or a `double`.");
      setType(&Node, nullptr);
      return;
    }
    setType(&Node, OperandTy ? OperandTy : TurfInt());
    return;
  }

  if (Op == '!') {
    // Logical not: always produces bool
    setType(&Node, TurfBool());
    return;
  }

  if (Op == '~') {
    // Bitwise NOT: operand must be int
    if (OperandTy && !OperandTy->isNamed("int")) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "`~` needs an `int`, and I found " + SpanLabels::aType(OperandTy) + ".",
                  {}, "Convert the operand with `to int` first.");
      setType(&Node, nullptr);
      return;
    }
    setType(&Node, TurfInt());
    return;
  }

  // Unknown unary op: propagate operand type
  setType(&Node, OperandTy);
}


void TypeChecker::forgetMachineNarrowing(const ExprAST *Place) {
  const auto *Var = dynamic_cast<const VariableExprAST *>(Place);
  if (!Var)
    return;
  for (auto &Frame : MachineNarrowStack_)
    if (Frame.VarName == Var->getName())
      Frame.Known = false;
}

// A size parameter is a constant in each instantiation: nothing can write it
// or take its address. True if it reported.
static bool rejectSizeParamPlace(const ExprAST *Target, SourceLocation Loc,
                                 const char *What) {
  const auto *V = dynamic_cast<const VariableExprAST *>(Target);
  if (!V || !V->SizeValue)
    return false;
  TypeError(Loc, ErrCode::SizeParameter,
            "`" + V->getName() + "` is a size parameter, so it cannot be " + What + ".",
            "Copy it into a local first: `mut n: int = " + V->getName() + ";`.")
      .raise();
  return true;
}

void TypeChecker::visitAddressOf(AddressOfExprAST &Node) {
  if (rejectSizeParamPlace(Node.getOperand(), Node.getLoc(), "referenced with `&`")) {
    setType(&Node, nullptr);
    return;
  }
  // Recurse into the operand so its type is inferred first.
  if (Node.getOperand())
    const_cast<ExprAST *>(Node.getOperand())->accept(*this);
  // A reference can move the value without a `.transition` on its name.
  forgetMachineNarrowing(Node.getOperand());

  TurfTypePtr OperandTy = getType(Node.getOperand());
  if (!OperandTy) {
    setType(&Node, nullptr);
    return;
  }
  // E122 (F-S4a: raised here, before Codegen, so `--check` sees it): only a
  // variable, a field or an element has an address. An `operator[]` read
  // returns its element by value, so it has none either. Codegen keeps its
  // own check (AddressOfExprAST::codegen()) as the backstop.
  {
    const ExprAST *Op = Node.getOperand();
    const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(Op);
    const bool Addressable = dynamic_cast<const VariableExprAST *>(Op) ||
                             dynamic_cast<const FieldAccessExprAST *>(Op) ||
                             (AA && !sem::indexGetTarget(*AA));
    if (!Addressable) {
      reportError(Node.getLoc(), ErrCode::NonAddressableExpression,
                  "I cannot take the address of this expression: only a "
                  "variable, a struct field or an array element has one.", {},
                  "Store the result in a variable and take the variable's address.");
      setType(&Node, nullptr);
      return;
    }
  }
  // &expr produces a TurfReferenceType wrapping the operand's type (issue
  // #238 -- a breaking retype: this used to produce a raw TurfPointerType).
  // Codegen is unaffected -- AddressOfExprAST::codegen() just returns the
  // operand's lvalue address either way, and &T's LLVM representation is
  // identical to T*'s (see TurfReferenceType's own doc comment, Types.h).
  // Always sound: the operand went through codegenLValue() (an existing
  // named variable/field/array element's real storage), so the resulting
  // address is never null.
  setType(&Node, TypeTable::reference(OperandTy));
}


const ArrayAccessExprAST *
TypeChecker::operatorIndexTemporaryRoot(const ExprAST *Place) {
  // Is the value at E reached through a pointer/reference? Then whatever is
  // written below E lands in the pointee, not in a copy.
  auto IsPointerValued = [&](const ExprAST *E) {
    TurfTypePtr T = getType(E);
    return T && T->isPointer();
  };

  const ExprAST *E = Place;
  while (E) {
    if (const auto *AA = dynamic_cast<const ArrayAccessExprAST *>(E)) {
      // An `operator[]` READ is a call that returns the element by value.
      if (sem::indexGetTarget(*AA))
        return IsPointerValued(AA) ? nullptr : AA;
      // A builtin index: addressable storage, unless it indexes a pointer
      // (then the element is the pointee's), in which case there is nothing
      // to find. Otherwise the array lives inside whatever its base is.
      if (IsPointerValued(AA->getBase()))
        return nullptr;
      E = AA->getBase();
    } else if (const auto *FA = dynamic_cast<const FieldAccessExprAST *>(E)) {
      // `p.x` with `p` a pointer/reference writes through `p`.
      if (IsPointerValued(FA->getBase()))
        return nullptr;
      E = FA->getBase();
    } else {
      return nullptr; // a variable, a call result, ...: not this check's job
    }
  }
  return nullptr;
}


bool TypeChecker::rejectOperatorTemporaryWrite(const ExprAST *Place,
                                               SourceLocation Loc,
                                               const std::string &What,
                                               bool PlaceIsStoreTarget) {
  // A RECEIVER or container that is itself pointer-valued is written through;
  // a store TARGET is the slot being assigned, so its own type says nothing.
  if (!PlaceIsStoreTarget) {
    TurfTypePtr T = getType(Place);
    if (T && T->isPointer())
      return false;
  }
  const ExprAST *Root = operatorIndexTemporaryRoot(Place);
  if (!Root)
    return false;
#ifndef TYPECHECKER_NO_ERRORS
  TurfTypePtr ElemTy = getType(Root);
  OperatorTemporaryWriteError(Loc, What, ElemTy ? ElemTy->getName() : "T").raise();
#else
  throw std::runtime_error("OperatorTemporaryWriteError");
#endif
  return true;
}


void TypeChecker::visitAssignment(AssignmentExprAST &Node) {
  if (rejectSizeParamPlace(Node.getLHS(), Node.getLoc(), "assigned")) {
    setType(&Node, nullptr);
    return;
  }
  if (Node.getLHS()) {
    IndexWriteTarget_ = dynamic_cast<const ArrayAccessExprAST *>(Node.getLHS());
    const_cast<ExprAST *>(Node.getLHS())->accept(*this);
    IndexWriteTarget_ = nullptr;
    forgetMachineNarrowing(Node.getLHS());
  }
  if (Node.getRHS())
    visitWithExpectedType(Node.getRHS(), getType(Node.getLHS()));

  if (Node.getLHS() && !isAssignableLValue(Node.getLHS())) {
#ifndef TYPECHECKER_NO_ERRORS
    InvalidAssignmentTargetError(Node.getLoc(),
                                 describeNonLValue(Node.getLHS()))
        .raise();
#else
    throw std::runtime_error("InvalidAssignmentTargetError");
#endif
    return;
  }

  // LEC-006: `bs[0].a = 50` writes into the copy `bs[0]` returned. A target
  // that is itself an `operator[]` access is the `[]=` path below, not this.
  {
    const auto *LAA = dynamic_cast<const ArrayAccessExprAST *>(Node.getLHS());
    TurfTypePtr LBase = LAA ? getType(LAA->getBase()) : nullptr;
    const bool IsOperatorIndex = LAA && LBase && needsOperatorIndex(LBase.get());
    if (!IsOperatorIndex)
      rejectOperatorTemporaryWrite(
          Node.getLHS(), Node.getLoc(),
          "I cannot assign to part of what an `operator[]` read returned: "
          "it is a copy, so the write would be lost.",
          /*PlaceIsStoreTarget=*/true);
  }

  TurfTypePtr LhsTy = getType(Node.getLHS());
  TurfTypePtr RhsTy = getType(Node.getRHS());

  // E144: rebinding a `mut` slice variable (`view = other[1..];`) to an
  // immutable array would let later writes through `view` change it.
  if (const auto *LV = dynamic_cast<const VariableExprAST *>(Node.getLHS())) {
    const auto *LArr = dynamic_cast<const ArrayType *>(LhsTy.get());
    if (LArr && LArr->getSize() < 0 && sem::getResolvedSymbol(*LV) &&
        !sem::getResolvedSymbol(*LV)->IsImmutable &&
        checkMutableViewSource(Node.getRHS(), Node.getLoc(), LV->getName())) {
      setType(&Node, nullptr);
      return;
    }
  }

  // An `err` keeps to the errors its call lists, which a `compare` counts on.
  if (const auto Listed = errorsOfSubject(Node.getLHS());
      Listed && RhsTy && RhsTy->isAnyError()) {
    const auto Given = errorsOfValue(Node.getRHS());
    if (!Given || !Listed->listsAll(*Given)) {
      reportError(SpanLabels::spanOf(Node.getRHS(), Node.getLoc()), ErrCode::TypeMismatch,
                  "I cannot assign this error to `" +
                      static_cast<const VariableExprAST *>(Node.getLHS())->getName() +
                      "`, because the call `" +
                      static_cast<const VariableExprAST *>(Node.getLHS())->getName() +
                      "` came from lists its errors, and this can be another one.",
                  {}, "Give the other error a name of its own.");
      setType(&Node, nullptr);
      return;
    }
  }

  const VariableExprAST *LHSVar = findRootVariable(Node.getLHS());
  // findRootVariable() unwraps FieldAccessExprAST/ArrayAccessExprAST down to
  // the base variable (e.g. 'u' in 'u.age = ...'), which is exactly what's
  // needed to find the ResolvedSymbol for the immutability check below --
  // but that base variable's OWN declaration location is only meaningful as
  // a "declared here" pointer for the "declared type" mismatch when the
  // LHS actually IS that variable directly. For 'u.age = "x"', 'u's
  // declaration line shows User's type, not 'age's declared type -- pointing
  // "declared here" at it implied the wrong thing entirely. StructField
  // carries no location of its own to point at instead (would need a new
  // field threaded through struct parsing), so the safest fix is to simply
  // not attach a location note when the LHS isn't the bare variable itself.
  const bool LHSIsBareVariable =
      dynamic_cast<const VariableExprAST *>(Node.getLHS()) != nullptr;

  // ── operator[]= overload resolution (LANG-001) ───────────────────────────
  // If the LHS is an `arr[i]` shape whose base is a struct (LhsTy is null
  // here for a write-only container -- see visitArrayAccess(), which only
  // ever gives ArrayAccessExprAST a real type via a matching `operator[]`
  // READ candidate or a builtin array/pointer/string), look for an exact
  // match against `operator[]=`'s own (self, index, value) signature using
  // the base/index's REAL types (not LhsTy, which doesn't describe this at
  // all) plus the RHS's type as the value operand. A genuine array/pointer/
  // string LHS never has any indexSetCandidates() to begin with (no
  // `operator[]=` can ever be declared with a builtin self type -- see
  // validateOperatorDecl()), so this is a pure no-op for every existing
  // (non-operator) assignment shape.
  bool HandledViaOperatorIndexSet = false;
  if (const auto *ArrAcc = dynamic_cast<const ArrayAccessExprAST *>(Node.getLHS())) {
    auto *MutableArrAcc = const_cast<ArrayAccessExprAST *>(ArrAcc);
    TurfTypePtr ArrBaseTy = getType(ArrAcc->getBase());
    TurfTypePtr ArrIndexTy = getType(ArrAcc->getIndex());
    if (!sem::indexSetCandidates(*ArrAcc).empty() && ArrBaseTy && ArrIndexTy && RhsTy) {
      for (const auto &C : sem::indexSetCandidates(*ArrAcc)) {
        TurfTypePtr Unused;
        // The site is the ArrayAccessExprAST, not the assignment: it is the
        // node Codegen reads indexSetTarget() from.
        if (matchOperatorOverload(C, {ArrBaseTy, ArrIndexTy, RhsTy},
                                  /*RelaxSelf=*/true, MutableArrAcc,
                                  MutableArrAcc->getLoc(), Unused)) {
          if (sem::indexSetTarget(*MutableArrAcc)) {
            reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                        "More than one visible `operator[]=(" + ArrBaseTy->getName() +
                            ", " + ArrIndexTy->getName() + ", " +
                            RhsTy->getName() + ")` matches here, so I cannot choose one.");
            break;
          }
          sem::setIndexSetTarget(*MutableArrAcc, C);
        }
      }
      HandledViaOperatorIndexSet = sem::indexSetTarget(*MutableArrAcc) != nullptr;
      // LEC-006: a `[]=` that takes its container by reference exists to
      // MUTATE it (Map: put() changes len/cap). If the container is itself
      // the by-value result of another `[]`, that mutation hits a copy.
      // A by-value self (List) writes through its shared buffer and is fine.
      if (HandledViaOperatorIndexSet &&
          !sem::indexSetTarget(*MutableArrAcc)->Params.empty() &&
          sem::indexSetTarget(*MutableArrAcc)->Params[0].Type &&
          sem::indexSetTarget(*MutableArrAcc)->Params[0].Type->isReference())
        rejectOperatorTemporaryWrite(
            ArrAcc->getBase(), Node.getLoc(),
            "I cannot assign through `operator[]=` on what another "
            "`operator[]` read returned: the container is a copy, so the "
            "write would be lost.",
            /*PlaceIsStoreTarget=*/false);
    }
    // A struct/enum base with no matching `operator[]=` (either none
    // declared, or none with this exact (base, index, value) signature) is
    // a clean type error here, not the "Internal error: Base is not an
    // array or pointer" ICE Codegen's codegenLValue() would otherwise hit --
    // same "clean error, not an ICE" bar fail_operator_not_visible.tr holds
    // ordinary binary operators to (tests/18_operator_overload/).
    if (!HandledViaOperatorIndexSet && ArrBaseTy &&
        needsOperatorIndex(ArrBaseTy.get())) {
      reportError(Node.getLoc(), ErrCode::ArgumentType,
                  "No `operator[]=` matches `" + ArrBaseTy->getName() +
                      "[" + (ArrIndexTy ? ArrIndexTy->getName() : "?") +
                      "] = " + (RhsTy ? RhsTy->getName() : "?") + "`.",
                  {}, "Declare an `operator[]=` that takes these types, or "
                      "convert the index or the element with `to`.");
    }
  }

  if (LhsTy && RhsTy && !HandledViaOperatorIndexSet) {
    if (RhsTy->isNull()) {
      if (!LhsTy->isPointer() && !LhsTy->isNamed("ptr") && !LhsTy->isNamed("void*")) {
        std::string VarName = LHSVar ? LHSVar->getName() : "";
#ifndef TYPECHECKER_NO_ERRORS
        {
          NullAssignmentError Err(Node.getLoc(), VarName, LhsTy->getName());
          if (LHSIsBareVariable && LHSVar && sem::resolvedSymbol(*LHSVar))
            Err.withRelated(toSourceLocation(sem::resolvedSymbol(*LHSVar)->DeclLoc),
                            "declared here");
          Err.raise();
        }
#else
        throw std::runtime_error("NullAssignmentError: " + VarName);
#endif
      }
    }
    // OVH-005: an untyped literal (`n = 5;` for an 'int32' n) acquires
    // 'int32' directly -- see untypedLiteralAcquiresInt32()'s doc comment.
    if (!typesCompatible(RhsTy.get(), LhsTy.get()) &&
        !literalAcquiresType(Node.getRHS(), LhsTy.get())) {
      std::vector<RelatedLocation> Related;
      if (LHSIsBareVariable && LHSVar && sem::resolvedSymbol(*LHSVar)) {
        // SEM-003 (§11.6's worked example): a `guess`-inferred variable's
        // declaration doesn't show its type in the source the way an
        // explicit annotation does, so the generic "declared here" note
        // would leave a reader to go re-read the initializer themselves --
        // name the inferred type directly instead.
        // DX-5: a written type is where the expectation came from, and
        // the span points at it.
        const VariableSymbol &Sym = *sem::resolvedSymbol(*LHSVar);
        if (Sym.WasGuessInferred) {
          Related.push_back({toSourceLocation(Sym.DeclLoc),
                             "'" + LHSVar->getName() + "' was inferred as '" +
                                 LhsTy->getName() + "' here"});
        } else if (Sym.TypeLoc.Line > 0 && Sym.TypeEndCol > Sym.TypeLoc.Col) {
          SourceLocation T = toSourceLocation(Sym.TypeLoc);
          T.EndLine = T.Line;
          T.EndCol = Sym.TypeEndCol;
          Related.push_back({T, "`" + LHSVar->getName() + "` is " +
                                    SpanLabels::aType(LhsTy.get()) +
                                    " because of this"});
        } else {
          Related.push_back({toSourceLocation(Sym.DeclLoc), "declared here"});
        }
      }
      // SLM-001 §16.3 item 3: surface a `guess`-inferred operand's resolved
      // type as a structured fact for the SLM prompt. Deliberately narrower
      // than "every operand's type" -- an EXPLICITLY annotated declaration's
      // type is already spelled out on its own source line (which the
      // pinned-context mechanism above already shows), so restating it here
      // would just be the same fact twice. A `guess`-inferred local is
      // different: the concrete type WasGuessInferred names is never written
      // anywhere in the source at all, so it is otherwise invisible to the
      // model no matter how much surrounding context it is shown.
      SLM::DiagnosticHints Hints;
      const auto *RHSVar = dynamic_cast<const VariableExprAST *>(Node.getRHS());
      if (LHSIsBareVariable && LHSVar && sem::resolvedSymbol(*LHSVar) &&
          sem::resolvedSymbol(*LHSVar)->WasGuessInferred)
        Hints.KnownTypes.push_back(
            "'" + LHSVar->getName() + "' (assignment target) was declared "
            "with 'guess' and inferred as '" + LhsTy->getName() + "'.");
      if (RHSVar && sem::resolvedSymbol(*RHSVar) &&
          sem::resolvedSymbol(*RHSVar)->WasGuessInferred)
        Hints.KnownTypes.push_back(
            "'" + RHSVar->getName() + "' (assigned value) was declared "
            "with 'guess' and inferred as '" + RhsTy->getName() + "'.");
      // Every other identifier in the assigned value (SLM C4): its type is
      // what the mismatch is about, and it may be declared out of sight.
      addIdentifierTypes(Node.getRHS(), Hints);
      Hints.Label = SpanLabels::thisIs(RhsTy.get());
      reportError(SpanLabels::spanOf(Node.getRHS(), Node.getLoc()),
                  codeForMismatch(RhsTy.get(), nullptr, ErrCode::TypeMismatch),
                  "I cannot assign " + SpanLabels::aType(RhsTy) + " to " +
                      (LHSIsBareVariable && LHSVar ? "`" + LHSVar->getName() + "`, which is "
                                                   : std::string("a place that holds ")) +
                      SpanLabels::aType(LhsTy) + ".",
                  Related,
                  hintForMismatch(
                      RhsTy.get(), nullptr,
                      hintForExpectedType(
                          (LHSIsBareVariable && LHSVar ? "`" + LHSVar->getName() + "`"
                                                       : std::string("This place")) +
                              " is " + SpanLabels::aType(LhsTy),
                          "assign it", RhsTy.get(), LhsTy.get(), /*Plural=*/false),
                      LhsTy.get()),
                  "", Hints);
    } else {
      // SEM-002 -- see visitVarDecl()'s identical comment (TypeCheckerDecl.cpp).
      checkLiteralRepresentable(Node.getRHS(), LhsTy.get(), Node.getLoc());
    }
  }

  // TYPE-002 (S14a): `h.items = List::default();` -- an ASSIGNMENT, not a
  // VarDeclExprAST initializer -- needs the identical ConstructedType
  // hand-off TypeChecker::visitVarDecl() already does (TypeCheckerDecl.cpp),
  // for the same reason: `List::default()`'s own static type is always the
  // bare NamedType("List") (U-5), so FuncCallExprAST::codegen()'s
  // construction branch has no other way to know it's building `List<int>`
  // specifically. Found live: this exact assignment shape (S12b/S13a's own
  // `Holder.items = List::default();` test pattern) crashed with "Cannot
  // allocate unsized type %List" once the shared template struct's own
  // codegen was skipped (S14a, this session) -- the construction fell back
  // to the now-permanently-opaque bare "List" struct instead of the real,
  // per-instantiation one.
  noteConstructed(Node.getRHS(), LhsTy);

  // The assignment expression type is the RHS type
  setType(&Node, RhsTy);

  if (LHSVar) {
    rejectCaptureWrite(LHSVar, Node.getLHS(), Node.getLoc());
    if (sem::resolvedSymbol(*LHSVar) && sem::resolvedSymbol(*LHSVar)->IsImmutable) {
#ifndef TYPECHECKER_NO_ERRORS
      ImmutableAssignmentError(SpanLabels::spanOf(LHSVar, Node.getLoc()), LHSVar->getName())
          .withRelated(toSourceLocation(sem::resolvedSymbol(*LHSVar)->DeclLoc),
                       "declared immutable here")
          .withMutableDeclarationFix(
              toSourceLocation(sem::resolvedSymbol(*LHSVar)->DeclLoc))
          .raise();
#else
      throw std::runtime_error("ImmutableAssignmentError: " + LHSVar->getName());
#endif
    } else if (sem::resolvedConstant(*LHSVar)) {
      // `export immut` constants are always immutable (export mut isn't
      // supported yet -- see ExportMutNotSupportedError) and have no
      // ResolvedSymbol to hang the check above off of.
#ifndef TYPECHECKER_NO_ERRORS
      ImmutableAssignmentError(SpanLabels::spanOf(LHSVar, Node.getLoc()), LHSVar->getName())
          .withRelated(constantLocation(*sem::resolvedConstant(*LHSVar)),
                       "declared immutable here")
          .withHint(constantHint(LHSVar->getName()))
          .raise();
#else
      throw std::runtime_error("ImmutableAssignmentError: " + LHSVar->getName());
#endif
    }
  }
}


void TypeChecker::visitCompoundAssignment(CompoundAssignmentExprAST &Node) {
  if (rejectSizeParamPlace(Node.getLHS(), Node.getLoc(), "assigned")) {
    setType(&Node, nullptr);
    return;
  }
  if (Node.getLHS())
    const_cast<ExprAST *>(Node.getLHS())->accept(*this);
  if (Node.getRHS())
    const_cast<ExprAST *>(Node.getRHS())->accept(*this);

  if (Node.getLHS() && !isAssignableLValue(Node.getLHS())) {
#ifndef TYPECHECKER_NO_ERRORS
    InvalidAssignmentTargetError(Node.getLoc(),
                                 describeNonLValue(Node.getLHS()))
        .raise();
#else
    throw std::runtime_error("InvalidAssignmentTargetError");
#endif
    return;
  }

  // LEC-006: `bs[0].n += 1` updates the copy `bs[0]` returned. (A target that
  // is itself an `operator[]` access is rejected by its own check below.)
  {
    const auto *LAA = dynamic_cast<const ArrayAccessExprAST *>(Node.getLHS());
    TurfTypePtr LBase = LAA ? getType(LAA->getBase()) : nullptr;
    if (!(LAA && LBase && needsOperatorIndex(LBase.get())))
      rejectOperatorTemporaryWrite(
          Node.getLHS(), Node.getLoc(),
          "I cannot update part of what an `operator[]` read returned: "
          "it is a copy, so the update would be lost.",
          /*PlaceIsStoreTarget=*/true);
  }

  OperandScopeGuard Scope(*this, &Node, Node.getLHS(), Node.getRHS()); // SL-6
  TurfTypePtr LhsTy = getType(Node.getLHS());
  TurfTypePtr RhsTy = getType(Node.getRHS());
  TurfTypePtr ResultTy;
  int Op = Node.getOpcode();

  // ── Operator overload resolution (F-OP-2's desugaring) ───────────────────
  // `a op= b` = `a = a op b` -- checked BEFORE the bitwise/`**`/arithmetic
  // builtin dispatch below for the identical reason visitBinary() checks
  // first: validateOperatorDecl() already hard-rejects an all-builtin
  // operand pair, so a user overload can never shadow a builtin match.
  // Exact-type-match only (F-OP-1). The LHS location was evaluated exactly
  // ONCE, above (`Node.getLHS())->accept(*this)`), same as every other
  // branch of this function -- there is no second evaluation to worry
  // about, unlike a literal `a = a op b` AST rewrite would have caused
  // (§13.5's explicit concern) if this had chosen that route instead.
  if (isOverloadableBinaryOp(Op) && !sem::operatorCandidates(Node).empty() &&
      LhsTy && RhsTy) {
    TurfTypePtr OpResultTy;
    for (const auto &C : sem::operatorCandidates(Node)) {
      TurfTypePtr R;
      if (matchOperatorOverload(C, {LhsTy, RhsTy}, /*RelaxSelf=*/false, &Node,
                                Node.getLoc(), R)) {
        if (sem::operatorTarget(Node)) {
          reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                      "More than one visible `operator " + OpToDisplayString(Op) + "=(" +
                          LhsTy->getName() + ", " + RhsTy->getName() +
                          ")` matches here, so I cannot choose one.");
          break;
        }
        sem::setOperatorTarget(Node, C);
        OpResultTy = R;
      }
    }
    if (sem::operatorTarget(Node)) {
      // F-OP-2: `a op= b` desugars to `a = a op b` -- the ASSIGNED type is
      // therefore the operator's OWN return type, not necessarily LhsTy
      // (mirrors ordinary compound assignment's own typesCompatible(
      // ResultTy, LhsTy) check further below, except an operator overload's
      // result must match the LHS's declared type exactly, the same "no
      // coercion" rule every other operator-overload call site enforces).
      if (OpResultTy && !sameTypeExact(OpResultTy.get(), LhsTy.get())) {
        reportError(Node.getLoc(), ErrCode::TypeMismatch,
                    "`operator " + OpToDisplayString(Op) + "` returns " +
                        SpanLabels::aType(OpResultTy) + ", which I cannot "
                        "store back in " + SpanLabels::aType(LhsTy) + ".",
                    {}, "Write the assignment out and convert with `to`: `x = (x " +
                        OpToDisplayString(Op) + " y) to " + LhsTy->getName() + ";`.");
      }
      setType(&Node, LhsTy);
      return;
    }
  }

  // FREEZE §6.1: judged per instantiation (see visitBinary()).
  if (isOpenTypeParam(LhsTy.get()) || isOpenTypeParam(RhsTy.get())) {
    setType(&Node, LhsTy);
    return;
  }

  // LANG-001 scope boundary: compound assignment THROUGH `operator[]`
  // (`myMap[k] += 1`) is deliberately not supported by this pass -- it would
  // need a read-modify-write through both `operator[]` and `operator[]=`
  // together, a genuinely separate feature from plain index read/write.
  // Caught here as a clean diagnostic rather than reaching Codegen's
  // CompoundAssignmentExprAST::codegen(), which calls LHS->codegenLValue()
  // unconditionally and would hit ArrayAccessExprAST::codegenLValue()'s
  // "Internal error: Base is not an array or pointer" ICE for a struct base
  // with no PHYSICAL address (see docs/development/changes/LANG-001.md's
  // Known pitfalls).
  if (const auto *ArrAcc = dynamic_cast<const ArrayAccessExprAST *>(Node.getLHS())) {
    TurfTypePtr ArrBaseTy = getType(ArrAcc->getBase());
    // Struct/enum base means this access is ALWAYS operator[]-mediated
    // (never a real array/pointer/string) -- checked directly on the
    // base's type, not on whether LhsTy came back null, because a
    // container that declares BOTH operator[] and operator[]= (the
    // common, symmetric case -- see 10_operator_index_get_set.tr) gives
    // LhsTy a perfectly real type (operator[]'s return type) here, which
    // would otherwise defeat a "LhsTy is null" check entirely.
    if (ArrBaseTy && needsOperatorIndex(ArrBaseTy.get())) {
      reportError(Node.getLoc(), ErrCode::UnsupportedOperation,
                  "I cannot use `" + OpToDisplayString(Op) + "=` through "
                  "`operator[]`.",
                  {}, "Write it out: `x[i] = x[i] " + OpToDisplayString(Op) + " y;`.");
      setType(&Node, RhsTy);
      return;
    }
  }

  // Bitwise compound-assign (&=, |=, ^=, <<=, >>=) -- same "int operands
  // only" rule as the plain binary form (visitBinary()'s isBitwise branch).
  // Skipping this and falling into the generic inferArithmeticType() call
  // below would silently accept e.g. `d &= 3.0;` for a double `d`: that
  // function only ever checks "both numeric" and bool/double promote to
  // int/double like ordinary arithmetic, so it would never reject the
  // double operand the way bitwise ops must.
  auto isBitwiseOp = [](int op) -> bool {
    return op == '&' || op == '|' || op == '^' ||
           op == TOK_LSHIFT || op == TOK_RSHIFT;
  };
  if (isBitwiseOp(Op)) {
    if (LhsTy && !LhsTy->isNamed("int")) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "A bitwise assignment needs `int` operands, and the left one is " +
                      SpanLabels::aType(LhsTy) + ".",
                  {}, "Convert the operand with `to int`, or use an arithmetic operator.");
    }
    if (RhsTy && !RhsTy->isNamed("int")) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "A bitwise assignment needs `int` operands, and the right one is " +
                      SpanLabels::aType(RhsTy) + ".",
                  {}, "Convert the operand with `to int`, or use an arithmetic operator.");
    }
    // LhsTy is set on Node below (unconditionally, same as every other
    // branch) -- nothing further to do here.
  } else if (Op == TOK_POWER) {
    // `**=` -- same numeric-operand rule as the plain `**` binary form.
    // Deliberately does NOT run the generic typesCompatible(ResultTy, LhsTy)
    // check below: with an int LHS and a double RHS, `**`'s result is double
    // (Codegen's CompoundAssignmentExprAST::codegen() lowers that through
    // llvm.pow and casts the result back down to LhsTy for the store), so
    // `x **= 2.5;` is valid on an int x -- the generic check would reject
    // that as "cannot assign double to int", which is wrong for this one
    // operator specifically. Int on both sides is exact (EmitCheckedIntPow()).
    if (LhsTy && !LhsTy->isNumeric()) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "`**=` needs number operands, and the left one is " +
                      SpanLabels::aType(LhsTy) + ".",
                  {}, "Use an `int` or a `double` on each side of `**=`.");
    }
    if (RhsTy && !RhsTy->isNumeric()) {
      reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                  "`**=` needs number operands, and the right one is " +
                      SpanLabels::aType(RhsTy) + ".",
                  {}, "Use an `int` or a `double` on each side of `**=`.");
    }
    // LhsTy is set on Node below (unconditionally, same as every other
    // branch) -- nothing further to do here.
  } else if (LhsTy && RhsTy && LhsTy->isInt32()) {
    // OVH-005 (docs/reference/variables_and_types.md §int32): int32 is
    // never itself an arithmetic result type -- inferArithmeticType()
    // always promotes an int32 operand to plain 'int' (the same
    // "int/bool arithmetic -> int" branch every other integer compound
    // assignment takes), so falling through to the generic path below
    // would report "Cannot assign value of type 'int' to variable of type
    // 'int32'" -- technically true, but it reads like an ordinary type
    // mismatch a wider RHS type could fix, when none ever could. Caught
    // here, before inferArithmeticType() runs at all, with a message that
    // says why and a concrete rewrite.
    const VariableExprAST *LHSVar_i32 = findRootVariable(Node.getLHS());
    std::string VarSpelling = LHSVar_i32 ? LHSVar_i32->getName() : "x";
    reportError(Node.getLoc(), ErrCode::UnsupportedOperation,
                "I cannot use `" + OpToDisplayString(Op) +
                    "=` on an `int32`: arithmetic on an `int32` gives an `int`.",
                {},
                "Write it out: `" + VarSpelling + " = (" + VarSpelling + " " +
                    OpToDisplayString(Op) + " y) to int32;`.");
  } else if (LhsTy && RhsTy) {
    if (inferArithmeticType(Node.getLoc(), Op, LhsTy.get(), RhsTy.get(), ResultTy)) {
      if (!typesCompatible(ResultTy.get(), LhsTy.get())) {
        const VariableExprAST *LHSVar_early = findRootVariable(Node.getLHS());
        std::vector<RelatedLocation> Related;
        if (LHSVar_early && sem::resolvedSymbol(*LHSVar_early))
          Related.push_back({toSourceLocation(sem::resolvedSymbol(*LHSVar_early)->DeclLoc),
                             "declared here"});
        reportError(Node.getLoc(), ErrCode::TypeMismatch,
                    "I cannot store " + SpanLabels::aType(ResultTy) + " back in " +
                        SpanLabels::aType(LhsTy) + ".",
                    Related);
      }
    }
  }

  setType(&Node, LhsTy);

  const VariableExprAST *LHSVar = findRootVariable(Node.getLHS());

  if (LHSVar) {
    rejectCaptureWrite(LHSVar, Node.getLHS(), Node.getLoc());
    if (sem::resolvedSymbol(*LHSVar) && sem::resolvedSymbol(*LHSVar)->IsImmutable) {
#ifndef TYPECHECKER_NO_ERRORS
      ImmutableAssignmentError(SpanLabels::spanOf(LHSVar, Node.getLoc()), LHSVar->getName())
          .withRelated(toSourceLocation(sem::resolvedSymbol(*LHSVar)->DeclLoc),
                       "declared immutable here")
          .withMutableDeclarationFix(
              toSourceLocation(sem::resolvedSymbol(*LHSVar)->DeclLoc))
          .raise();
#else
      throw std::runtime_error("ImmutableAssignmentError: " + LHSVar->getName());
#endif
    } else if (sem::resolvedConstant(*LHSVar)) {
#ifndef TYPECHECKER_NO_ERRORS
      ImmutableAssignmentError(SpanLabels::spanOf(LHSVar, Node.getLoc()), LHSVar->getName())
          .withRelated(constantLocation(*sem::resolvedConstant(*LHSVar)),
                       "declared immutable here")
          .withHint(constantHint(LHSVar->getName()))
          .raise();
#else
      throw std::runtime_error("ImmutableAssignmentError: " + LHSVar->getName());
#endif
    }
  }
}


void TypeChecker::visitPostfixExpr(PostfixExprAST &Node) {
  if (rejectSizeParamPlace(Node.getOperand(), Node.getLoc(), "changed with `++` or `--`")) {
    setType(&Node, nullptr);
    return;
  }
  if (Node.getOperand())
    const_cast<ExprAST *>(Node.getOperand())->accept(*this);

  const char *Dir = Node.IsPrefix ? "prefix" : "postfix";

  // LANG-001 follow-up: both directions now parse ANY assignable lvalue
  // (see PostfixExprAST's own doc comment, ASTExpr.h, and ParserCore.cpp's
  // prefix handling for why) instead of prefix being restricted to a bare
  // identifier at parse time -- so a non-lvalue operand (`++(a + b)`,
  // `(f())++`) is no longer caught by the parser and needs the same check
  // assignment/compound assignment already run, here instead.
  if (!isAssignableLValue(Node.getOperand())) {
#ifndef TYPECHECKER_NO_ERRORS
    InvalidAssignmentTargetError(Node.getLoc(),
                                 describeNonLValue(Node.getOperand()))
        .raise();
#else
    throw std::runtime_error("InvalidAssignmentTargetError");
#endif
    setType(&Node, nullptr);
    return;
  }

  // LEC-006: `bs[0].n++` updates the copy `bs[0]` returned.
  {
    const auto *OAA = dynamic_cast<const ArrayAccessExprAST *>(Node.getOperand());
    TurfTypePtr OBase = OAA ? getType(OAA->getBase()) : nullptr;
    if (!(OAA && OBase && needsOperatorIndex(OBase.get())))
      rejectOperatorTemporaryWrite(
          Node.getOperand(), Node.getLoc(),
          "I cannot update part of what an `operator[]` read returned: "
          "it is a copy, so the update would be lost.",
          /*PlaceIsStoreTarget=*/true);
  }

  TurfTypePtr OpTy = getType(Node.getOperand());
  std::string OpSpelling(1, static_cast<char>(Node.getOpcode()));

  // LANG-001 scope boundary: `++`/`--` THROUGH `operator[]` (`box[i]++`,
  // `++box[i]`) is deliberately not supported, same reasoning as compound
  // assignment through `operator[]` just above visitCompoundAssignment()'s
  // identical guard -- it would need operator[]/operator[]= chained
  // together, and PostfixExprAST::codegen() calls Operand->codegenLValue()
  // unconditionally, which would otherwise hit the same "Internal error:
  // Base is not an array or pointer" ICE for a struct base with no
  // physical address. A BUILTIN array/pointer/string base (needsOperator
  // Index() is false for those) is completely unaffected -- `++arr[0]` on
  // a plain `int[N]` works exactly like `arr[0]++` always did.
  if (const auto *ArrAcc = dynamic_cast<const ArrayAccessExprAST *>(Node.getOperand())) {
    TurfTypePtr ArrBaseTy = getType(ArrAcc->getBase());
    if (ArrBaseTy && needsOperatorIndex(ArrBaseTy.get())) {
      reportError(Node.getLoc(), ErrCode::UnsupportedOperation,
                  "I cannot use `" + OpSpelling + OpSpelling + "` through `operator[]`.",
                  {}, "Write it out: `x[i] = x[i] " + OpSpelling + " 1;`.");
      setType(&Node, OpTy);
      return;
    }
  }

  // ── Operator overload resolution (D21) ───────────────────────────────────
  // Exact match against (OperandType, int), for EITHER direction -- the
  // implicit "+1"/"-1" is always a plain `int`. The expression's OWN type
  // stays OpTy either way (only WHICH value -- old or new -- Codegen
  // returns differs by direction), but the overload's return type must
  // match OpTy exactly for the implicit store-back to be sound.
  bool HandledViaOperator = false;
  if (!sem::operatorCandidates(Node).empty() && OpTy) {
    TurfTypePtr IntTy = TurfInt();
    TurfTypePtr OpResultTy;
    for (const auto &C : sem::operatorCandidates(Node)) {
      TurfTypePtr R;
      if (matchOperatorOverload(C, {OpTy, IntTy}, /*RelaxSelf=*/false, &Node,
                                Node.getLoc(), R)) {
        OpResultTy = R;
        if (sem::operatorTarget(Node)) {
          reportError(Node.getLoc(), ErrCode::AmbiguousCall,
                      "More than one visible `operator " + OpSpelling + "(" +
                          OpTy->getName() + ", int)` matches this " + std::string(Dir) +
                          ", so I cannot choose one.");
          break;
        }
        sem::setOperatorTarget(Node, C);
      }
    }
    if (sem::operatorTarget(Node)) {
      if (OpResultTy && !sameTypeExact(OpResultTy.get(), OpTy.get())) {
        reportError(Node.getLoc(), ErrCode::TypeMismatch,
                    "`operator " + OpSpelling + "` returns " +
                        SpanLabels::aType(OpResultTy) + ", which I cannot store "
                        "back in " + SpanLabels::aType(OpTy) + " for `" + OpSpelling +
                        OpSpelling + "`.",
                    {}, "Write it out and convert with `to`: `x = (x " + OpSpelling +
                        " 1) to " + OpTy->getName() + ";`.");
      }
      HandledViaOperator = true;
    }
  }

  // OVH-005 (docs/reference/variables_and_types.md §int32): int32 is never
  // itself an arithmetic result type, so `++`/`--` (exactly `x = x +/- 1`)
  // has no legal lowering for it -- checked BEFORE the generic "requires a
  // numeric operand" rejection just below (int32 IS numeric, so that check
  // would silently pass it through) and, critically, BEFORE any Codegen is
  // reached at all: PostfixExprAST::codegen() (CodegenVar.cpp) unconditionally
  // builds its overflow-checked-add intrinsic call assuming an i64 operand,
  // and a genuinely i32-typed OldVal there produced invalid LLVM IR -- a
  // real internal compiler error, not a diagnosable one -- before this
  // check existed.
  // FREEZE §6.1: judged per instantiation (see visitBinary()).
  if (!HandledViaOperator && isOpenTypeParam(OpTy.get())) {
    setType(&Node, OpTy);
    return;
  }

  if (!HandledViaOperator && OpTy && OpTy->isInt32()) {
    const VariableExprAST *OperandVar = findRootVariable(Node.getOperand());
    std::string VarSpelling = OperandVar ? OperandVar->getName() : "x";
    reportError(Node.getLoc(), ErrCode::UnsupportedOperation,
                "I cannot use `" + OpSpelling + OpSpelling +
                    "` on an `int32`: arithmetic on an `int32` gives an `int`.",
                {},
                "Write it out: `" + VarSpelling + " = (" + VarSpelling + " " +
                    OpSpelling + " 1) to int32;`.");
    setType(&Node, OpTy);
    return;
  }

  if (!HandledViaOperator && OpTy && !OpTy->isNumeric()) {
    reportError(Node.getLoc(), ErrCode::ArithmeticOperand,
                "`" + std::string(OpSpelling) + OpSpelling + "` needs a number, and I found " +
                    SpanLabels::aType(OpTy) + ".",
                {}, "Use it on an `int` or a `double` variable.");
  }

  setType(&Node, OpTy);

  const VariableExprAST *LHSVar = findRootVariable(Node.getOperand());

  if (LHSVar) {
    rejectCaptureWrite(LHSVar, Node.getOperand(), Node.getLoc());
    if (sem::resolvedSymbol(*LHSVar) && sem::resolvedSymbol(*LHSVar)->IsImmutable) {
#ifndef TYPECHECKER_NO_ERRORS
      ImmutableAssignmentError(SpanLabels::spanOf(LHSVar, Node.getLoc()), LHSVar->getName())
          .withRelated(toSourceLocation(sem::resolvedSymbol(*LHSVar)->DeclLoc),
                       "declared immutable here")
          .withMutableDeclarationFix(
              toSourceLocation(sem::resolvedSymbol(*LHSVar)->DeclLoc))
          .raise();
#else
      throw std::runtime_error("ImmutableAssignmentError: " + LHSVar->getName());
#endif
    } else if (sem::resolvedConstant(*LHSVar)) {
#ifndef TYPECHECKER_NO_ERRORS
      ImmutableAssignmentError(SpanLabels::spanOf(LHSVar, Node.getLoc()), LHSVar->getName())
          .withRelated(constantLocation(*sem::resolvedConstant(*LHSVar)),
                       "declared immutable here")
          .withHint(constantHint(LHSVar->getName()))
          .raise();
#else
      throw std::runtime_error("ImmutableAssignmentError: " + LHSVar->getName());
#endif
    }
  }
}


// What `x to T` accepts between two types (visitCast()), apart from copying
// a value out of a reference: the numeric, char, enum, string and pointer
// conversions. Also read by the mismatch hints (#365), which offer a `to`
// only where one exists.
bool TypeChecker::conversionExists(const TurfType *Src, const TurfType *Dst) const {
  if (!Src || !Dst)
    return false;
  const std::string SrcName = Src->getName();
  const std::string DstName = Dst->getName();
  // An enum-typed operand may still be a bare NamedType here; resolve it as
  // the destination was.
  const TurfType *ResolvedSrc = Src;
  TurfTypePtr Holder;
  if (auto *NT2 = dynamic_cast<const NamedType *>(Src))
    if (Symbols())
      if ((Holder = Symbols()->LookupType(NT2->getName())))
        ResolvedSrc = Holder.get();
  const TurfType *ResolvedDst = Dst;
  TurfTypePtr DstHolder;
  if (auto *NT3 = dynamic_cast<const NamedType *>(Dst))
    if (Symbols())
      if ((DstHolder = Symbols()->LookupType(NT3->getName())))
        ResolvedDst = DstHolder.get();
  const bool SrcIsEnum = dynamic_cast<const TurfEnumType *>(ResolvedSrc) != nullptr;
  const bool DstIsEnum = dynamic_cast<const TurfEnumType *>(ResolvedDst) != nullptr;
  const bool SrcIsPtrLike = dynamic_cast<const TurfPointerType *>(Src) != nullptr ||
                            SrcName == "ptr" || SrcName == "string";
  const bool DstIsPtrLike = dynamic_cast<const TurfPointerType *>(Dst) != nullptr ||
                            DstName == "ptr" || DstName == "string";
  return SrcName == DstName ||
         (SrcName == "int" && DstName == "double") ||
         (SrcName == "double" && DstName == "int") ||
         (SrcName == "int32" && DstName == "int") ||
         (SrcName == "int" && DstName == "int32") ||
         (SrcName == "int32" && DstName == "double") ||
         (SrcName == "double" && DstName == "int32") ||
         (SrcName == "char" && DstName == "int") ||
         (SrcName == "int" && DstName == "char") ||
         (SrcIsEnum && DstName == "int") ||
         (SrcName == "int" && DstIsEnum) ||
         (SrcName == "string" && DstName == "int") ||
         (SrcName == "string" && DstName == "double") ||
         (SrcName == "int" && DstName == "string") ||
         (SrcName == "double" && DstName == "string") ||
         (SrcName == "bool" && DstName == "string") ||
         (SrcIsEnum && DstName == "string") ||
         (SrcName == "string" && DstIsEnum) ||
         (SrcName == "int" && dynamic_cast<const TurfPointerType *>(Dst) != nullptr) ||
         (SrcIsPtrLike && DstIsPtrLike);
}

void TypeChecker::visitCast(CastExprAST &Node) {
  // Visit the operand
  if (Node.getOperand())
    const_cast<ExprAST *>(Node.getOperand())->accept(*this);
  // A mistake in the value is underlined on the value; one in the
  // conversion itself on the whole `x to T`.
  const SourceLocation WholeAt = SpanLabels::spanOf(&Node, Node.getLoc());
  const SourceLocation OperandAt = SpanLabels::spanOf(Node.getOperand(), Node.getLoc());

  // A literal integer cast to an enum type was never checked against that
  // enum's actual variant range -- `99 to Color` (Color only has 3
  // variants) compiled and ran fine, producing a Color value with no
  // corresponding variant name at all (`c to int` came back 99). This is
  // deliberately narrow: only a compile-time-constant literal operand is
  // checked, since that's the only case where "is this value valid" is
  // even decidable here without runtime bounds checking (a genuinely
  // variable-valued cast, e.g. `x to Color` where x is computed, can't be
  // validated at compile time and is left alone, same as before).
  // ParseType() always parses a bare identifier as NamedType, never
  // resolving it to the real registered TurfEnumType (that resolution
  // normally happens via Symbols() elsewhere in the pipeline) --
  // and the Resolver only resolves the spelling to its identity
  // (sem::destType(), F-S3b), so the destination of `... to Color` is still
  // a NamedType by the time this runs, not TurfEnumType. Without looking it
  // up here first, the dynamic_cast below could never match, silently
  // defeating this whole check.
  TurfTypePtr DestTy = sem::destType(Node);
  noteIntToDouble(Node.getOperand(), DestTy.get()); // AN-6 (E181)
  // E140 (issue #260): nothing converts TO a slice -- a `T[N]` becomes one
  // only by being passed to a `T[]` parameter.
  if (checkUnsizedArrayPlacement(
          DestTy.get(), /*AllowAtTop=*/false, WholeAt,
          "A conversion",
          "Pass the array straight to the `T[]` parameter, which takes it as "
          "it is: nothing converts to an unsized array.")) {
    setType(&Node, nullptr);
    return;
  }
  if (auto *NT = dynamic_cast<const NamedType *>(DestTy.get())) {
    if (Symbols()) {
      if (auto Resolved = Symbols()->LookupType(NT->getName()))
        DestTy = Resolved;
    }
  }
  // A string literal whose conversion can only panic at run time.
  if (auto *Str = dynamic_cast<const StringExprAST *>(Node.getOperand())) {
    const std::string &Text = Str->getValue();
    const std::string Dest = DestTy->getName();
    std::string Kind, Hint;
    if (Dest == "int" && !literalConvertsToInt(Text)) {
      Kind = "an `int`";
      Hint = "Write the number itself, e.g. `42`, not `\"42\" to int`: `to int` "
             "takes an optional `-` and decimal digits, in the range of `int`.";
    } else if (Dest == "double" && !literalConvertsToDouble(Text)) {
      Kind = "a `double`";
      Hint = "Write the number itself, e.g. `2.5`, not `\"2.5\" to double`: "
             "`to double` takes an optional `-`, digits with at most one `.`, "
             "and an optional exponent (`1e3`).";
    } else if (auto *ET = dynamic_cast<const TurfEnumType *>(DestTy.get())) {
      const auto &Vs = ET->getVariants();
      if (std::find(Vs.begin(), Vs.end(), Text) == Vs.end()) {
        Kind = "a variant of `" + ET->getName() + "`";
        Hint = "Name the variant directly, e.g. `" + ET->getName() +
               "::" + (Vs.empty() ? std::string("X") : Vs.front()) + "`.";
      }
    }
    if (!Kind.empty())
      reportError(OperandAt, ErrCode::LiteralNeverConverts,
                  "\"" + Text + "\" is not " + Kind +
                      ", so this conversion would panic every time it runs.",
                  {}, Hint, "");
  }
  if (auto *ET = dynamic_cast<const TurfEnumType *>(DestTy.get())) {
    if (auto *Lit = dynamic_cast<const NumberExprAST *>(Node.getOperand())) {
      if (Lit->isInteger()) {
        long long V = Lit->getIntVal();
        if (V < 0 || V >= ET->numVariants()) {
          reportError(OperandAt, ErrCode::EnumValueOutOfRange,
                      std::to_string(V) + " is not a variant of the enum `" +
                          ET->getName() + "`, whose variants are 0 to " +
                          std::to_string(ET->numVariants() - 1) + ".",
                      {},
                      "Use one of the variants of `" + ET->getName() +
                          "` by name, e.g. `" + ET->getName() + "::" +
                          (ET->getVariants().empty() ? std::string("...")
                                                     : ET->getVariants().front()) +
                          "`.",
                      "");
        }
      }
    }
  }

  // `unsafe { }` gate (issue #238): a cast whose SOURCE or DESTINATION is a
  // raw ptr/T* type is one of the three explicitly-gated "uses"
  // (declaration, cast, dereference -- see FINAL_SPRINT.md's Track A) --
  // this is also the mechanism that lets a caller explicitly convert a raw
  // pointer into a `&T` (`somePtr to &T`) or vice versa, always inside
  // `unsafe { }`. Checked against the ORIGINAL (possibly-NamedType)
  // DestTypePtr, not the enum-resolved DestTy local above -- a struct/enum
  // cast target is never pointer-shaped either way, so this doesn't matter
  // for correctness, only for using the accurate as-written type.
  TurfTypePtr OperandTy = Node.getOperand() ? getType(Node.getOperand()) : nullptr;
  // `r to T` with `r: &T` copies the value out of the reference: explicit,
  // like every conversion, and the one way a value leaves a reference.
  const bool CopyOut = OperandTy && isCopyOut(OperandTy.get(), DestTy.get());
  // The method receiver is typed `S*` but is never null and never a forged
  // address, so `self to S` needs no `unsafe` (a program cannot declare a
  // variable named self; see visitMethodCall()).
  const auto *OperandVar = dynamic_cast<const VariableExprAST *>(Node.getOperand());
  const bool SelfCopy = CopyOut && OperandVar && OperandVar->getName() == "self";
  if (!checkUnsafeGate(sem::destType(Node).get(), WholeAt, &Node) && !SelfCopy)
    checkUnsafeGate(OperandTy.get(), WholeAt, &Node);
  // AN-1 (E192): an integer made into a pointer or a reference.
  if (OperandTy && (OperandTy->isInt() || OperandTy->isInt32()) && DestTy &&
      (DestTy->isPointer() || DestTy->isReference() || DestTy->isNullableReference()) &&
      !IsLibStdWarningLocation(Node.getLoc().Filename))
    IntToPointerCastWarning(Node.getLoc(), DestTy->getName()).emit();

  // `(get() to &Node)`: NullabilityPass proves `&?T -> &T` for a variable
  // or a field path operand only. Nothing narrows any other operand, so it
  // is E082.
  // AN-4: a field path (`h.next to &Node`) is narrowed like a variable;
  // NullabilityPass proves the marked operand or reports E082.
  if (OperandTy && OperandTy->isNullableReference() && DestTy &&
      ((DestTy->isReference() && !DestTy->isNullableReference()) || CopyOut) &&
      NullablePlace::isPlace(Node.getOperand()) &&
      !dynamic_cast<const VariableExprAST *>(Node.getOperand()))
    markNeedsNonNull(Node.getOperand()->getNodeID());
  if (OperandTy && OperandTy->isNullableReference() && DestTy &&
      ((DestTy->isReference() && !DestTy->isNullableReference()) || CopyOut) &&
      !NullablePlace::isPlace(Node.getOperand())) {
#ifndef TYPECHECKER_NO_ERRORS
    UnnarrowedNullableCastError(OperandAt,
                                UnnarrowedNullableCastError::NotAVariable{},
                                OperandTy->getName(), CopyOut)
        .raise();
#else
    throw std::runtime_error("UnnarrowedNullableCastError");
#endif
  }

  // Making a reference out of something that is not already a reference to
  // the same type (`0 to &N`, `s to &N`, `n to &M`) forges an address the
  // way `p to &N` from a raw pointer does, so it needs `unsafe` too (E130;
  // owner decision 2026-10-12, found by turf-fuzz: these faulted in safe
  // code). A raw-pointer operand was already gated above; `&T -> &?T` and
  // a narrowed `&?T -> &T` keep the pointee and stay safe.
  if (OperandTy && DestTy && (DestTy->isReference() || DestTy->isNullableReference()) &&
      !isRawPointer(OperandTy.get()) && !isUnsafeGateExempt(Node.getLoc(), &Node)) {
    const auto *SrcRef = dynamic_cast<const TurfPointerType *>(OperandTy.get());
    const auto *DstRef = static_cast<const TurfPointerType *>(DestTy.get());
    bool SamePointee =
        SrcRef && (OperandTy->isReference() || OperandTy->isNullableReference()) &&
        typesCompatible(SrcRef->getPointee().get(), DstRef->getPointee().get()) &&
        typesCompatible(DstRef->getPointee().get(), SrcRef->getPointee().get());
    if (!SamePointee && !typesCompatible(OperandTy.get(), DestTy.get()))
      reportError(WholeAt, ErrCode::RawPointerOutsideUnsafe,
                  "I cannot convert " + SpanLabels::aType(OperandTy) + " to the reference `" +
                      DestTy->getName() + "` outside an `unsafe` block: it may point at nothing.",
                  {},
                  RawPointerHintFor(Node.getLoc().Filename, "Wrap the conversion in `unsafe { }` if the address is valid."),
                  "");
  }

  // `r to string` with `r: &T` reinterprets the reference's address as a
  // string, so the bytes of T would be read as text (`&int` printed garbage).
  // It is the mirror of `string to &T` above and needs `unsafe` the same way.
  if (OperandTy && DestTy && (OperandTy->isReference() || OperandTy->isNullableReference()) &&
      DestTy->getName() == "string" && !isUnsafeGateExempt(Node.getLoc(), &Node))
    reportError(WholeAt, ErrCode::RawPointerOutsideUnsafe,
                "I cannot convert the reference `" + OperandTy->getName() +
                    "` to a `string` outside an `unsafe` block: it reads the bytes it "
                    "points at as text.",
                {},
                RawPointerHintFor(Node.getLoc().Filename, "Convert a field or an element instead, e.g. `r.x to string`."),
                "");

  // SEM-002 (docs/archive/ARCHITECTURE_OVERHAUL.md §8): 'to'-cast
  // legality, Rule B1 -- moved here from Codegen (CastExprAST::codegen(),
  // CodegenExpr.cpp) so an illegal cast is caught at the TypeChecker
  // layer, like every other type rule, instead of Codegen being the only
  // thing standing between it and a diagnostic (docs/architecture/
  // compiler_pipeline.md §0's own stated pipeline invariant: Codegen only
  // ever runs on an AST that has ALREADY passed the TypeChecker cleanly).
  // Mirrors CodegenExpr.cpp's own pairwise dispatch pair-for-pair --
  // Codegen's own final "Everything else is unsupported" TypeError stays
  // in place as a defensive, should-be-unreachable fallback (see this
  // group's change record's Known pitfalls on why it isn't deleted).
  if (OperandTy) {
    // SMP-002: TypeWalk::containsOpenParam(..., ParamScope::Bare) is exactly
    // the bare `dynamic_cast<const TurfGenericParamType *>` this used to
    // spell out inline -- no unwrapping, no NamedType fallback, mirroring
    // typesCompatible()'s own Rule 1 top-level check (Types.cpp) which this
    // bypass was always meant to shadow (STD-003's Fix 3).
    bool EitherSideIsGenericParam =
        TypeWalk::containsOpenParam(OperandTy.get(), TypeWalk::ParamScope::Bare) ||
        TypeWalk::containsOpenParam(DestTy.get(), TypeWalk::ParamScope::Bare);

    if (!EitherSideIsGenericParam) {
      const std::string DstName = DestTy->getName();

      const bool Legal = CopyOut || conversionExists(OperandTy.get(), DestTy.get());

      if (!Legal) {
#ifndef TYPECHECKER_NO_ERRORS
        // `x to string` of something with no text form is E065, whose page
        // lists what DOES convert; E065 was raised only from a Codegen backstop
        // this check always pre-empts, so it was documented and unreachable.
        TypeError(WholeAt,
                  DstName == "string" ? ErrCode::StringConversion
                                      : ErrCode::InvalidCast,
                  "I cannot convert " + SpanLabels::aType(OperandTy) + " to " +
                                      SpanLabels::aType(DestTy) + " with `to`.")
            .raise();
#else
        throw std::runtime_error("TypeError: Cannot explicitly cast");
#endif
      }
    }
  }

  // Explicit cast always succeeds at the TypeChecker level; result is DestType.
  setType(&Node, sem::destType(Node));
}


// ─── Compare / Matches / Done ─────────────────────────────────────────────────

TurfTypePtr TypeChecker::compareValueType(const CompareExprAST &Node) {
  TurfTypePtr Ty;
  const ExprAST *First = nullptr;
  for (const auto &Arm : Node.getArms()) {
    const TurfTypePtr ArmTy = getType(Arm.Body.get());
    if (!ArmTy)
      return TurfVoid(); // already reported
    if (!Ty) {
      Ty = ArmTy;
      First = Arm.Body.get();
      continue;
    }
    if (Ty->getName() == ArmTy->getName())
      continue;
    const auto *A = dynamic_cast<const ArrayType *>(Ty.get());
    const auto *B = dynamic_cast<const ArrayType *>(ArmTy.get());
    if (A && B && A->getSize() < 0 && B->getSize() < 0 &&
        A->getElementType()->isEquivalent(B->getElementType())) {
      // A `Slice<T>` in one arm and a `T[]` in another: a `T[]`, as `give` has it.
      if (!A->isBorrowedView())
        Ty = ArmTy;
      continue;
    }
    reportError(SpanLabels::spanOf(Arm.Body.get(), Arm.Loc), ErrCode::TypeMismatch,
                "The arms of this `compare` have different types: the first is " +
                    SpanLabels::aType(Ty.get()) + " and this one is " +
                    SpanLabels::aType(ArmTy.get()) + ".",
                {{SpanLabels::spanOf(First, Node.getLoc()), "the first arm's value"}},
                "Give every arm the same type, converting one with `to` where they differ.");
    return TurfVoid();
  }
  return Ty ? Ty : TurfVoid();
}

void TypeChecker::visitCompare(CompareExprAST &Node) {
  // 1. Type-check the subject expression
  check(Node.getSubjectMut());
  TurfTypePtr SubjectTy = getType(Node.getSubject());

  // Resolve a NamedType subject to its real registered type (TurfEnumType,
  // most importantly). getType() on a VariableExprAST returns whatever type
  // the variable was DECLARED with -- for a local `mut`/`immut` variable,
  // Resolver::visitVarDecl() already corrects a NamedType("Color") in that
  // position to the real TurfEnumType, but a FUNCTION PARAMETER's type
  // (`fn describe(d: Direction)`) is declared via a separate path
  // (Resolver::visitFuncDef()'s `SymTable_.declareVariable(Param.Name,
  // Param.Type, ...)`) that never applies the same correction -- ParseType()
  // always parses a bare non-primitive type name as NamedType regardless.
  // Without this, `SubjectTy->isEnum()` below is unconditionally false for
  // ANY compare whose subject is a function parameter (an extremely common,
  // idiomatic shape -- e.g. `fn describe(d: Direction): int { compare d {...} }`),
  // which has two compounding effects: `ET` a few lines down is always
  // nullptr, so the entire enum-exhaustiveness check silently never runs
  // (confirmed: a compare over a 4-variant enum parameter covering only 2
  // variants, with no `otherwise`, compiled with ZERO diagnostics -- a real,
  // silent loss of the exhaustiveness guarantee for the single most common
  // way to write a compare); and separately, Codegen's CFG builder reads the
  // same (always-false) Node.SubjectIsEnum flag to know whether a `compare`
  // with no `otherwise` still has a "no arm matched" fallthrough edge --
  // getting this wrong made an exhaustive enum-parameter compare with a
  // `return` in every arm look like it had a non-returning fallthrough path,
  // producing a false "missing return" error for perfectly valid code.
  if (SubjectTy) {
    if (const auto *NT = dynamic_cast<const NamedType *>(SubjectTy.get())) {
      if (Symbols()) {
        if (auto Resolved = Symbols()->LookupType(NT->getName()))
          SubjectTy = Resolved;
      }
    }
  }

  // Determine if the subject is a string (selects strcmp chain in codegen)
  bool IsStringSubject = SubjectTy && SubjectTy->isNamed("string");
  sem::setFact(Node, SemanticModel::Fact::SubjectIsString, IsStringSubject);

  // Collect the name for error reporting
  std::string SubjectTypeName =
      SubjectTy ? SubjectTy->getName() : "<unknown>";

  // Track which pattern values have already been covered by an earlier arm,
  // to detect and reject duplicate/unreachable 'matches' patterns -- e.g.
  // two arms both matching Color::Red, or two arms both matching the
  // literal 5. Without this, a duplicate pattern compiled silently: for an
  // enum/int subject, Codegen's SwitchInst-based path issued two
  // SwitchInst::addCase() calls with the SAME case value pointing at two
  // different blocks -- which arm actually ran was an artifact of LLVM's
  // case-insertion order, not a guaranteed language semantic. For a string
  // subject (strcmp chain), the first matching arm deterministically won,
  // but the duplicate second arm was still silently dead code with no
  // warning either way. Only patterns whose value is known at this point
  // (an enum variant, or an integer/string literal) are checked -- this
  // mirrors exactly the class of patterns Codegen's CompareExprAST::codegen()
  // already requires to be compile-time constants for the int/enum switch
  // path (see its "matches pattern must be a compile-time integer constant"
  // error), so nothing checkable here is being skipped.
  std::set<std::string> SeenPatternKeys;

  // LEC-003 (FREEZE.md §6.17). Arms are tried in source order and the first
  // header that matches wins, so one UNGUARDED header that matches every value
  // (`_`, or a struct pattern whose fields all bind or ignore) makes every
  // later arm, and `otherwise`, dead code. Remembered as the location of the
  // first such header, to point the warning at.
  std::optional<SourceLocation> CatchAllLoc;

  // What the UNGUARDED headers cover, for the exhaustiveness check below:
  // enum/machine variant names, or "true"/"false" for a bool subject. A
  // guarded header is left out on purpose -- its guard may fail. For a subject
  // of a declared error type (LEC-004) it also holds the variants covered by
  // a variant pattern whose every field pattern is irrefutable.
  std::set<std::string> CoveredValues;
  const ErrorSetPtr Listed =
      SubjectTy && SubjectTy->isAnyError() ? errorsOfSubject(Node.getSubject()) : nullptr;
  PatternCoverage Coverage(SubjectTy, Listed);

  // The one raw pointer a pattern may look through is `self` (never null;
  // field access exempts it the same way).
  const bool SelfSubject = [&] {
    const auto *V = dynamic_cast<const VariableExprAST *>(Node.getSubject());
    return V && V->getName() == "self";
  }();

  // 2. Type-check each arm's patterns and body
  for (auto &Arm : Node.getArmsMut()) {
    if (CatchAllLoc && FirstWarningAt("unreachable-arm", Arm.Loc))
      UnreachableArmWarning(Arm.Loc, "This arm", *CatchAllLoc).emit();

    // A binding shadows anything of the same name for the whole arm. A `for`
    // loop variable lives in LoopVarTypes_ and visitVariable() consults it
    // BEFORE the resolved symbol, so it would otherwise win over the binding.
    std::vector<std::pair<std::string, std::optional<TurfTypePtr>>> ShadowedLoopVars;
    for (const auto &B : Arm.Bindings) {
      auto It = LoopVarTypes_.find(B->Name);
      ShadowedLoopVars.push_back(
          {B->Name, It == LoopVarTypes_.end()
                        ? std::nullopt
                        : std::optional<TurfTypePtr>(It->second)});
      if (It != LoopVarTypes_.end())
        LoopVarTypes_.erase(It);
    }

    std::unordered_map<std::string, TurfTypePtr> ArmBindingTypes;
    std::optional<SourceLocation> ArmCatchAllLoc;

    for (size_t K = 0; K < Arm.Values.size(); ++K) {
      auto &PatExpr = Arm.Values[K];
      ExprAST *Guard = K < Arm.Guards.size() ? Arm.Guards[K].get() : nullptr;

      // `_` and `Name { ... }` are the destructuring forms; everything else is
      // the original equality pattern, checked below exactly as before.
      const bool IsDestructuring =
          dynamic_cast<WildcardPatternExprAST *>(PatExpr.get()) ||
          dynamic_cast<StructPatternExprAST *>(PatExpr.get()) ||
          dynamic_cast<ErrorVariantPatternExprAST *>(PatExpr.get()) ||
          dynamic_cast<RangePatternExprAST *>(PatExpr.get()) ||
          dynamic_cast<OrPatternExprAST *>(PatExpr.get());
      bool ReportedDuplicate = false;

      if (IsDestructuring) {
        const bool Irrefutable =
            checkPattern(PatExpr.get(), SubjectTy, Arm.Loc, ArmBindingTypes, SelfSubject);
        if (Irrefutable && !Guard && !ArmCatchAllLoc) {
          if (auto *W = dynamic_cast<WildcardPatternExprAST *>(PatExpr.get()))
            ArmCatchAllLoc = W->getLoc();
          else if (auto *Or = dynamic_cast<OrPatternExprAST *>(PatExpr.get()))
            ArmCatchAllLoc = Or->getLoc();
          else
            ArmCatchAllLoc = static_cast<StructPatternExprAST *>(PatExpr.get())->getLoc();
        }
        if (Listed)
          rejectUnlistedPattern(PatExpr.get(), *Listed, Arm.Loc);
        // An error-variant pattern is never a catch-all (checkPattern() says
        // so by returning false), but an unguarded one whose fields all match
        // anything covers its whole variant.
        if (auto *EV = dynamic_cast<ErrorVariantPatternExprAST *>(PatExpr.get());
            EV && !Guard && sem::fact(*EV, SemanticModel::Fact::FieldsIrrefutable))
          if (const auto *Head = dynamic_cast<const ScopeAccessExprAST *>(EV->getHead()))
            CoveredValues.insert(Head->getRightName());
      } else if (SubjectTy && SubjectTy->isPayloadEnum()) {
        check(PatExpr.get());
        InvalidPatternError(SpanLabels::spanOf(PatExpr.get(), Arm.Loc),
                            "I cannot match `" + TypeIdentity::bareName(SubjectTypeName) +
                                "` against a value, because its variants carry fields.",
                            "Name a variant and what to do with its fields, e.g. `" +
                                TypeIdentity::bareName(SubjectTypeName) + "::V(..)`.")
            .raise();
      } else {
      check(PatExpr.get());
      TurfTypePtr PatTy = getType(PatExpr.get());

      // Enforce subject-pattern type compatibility
      if (SubjectTy && PatTy) {
        if (!typesCompatible(SubjectTy.get(), PatTy.get())) {
#ifndef TYPECHECKER_NO_ERRORS
          CompareTypeError(Arm.Loc, SubjectTypeName, PatTy->getName()).raise();
#else
          throw std::runtime_error("TypeError: compare subject type '" +
                                   SubjectTypeName + "' != pattern type '" +
                                   PatTy->getName() + "'");
#endif
        }
      }

      std::optional<std::string> PatternKey;
      if (auto *EA = dynamic_cast<ScopeAccessExprAST *>(PatExpr.get())) {
        PatternKey = "enum:" + EA->getVariant();
      } else if (auto *Num = dynamic_cast<NumberExprAST *>(PatExpr.get())) {
        if (Num->isInteger()) {
          // Exact accessor, not getIntVal() -- this key is what makes two
          // `compare` arms with the same literal a real
          // DuplicateOtherwiseArmError-style diagnostic (SEM-001,
          // docs/archive/ARCHITECTURE_OVERHAUL.md §8's own Risks note).
          // getIntVal()'s 64-bit truncation could make two DIFFERENT wide
          // literals collide into a false "duplicate arm".
          llvm::SmallString<32> Digits;
          Num->getIntValExact().toString(Digits, 10);
          PatternKey = "int:" + Digits.str().str();
        }
      } else if (auto *Str = dynamic_cast<StringExprAST *>(PatExpr.get())) {
        PatternKey = "str:" + Str->getValue();
      }

      // A GUARDED header can legitimately repeat a value its guard makes
      // conditional (`matches 1 if a:` then `matches 1 if b:`), so only an
      // unguarded one is a duplicate -- and only an unguarded one is
      // remembered for the next header to collide with.
      if (PatternKey && !Guard && !SeenPatternKeys.insert(*PatternKey).second) {
        ReportedDuplicate = true;
        reportError(Arm.Loc, ErrCode::DuplicateMatchArm,
                    "An earlier arm of this `compare` already matches this "
                    "pattern, so this arm never runs.",
                    {},
                    "Remove the duplicate arm, or combine it with the "
                    "earlier one by stacking (`matches A:` then "
                    "`matches B:` sharing one body).",
                    "");
      }

      if (!Guard) {
        if (auto *EA = dynamic_cast<ScopeAccessExprAST *>(PatExpr.get()))
          CoveredValues.insert(EA->getVariant());
        else if (auto *BL = dynamic_cast<BoolExprAST *>(PatExpr.get()))
          CoveredValues.insert(BL->getVal() ? "true" : "false");
      }
      } // original equality pattern

      // A header the ones above it cover between them (`1..10` and then `5`).
      // One behind a catch-all, or equal to an earlier one, is reported as that.
      if (!CatchAllLoc && !ArmCatchAllLoc && !ReportedDuplicate &&
          Coverage.covers(PatExpr.get())) {
        const SourceLocation At = SpanLabels::spanOf(PatExpr.get(), Arm.Loc);
        if (FirstWarningAt("unreachable-arm", At))
          UnreachableArmWarning(At, "This pattern").emit();
      }
      if (!Guard)
        Coverage.add(PatExpr.get());

      // A guard is a plain condition, evaluated with the header's bindings in
      // scope. Checked after the pattern so those bindings have their types.
      if (Guard) {
        check(Guard);
        TurfTypePtr GuardTy = getType(Guard);
        if (GuardTy && !GuardTy->isNamed("bool")) {
          InvalidPatternError(
              Arm.Loc,
              "A guard must be a `bool`, and I found " +
                  SpanLabels::aType(GuardTy) + ".",
              "Write a comparison, e.g. `matches Point { x, y } if x == y:`.")
              .raise();
        }
      }
    }

    // Only once every header of THIS arm is read: the arm's own later headers
    // are not shadowed by its first.
    if (ArmCatchAllLoc && !CatchAllLoc)
      CatchAllLoc = ArmCatchAllLoc;

    // Narrow a TurfMachineType-typed, plain-variable subject to one specific
    // state for the duration of this arm's body -- see MachineNarrowStack_'s
    // doc comment (src/sema/TypeChecker.h). Only a single-pattern arm on a
    // bare variable subject qualifies; a stacked-pattern arm or a non-
    // variable subject (e.g. a field access) is a v1 scope limit and stays
    // unnarrowed, so any `.transition()` inside it falls back to Codegen's
    // runtime guard instead of being compile-time-proven.
    bool PushedNarrow = false;
    if (Arm.Values.size() == 1) {
      if (const auto *MT = dynamic_cast<const TurfMachineType *>(SubjectTy.get())) {
        if (const auto *SubjVar =
                dynamic_cast<const VariableExprAST *>(Node.getSubject())) {
          if (const auto *EA =
                  dynamic_cast<const ScopeAccessExprAST *>(Arm.Values[0].get())) {
            MachineNarrowStack_.push_back({SubjVar->getName(), MT->getName(),
                                           EA->getVariant(), ControlDepth_ + 1,
                                           LoopDepth_, true});
            PushedNarrow = true;
          }
        }
      }
    }

    // Type-check arm body
    {
      ControlScope ArmScope(*this, /*Loop=*/false);
      check(Arm.Body.get());
    }

    if (PushedNarrow)
      MachineNarrowStack_.pop_back();

    // Hand the shadowed loop variables back.
    for (auto &[Name, Saved] : ShadowedLoopVars)
      if (Saved)
        LoopVarTypes_[Name] = *Saved;
  }

  // 3. Type-check the 'otherwise' body if present
  if (Node.getOtherBodyMut()) {
    if (CatchAllLoc && FirstWarningAt("unreachable-arm", Node.getOtherLoc()))
      UnreachableArmWarning(Node.getOtherLoc(), "The `otherwise` arm", *CatchAllLoc).emit();
    ControlScope OtherScope(*this, /*Loop=*/false);
    check(Node.getOtherBodyMut());
  }

  // 4. Exhaustiveness (FREEZE.md §6.17). With no `otherwise` and no header
  //    that matches everything, an enum/machine or bool subject must have
  //    every value covered by an UNGUARDED header, and an open error union
  //    can never be -- it always needs an arm that takes the rest. An int or
  //    string subject, or a struct with a refutable pattern, may still fall
  //    through to "no arm ran" (existing behaviour; rejecting it would add
  //    no soundness, only breakage).
  bool IsEnum = SubjectTy && SubjectTy->isEnum();
  sem::setFact(Node, SemanticModel::Fact::SubjectIsEnum, IsEnum);

  const TurfEnumType* ET = IsEnum
      ? dynamic_cast<const TurfEnumType*>(SubjectTy.get()) : nullptr;

  bool Covered = false;
  if (!Node.getOtherBody()) {
    if (CatchAllLoc || Coverage.missing().empty()) {
      Covered = true;
    } else if (Node.isValue()) {
      const std::vector<std::string> Missing = Coverage.missing();
      NonExhaustiveCompareError(
          Node.getLoc(), SubjectTypeName, Missing,
          Missing[0] == "_"
              ? "End it with `_ => value` for every value the other arms leave."
              : "Add an arm for each, such as `" + Missing[0] +
                    " => value`, or `_ => value` for the rest. An arm with a guard does "
                    "not count: its guard may be false.")
          .raise();
    } else if (SubjectTy && SubjectTy->isPayloadEnum()) {
      NonExhaustiveCompareError(
          Node.getLoc(), "enum comparison", TypeIdentity::bareName(SubjectTy->getName()),
          "Missing variants:", Coverage.missing(),
          "Add an arm for each missing variant, or `otherwise:` (or `matches _:`) for the "
          "rest. `V(..)` covers a variant whatever its fields hold; a guarded arm does not "
          "count, and neither does one whose field pattern can fail to match.")
          .raise();
    } else if (ET) {
      std::vector<std::string> Missing;
      for (const auto &V : ET->getVariants())
        if (!CoveredValues.count(V))
          Missing.push_back(ET->getName() + "::" + V);
      if (Missing.empty())
        Covered = true;
      else
        NonExhaustiveCompareError(
            Node.getLoc(), "enum comparison", ET->getName(), "Missing variants:",
            Missing,
            "Add an arm for each missing variant, or `otherwise:` (or "
            "`matches _:`) for the rest. A guarded arm does not count: its "
            "guard may be false.")
            .raise();
    } else if (SubjectTy && SubjectTy->isNamed("bool")) {
      std::vector<std::string> Missing;
      for (const char *V : {"true", "false"})
        if (!CoveredValues.count(V))
          Missing.push_back(V);
      if (Missing.empty())
        Covered = true;
      else
        NonExhaustiveCompareError(
            Node.getLoc(), "bool comparison", "bool", "Missing values:", Missing,
            "Add `matches true:` and `matches false:` arms, or `otherwise:` "
            "for the rest. A guarded arm does not count: its guard may be false.")
            .raise();
    } else if (const auto *UET =
                   SubjectTy ? dynamic_cast<const TurfUserErrorType *>(SubjectTy.get())
                             : nullptr) {
      // A DECLARED error type has a closed, listable set of variants (unlike
      // the open union), so covering them all is exhaustive -- each by an
      // unguarded variant pattern that matches every payload it can carry.
      std::vector<std::string> Missing;
      for (const auto &V : UET->getVariants())
        if (!CoveredValues.count(V))
          Missing.push_back(TypeIdentity::bareName(UET->getName()) + "::" + V);
      if (Missing.empty())
        Covered = true;
      else
        NonExhaustiveCompareError(
            Node.getLoc(), "error comparison", UET->getName(), "Missing variants:",
            Missing,
            "Add an arm for each missing variant, or `otherwise:` (or `matches "
            "_:`) for the rest. Use `E::V(..)` or `E::V(name)` to cover a "
            "variant: a guarded arm does not count, and neither does one whose "
            "payload pattern can fail to match (`E::V(0)`).")
            .raise();
    } else if (Listed) {
      NonExhaustiveCompareError(
          Node.getLoc(), "error comparison", "error", "Missing errors:", Coverage.missing(),
          "Add an arm for each missing error, or `otherwise:` (or `matches _:`) for the rest. "
          "`E::V(..)` covers a variant whatever its fields hold; a guarded arm does not count, "
          "and neither does one whose field pattern can fail to match.")
          .raise();
    } else if (SubjectTy && SubjectTy->isAnyError()) {
      NonExhaustiveCompareError(
          Node.getLoc(), "comparison", "error", "", {},
          "End the `compare` with `otherwise:` (or `matches _:`) for the "
          "errors you do not name: this error can be any error a callee "
          "returns, so they cannot all be listed.")
          .raise();
    }
  }
  sem::setFact(Node, SemanticModel::Fact::Exhaustive, Covered);

  // 5. Empty compare{} warning was already emitted by the Parser
  setType(&Node, Node.isValue() ? compareValueType(Node) : TurfVoid());
}
