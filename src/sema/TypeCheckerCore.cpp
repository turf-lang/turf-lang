/**
 * @file TypeCheckerCore.cpp
 * @brief Entry points, type-inference helpers (arithmetic/relational), and the default error handler.
 * @details Part of the TypeChecker pass (Issue #7), split from the original
 *          monolithic TypeChecker.cpp by category (mirrors AST.h's
 *          ASTExpr/ASTStmt/ASTDecl/ASTAccess split -- see
 *          docs/architecture/compiler_pipeline.md).
 *
 * @author a2ys
 * @copyright Copyright (c) 2026 TurfLang contributors.  Apache License.
 */

#include "analysis/AnalysisFacts.h"
#include "sema/Decisions.h"
#include "sema/NullablePlace.h"
#include "sema/TypeChecker.h"
#include "sema/SpanLabels.h"

// AST.h is needed for the full definition of every node type.
// It drags in LLVM headers, but TypeChecker itself does not use any LLVM API.
#include "frontend/AST.h"

#include "resolve/SymbolTable.h"

#include "diagnostics/Errors.h"
#include "diagnostics/SuggestionIndex.h"

#include "sema/Builtins.h"

#include "sema/TypeCheckerInternal.h"
#include "frontend/Parser.h"
#include "frontend/ASTChildWalker.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/SmallString.h"

#include <algorithm>

#include <cassert>
#include <cstring>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace {

#ifndef TYPECHECKER_NO_ERRORS
/// Default error handler: uses the real TypeError class from Errors.h.
void productionErrorHandler(SourceLocation Loc, const char *Code,
                            const std::string &Msg,
                            const std::vector<RelatedLocation> &Related,
                            const std::string &CustomHint,
                            const std::string &CustomBanner,
                            const SLM::DiagnosticHints &Hints) {
  // The code is the site's (see TypeChecker.h's ErrorHandler doc comment).
  // TypeError's constructor derives the heading, the default hint and the SLM
  // category from it (ErrorsType.h), the same for every construction of it.
  TypeError Err(Loc, Code, Msg, CustomHint, CustomBanner);
  for (const auto &R : Related)
    Err.withRelated(R);
  for (const auto &Fact : Hints.KnownTypes)
    Err.withKnownType(Fact);
  if (!Hints.ReceiverDecl.empty())
    Err.withReceiverDecl(Hints.ReceiverDecl);
  for (const auto &S : Hints.Structs)
    Err.withStructDecl(S);
  if (!Hints.Callee.empty())
    Err.withCallee(Hints.Callee);
  for (const auto &P : Hints.Params)
    Err.withParam(P);
  if (!Hints.Construct.empty())
    Err.withConstruct(Hints.Construct);
  // A compiler fix (TDP-2-001): the edit, and why it is right.
  for (const auto &F : Hints.FixIts)
    Err.withFixIt(F.Line, F.StartCol, F.EndCol, F.Replacement);
  if (!Hints.FixReason.empty())
    Err.withFixReason(Hints.FixReason);
  if (!Hints.FixDescription.empty())
    Err.withFixDescription(Hints.FixDescription);
  for (const auto &Alt : Hints.FixAlternatives)
    Err.withFixAlternative(Alt);
  if (!Hints.Label.empty())
    Err.withLabel(Hints.Label);
  Err.raise();
}
#else
/// Stub used when TYPECHECKER_NO_ERRORS is defined (unit-test builds).
/// Throws std::runtime_error so tests can catch it with EXPECT_THROWS.
void unitTestErrorHandler(SourceLocation, const char *, const std::string &Msg,
                          const std::vector<RelatedLocation> &,
                          const std::string &, const std::string &,
                          const SLM::DiagnosticHints &) {
  throw std::runtime_error("TypeError: " + Msg);
}
#endif

} // namespace

// toSourceLocation() is defined once, shared with the Resolver split, in
// ResolverSymbolBase.h -- see its doc comment.

// ─── Constructors ─────────────────────────────────────────────────────────────

TypeChecker::TypeChecker(const ResolverSymbolTable &RST)
    : TypeChecker(RST, productionErrorHandler) {}

TypeChecker::TypeChecker(const ResolverSymbolTable &RST, ErrorHandler Handler)
    : RST_(RST), OwnModel_(Model() ? nullptr : std::make_unique<SemanticModel>()),
      Model_(OwnModel_ ? OwnModel_.get() : Model()), ErrorHandler_(std::move(Handler)) {}


void TypeChecker::checkAll(const std::vector<std::unique_ptr<ExprAST>> &Nodes,
                           bool RecoverPerDeclaration) {
  // DX-8: a declaration whose resolution failed is not checked (see
  // Resolver::resolveAll()).
  auto Failed = [](const ExprAST *N) {
    return N && sem::fact(*N, SemanticModel::Fact::ResolutionFailed);
  };
  if (!RecoverPerDeclaration) {
    for (const auto &Node : Nodes)
      if (!Failed(Node.get()))
        check(Node.get());
    checkSliceWrites(); // needs every body checked first -- see its comment
    return;
  }

  // DX-8: statements in a body recover on their own too (visitBlock()).
  const bool SavedRecoverStatements = RecoverStatements_;
  RecoverStatements_ = true;
  // Per-top-level-node recovery (issue #246, opt-in) -- mirrors the
  // identical fix in Resolver::resolveAll() (ResolverCore.cpp); see that
  // function's own doc comment for the full save/restore rationale.
  for (const auto &Node : Nodes) {
    if (Failed(Node.get()))
      continue;
    const bool SavedRecoverActive = g_recoverActive;
    g_recoverActive = true;
    try {
      check(Node.get());
    } catch (const RecoverUnwind &) {
      resetForRecovery();
    }
    g_recoverActive = SavedRecoverActive;
  }

  // Same recovery for the deferred E141 pass. checkSliceWrites() takes its
  // whole queue before reporting, so an error out of it reports each entry
  // at most once (the rest are dropped with it -- one E141 per run in this
  // mode is enough to act on).
  const bool SavedRecoverActive = g_recoverActive;
  g_recoverActive = true;
  try {
    checkSliceWrites();
  } catch (const RecoverUnwind &) {
    resetForRecovery();
  }
  g_recoverActive = SavedRecoverActive;
  RecoverStatements_ = SavedRecoverStatements;
}


void TypeChecker::check(ExprAST *Node) {
  if (Node)
    Node->accept(*this);
}


// ─── Type query helpers ───────────────────────────────────────────────────────

TurfTypePtr TypeChecker::getType(const ExprAST *Node) const {
  return Node ? Model_->typeOf(Node->getNodeID()) : nullptr;
}


bool TypeChecker::hasType(const ExprAST *Node) const {
  return Node && Model_->hasType(Node->getNodeID());
}


void TypeChecker::setType(const ExprAST *Node, TurfTypePtr Ty) {
  assert(Node && "setType: null node");
  if (AnalysisFacts *F = Facts())
    F->noteType(Node->getNodeID(), Ty && Ty->isInt());
  Model_->setType(Node->getNodeID(), std::move(Ty));
}


const char *TypeChecker::codeForMismatch(const TurfType *A, const TurfType *B,
                                         const char *Default) {
  return (A && A->isVoid()) || (B && B->isVoid()) ? ErrCode::VoidValue : Default;
}

std::string TypeChecker::describeStruct(const TurfType *T) {
  const auto *S = dynamic_cast<const TurfStructType *>(T);
  if (!S)
    return "";
  std::string out = "struct " + S->getName() + " {";
  bool first = true;
  for (const auto &F : S->getFields()) {
    out += first ? " " : ", ";
    first = false;
    out += F.Name + ": " + (F.Type ? F.Type->getName() : "?");
  }
  return out + (first ? "}" : " }");
}

namespace {
/// Collects every VariableExprAST under an expression (ASTChildWalker says
/// where each node's children are, so this misses none -- a call argument, an
/// operand inside a cast, a condition).
class VariableCollector : public ASTChildWalker {
public:
  std::vector<const VariableExprAST *> Vars;
  void visitVariable(VariableExprAST &Node) override { Vars.push_back(&Node); }
};
} // namespace

void TypeChecker::addIdentifierTypes(const ExprAST *E,
                                     SLM::DiagnosticHints &Hints) {
  // How many identifiers one diagnostic reports types for: past a few the list
  // is the whole function's locals, which the model can already read.
  constexpr size_t kMaxFacts = 6;
  if (!E)
    return;
  VariableCollector C;
  C.visitChild(E);
  for (const VariableExprAST *V : C.Vars) {
    if (Hints.KnownTypes.size() >= kMaxFacts)
      return;
    // A bare name that is not a variable (a function used as a value, an
    // `export immut` constant) has no declared type of its own to report.
    if (!sem::getResolvedSymbol(*V))
      continue;
    TurfTypePtr Ty = getType(V);
    if (!Ty || Ty->isFunc())
      continue;
    const std::string &Name = V->getName();
    // A site that already described this name (the `guess` facts in
    // visitAssignment, which say more than the bare type) is not repeated.
    bool Seen = false;
    for (const std::string &F : Hints.KnownTypes)
      Seen = Seen || F.compare(0, Name.size() + 2, Name + ": ") == 0 ||
             F.find("'" + Name + "'") != std::string::npos;
    if (Seen)
      continue;
    Hints.KnownTypes.push_back(
        Name + ": " + Ty->getName() +
        (sem::getResolvedSymbol(*V)->WasGuessInferred
             ? " (declared with 'guess': this type was inferred)"
             : ""));
  }
}

std::string TypeChecker::hintForMismatch(const TurfType *A, const TurfType *B,
                                         const std::string &Default,
                                         const TurfType *Dest) const {
  if ((A && A->isVoid()) || (B && B->isVoid()))
    return "Call the function as a statement of its own, or give it a return "
           "type and a `return`: a function declared `: void` gives back nothing.";
  // An array where a `Slice<T>` is wanted: it may be on the stack.
  if (const auto *To = dynamic_cast<const ArrayType *>(Dest); To && To->isStoredView())
    if (const auto *From = dynamic_cast<const ArrayType *>(A);
        From && !From->isStoredView() &&
        From->getElementType()->isEquivalent(To->getElementType()))
      return "Copy it with `.copy()`, which gives " + SpanLabels::aType(Dest) +
             ": a `Slice` may outlive this call, and the array may not.";
  // A `!T` where a `T` is wanted: `to` cannot unwrap it, `recover` or `try` can.
  if (const auto *EU = dynamic_cast<const TurfErrorUnionType *>(A);
      EU && Dest && !Dest->isErrorUnion() && EU->getSuccessType() &&
      typesCompatible(EU->getSuccessType(), Dest)) {
    const FuncDefExprAST *Fn = FuncStack_.empty() ? nullptr : FuncStack_.back();
    const TurfType *Ret = Fn ? sem::returnType(*Fn) : nullptr;
    const std::string Resolve = "resolve it with `recover`, e.g. `... recover produce " +
                                (exampleValueOf(Dest).empty() ? std::string("<value>")
                                                              : exampleValueOf(Dest)) +
                                "`";
    if (Ret && Ret->isErrorUnion())
      return "This value can fail, and " + SpanLabels::aType(A) + " is not " +
             SpanLabels::aType(Dest) + ": pass the error on with `try` (`try ...`), or " +
             Resolve + ".";
    return "This value can fail, and " + SpanLabels::aType(A) + " is not " +
           SpanLabels::aType(Dest) + ": " + Resolve + ".";
  }
  if (isCopyOut(A, Dest))
    return "Copy it out with `to`: " + SpanLabels::aType(A) + " refers to " +
           SpanLabels::aType(Dest) + " and is not one, and `x to " + Dest->getName() +
           "` makes an independent copy.";
  return Default;
}

std::string TypeChecker::exampleValueOf(const TurfType *T) const {
  if (!T)
    return "";
  if (T->isInt() || T->isInt32())
    return "0";
  if (T->isDouble())
    return "0.0";
  if (T->isBool())
    return "false";
  if (T->isString())
    return "\"\"";
  if (T->isChar())
    return "'\\0'";
  if (const auto *A = dynamic_cast<const ArrayType *>(T)) {
    const int N = A->getSize();
    const std::string E = exampleValueOf(A->getElementType());
    if (N <= 0 || N > 4 || E.empty())
      return "";
    std::string Out = "[";
    for (int I = 0; I < N; ++I)
      Out += (I ? ", " : "") + E;
    return Out + "]";
  }
  if (T->isPointer() || T->isReference() || T->isNullableReference() || T->isFunc() ||
      T->isErrorUnion() || T->isVoid())
    return "";
  // A struct or an enum may still be its spelling here (a NamedType).
  TurfTypePtr Named = Symbols() ? Symbols()->LookupType(T->getName()) : nullptr;
  const TurfType *R = Named ? Named.get() : T;
  const std::string Bare = TypeIdentity::bareName(R->getName());
  if (dynamic_cast<const TurfMachineType *>(R))
    return "";
  if (const auto *E = dynamic_cast<const TurfEnumType *>(R))
    return E->getVariants().empty() ? "" : Bare + "::" + E->getVariants().front();
  if (const auto *S = dynamic_cast<const TurfStructType *>(R))
    return S->getTypeParams().empty() ? Bare + "::default()" : "";
  return "";
}

std::string TypeChecker::hintForExpectedType(const std::string &Lead, const std::string &Verb,
                                             const TurfType *ValueTy, const TurfType *Dest,
                                             bool Plural) const {
  if (!ValueTy || !Dest || ValueTy->isVoid() || ValueTy->isNull() || ValueTy->isFunc() ||
      ValueTy->isErrorUnion())
    return "";
  const std::string D = Dest->getName();
  const std::string Example = exampleValueOf(Dest);
  std::string Want = Plural ? "write `" + D + "` values"
                            : Verb + " " + SpanLabels::aType(Dest) + " value";
  if (!Example.empty())
    Want += ", such as `" + Example + "`";
  if (conversionExists(ValueTy, Dest))
    Want += Plural ? ", or convert each one with `to " + D + "`"
                   : ", or convert this one with `to " + D + "`";
  return Lead + ": " + Want + ".";
}

std::string TypeChecker::hintForDeclarationMismatch(const std::string &Var,
                                                     const TurfType *ValueTy,
                                                     const TurfType *Dest, bool Plural) const {
  if (!Dest)
    return "";
  const std::string Lead = Plural ? "`" + Var + "` holds `" + Dest->getName() + "` values"
                                  : "`" + Var + "` is " + SpanLabels::aType(Dest);
  return hintForExpectedType(Lead, "give it", ValueTy, Dest, Plural);
}

bool TypeChecker::isCopyOut(const TurfType *Src, const TurfType *Dest) {
  const auto *PT = dynamic_cast<const TurfPointerType *>(Src);
  if (!PT || !Dest || !PT->getPointee() || dynamic_cast<const TurfPointerType *>(Dest))
    return false;
  // Compared by name: a struct is still a bare NamedType on one side or the
  // other at this point (see visitCast()).
  return PT->getPointee()->getName() == Dest->getName() && !Dest->isVoid() &&
         Dest->getName() != "string";
}

void TypeChecker::reportError(SourceLocation Loc, const char *Code,
                              const std::string &Msg,
                              const std::vector<RelatedLocation> &Related,
                              const std::string &CustomHint,
                              const std::string &CustomBanner,
                              const SLM::DiagnosticHints &Hints) {
  HadError_ = true;
  if (!ErrorHandler_)
    return;
  // SL-6: what the model cannot read off its lines, added here once for every
  // site: the parameters of the function the error is in, and for an error
  // about a binary expression's operands (OperandScope_), their identifiers'
  // types and the structs they are.
  SLM::DiagnosticHints H = Hints;
  if (H.Params.empty() && !FuncStack_.empty() && FuncStack_.back())
    if (const auto *Def = sem::getResolvedDef(*FuncStack_.back()))
      for (const auto &P : Def->Params)
        H.Params.push_back(P.Name + ": " + (P.Type ? P.Type->getName() : "?"));
  if (OperandScope_) {
    if (H.KnownTypes.empty()) {
      addIdentifierTypes(OperandLHS_, H);
      addIdentifierTypes(OperandRHS_, H);
    }
    if (OperandLHS_)
      addStructDecl(getType(OperandLHS_).get(), H);
    if (OperandRHS_)
      addStructDecl(getType(OperandRHS_).get(), H);
  }
  ErrorHandler_(Loc, Code, Msg, Related, CustomHint, CustomBanner, H);
}

void TypeChecker::addStructDecl(const TurfType *T, SLM::DiagnosticHints &Hints) {
  constexpr size_t kMaxStructs = 3;
  // An array or a reference of a struct is about that struct.
  while (T) {
    if (const auto *A = dynamic_cast<const ArrayType *>(T))
      T = A->getElementType();
    else if (const auto *R = dynamic_cast<const TurfReferenceType *>(T))
      T = R->getPointee().get();
    else
      break;
  }
  // A parameter keeps the type as written, a NamedType, until it is looked up.
  TurfTypePtr Looked;
  if (const auto *NT = dynamic_cast<const NamedType *>(T))
    if (Symbols() && (Looked = Symbols()->LookupType(NT->getName())))
      T = Looked.get();
  const std::string D = describeStruct(T);
  if (D.empty() || D == Hints.ReceiverDecl || Hints.Structs.size() >= kMaxStructs ||
      std::find(Hints.Structs.begin(), Hints.Structs.end(), D) != Hints.Structs.end())
    return;
  Hints.Structs.push_back(D);
}

std::string TypeChecker::turfSignature(const ResolverFunctionSymbol &F) {
  std::string S = "fn";
  if (!F.TypeParams.empty()) {
    S += "<";
    for (size_t I = 0; I < F.TypeParams.size(); ++I)
      S += (I ? ", " : "") + F.TypeParams[I];
    S += ">";
  }
  S += " " + F.BaseName + "(";
  for (size_t I = 0; I < F.Params.size(); ++I)
    S += (I ? ", " : "") + F.Params[I].Name + ": " +
         (F.Params[I].Type ? F.Params[I].Type->getName() : "?");
  return S + "): " + (F.ReturnType ? F.ReturnType->getName() : "void");
}


// ─── `unsafe { }` gate (issue #238) ────────────────────────────────────────

bool TypeChecker::isUnsafeGateExempt(const SourceLocation &Loc,
                                     const ExprAST *Node) const {
  if (UnsafeDepth_ > 0) {
    // Every enclosing block authorizes this use (E193 reads it).
    std::fill(UnsafeUsed_.begin(), UnsafeUsed_.end(), 1);
    return true;
  }
  if (Node && WasDeclaredInsideTopLevelUnsafe(Node))
    return true;
  return HasRawPointerCapability(Loc.Filename);
}


bool TypeChecker::checkUnsafeGate(const TurfType *T, SourceLocation Loc,
                                  const ExprAST *Node) {
  if (!isRawPointer(T))
    return false;
  if (isUnsafeGateExempt(Loc, Node))
    return false;
  // isRawPointer(T) already established T->isPointer(), so this always
  // succeeds -- OpaquePointerType ("ptr") is the only isPointer() type NOT
  // a TurfPointerType, and it has no pointee to suggest a "&T" spelling
  // for anyway, hence the "&T" fallback.
  const auto *PtrTy = dynamic_cast<const TurfPointerType *>(T);
  std::string SuggestedRef = PtrTy ? "&" + PtrTy->getPointee()->getName() : "&T";
  reportError(
      Loc, ErrCode::RawPointerOutsideUnsafe,
      "I cannot use the raw pointer type `" + T->getName() +
          "` outside an `unsafe` block.",
      {},
      RawPointerHintFor(Loc.Filename,
                        PtrTy && PtrTy->getPointee()->isVoid()
                            ? std::string("Wrap this in `unsafe { }`: an untyped pointer has no "
                                          "safe reference to use instead.")
                            : "Wrap this in `unsafe { }`, or use the safe reference `" +
                                  SuggestedRef + "` if it is never null."),
      "");
  return true;
}


// The capability is HasRawPointerCapability()'s (ParserModule.cpp): a file
// that begins `unsafe module;`, honoured in lib/std and wherever the build
// allows it.
static const char *const RawPointerSignatureHint =
    "Use a reference, `&T`, instead: only an `extern fn` and a file that "
    "begins with `unsafe module;` may have raw pointers in a signature, even "
    "inside `unsafe { }`.";

void TypeChecker::checkNoRawPointersInSignature(const FuncDefExprAST &Node) {
  if (HasRawPointerCapability(Node.getLoc().Filename))
    return;
  for (const auto &Param : sem::params(Node)) {
    // The implicit `self` parameter (ParserDecl.cpp's ParseFuncDef()) is
    // always synthesized as a raw TurfPointerType(StructName), the same
    // "pass-by-reference" idiom this whole issue is narrowing everywhere
    // ELSE -- but self is always non-null by construction and every
    // struct-bound method signature would otherwise fail this check,
    // which would ban ordinary struct methods entirely. Mirrors the
    // identical self-exemption in visitFieldAccess() (TypeCheckerCall.cpp).
    if (Param.Name == "self")
      continue;
    if (isRawPointer(Param.Type.get())) {
      reportError(
          Param.TypeLoc.Line > 0 ? Param.TypeLoc : Node.getNameLoc(),
          ErrCode::RawPointerOutsideUnsafe,
          "The parameter `" + Param.Name + "` of `" + sem::functionName(Node) +
              "` cannot have the raw pointer type `" + Param.Type->getName() + "`.",
          {},
          RawPointerHintFor(Node.getLoc().Filename, RawPointerSignatureHint),
          "");
    }
  }
  if (isRawPointer(sem::returnType(Node))) {
    reportError(
        Node.RetTypeLoc.Line > 0 ? Node.RetTypeLoc : Node.getNameLoc(),
        ErrCode::RawPointerOutsideUnsafe,
        "`" + sem::functionName(Node) + "` cannot return the raw pointer type `" +
            sem::returnType(Node)->getName() + "`.",
        {},
        RawPointerHintFor(Node.getLoc().Filename, RawPointerSignatureHint),
        "");
  }
}


namespace {
// The statements in E, counting those of every nested block (E194).
int countStatements(const ExprAST *E) {
  struct Counter : ASTChildWalker {
    int N = 0;
    void visitBlock(BlockExprAST &Node) override {
      N += static_cast<int>(Node.getExpressions().size());
      ASTChildWalker::visitBlock(Node);
    }
  } C;
  C.visitChild(E);
  return C.N;
}
} // namespace

void TypeChecker::visitUnsafeBlock(UnsafeBlockExprAST &Node) {
  ++UnsafeDepth_;
  UnsafeUsed_.push_back(0);
  check(Node.getBodyMut());
  const bool Used = !UnsafeUsed_.empty() && UnsafeUsed_.back();
  if (!UnsafeUsed_.empty()) UnsafeUsed_.pop_back();
  --UnsafeDepth_;
  // AN-1: a block nothing in it needs (E193), and a very large one (E194).
  if (!IsLibStdWarningLocation(Node.getLoc().Filename)) {
    if (!Used)
      UnneededUnsafeBlockWarning(Node.getLoc()).emit();
    if (int N = countStatements(Node.getBody()); N > LargeUnsafeBlockWarning::LargeUnsafeLimit)
      LargeUnsafeBlockWarning(Node.getLoc(), N).emit();
  }
  // The unsafe block's type is its Body's type -- mirrors visitBlock()
  // (TypeCheckerStmt.cpp)'s own "last expression's type, or void if empty"
  // rule, since Body is always a BlockExprAST (see ParseUnsafeExpr()) and
  // this needs to stay transparent for `unsafe { }` used as a
  // value-producing expression (e.g. `x = unsafe { someRawDeref; };`), not
  // just as a bare statement.
  TurfTypePtr BodyTy = getType(Node.getBody());
  setType(&Node, BodyTy ? BodyTy : TurfVoid());
}


// ─── Static type predicate helpers ───────────────────────────────────────────

bool TypeChecker::isNumericType(const TurfType *T) {
  return T && T->isNumeric();
}


bool TypeChecker::areArithCompatible(const TurfType *A, const TurfType *B) {
  if (!A || !B)
    return true; // unknown type — be permissive, error already fired elsewhere
  if (A->isString() && B->isString())
    return true;
  if (A->isNumeric() && B->isNumeric())
    return true;
  return false;
}


// ─── SEM-002: literal-representability checking ──────────────────────────────
// (docs/archive/ARCHITECTURE_OVERHAUL.md §8, FREEZE.md §6.2 rows 3/6/9) --
// see each method's own doc comment (TypeChecker.h) for the full contract.

std::optional<llvm::APSInt>
TypeChecker::tryFoldUntypedIntConstant(const ExprAST *E, bool IsTopLevel) {
  if (const auto *NE = dynamic_cast<const NumberExprAST *>(E)) {
    if (!NE->isInteger() || !NE->isUntyped())
      return std::nullopt;
    if (!IsTopLevel && !NE->getIntValExact().isSignedIntN(64)) {
      llvm::SmallString<48> S;
      NE->getIntValExact().toString(S, 10, /*Signed=*/true);
#ifndef TYPECHECKER_NO_ERRORS
      IntegerLiteralOutOfRangeError(NE->getLoc(), S.str().str(), "int",
                                    "-9223372036854775808 .. 9223372036854775807")
          .raise();
#else
      throw std::runtime_error("IntegerLiteralOutOfRangeError");
#endif
      return std::nullopt;
    }
    return NE->getIntValExact();
  }

  if (const auto *UE = dynamic_cast<const UnaryExprAST *>(E)) {
    if (UE->getOpcode() != '-')
      return std::nullopt;
    // `-N` written directly on a literal is ONE literal (FREEZE.md §6.2:
    // `-9223372036854775808` is writable), so it is the NEGATED value that has
    // to be representable, not the magnitude N. Folding the operand as an
    // ordinary nested leaf rejected the magnitude 9223372036854775808 and with
    // it every `-9223372036854775808 + c`, `c - -9223372036854775808` and
    // `1 + -9223372036854775808` (found by turf-fuzz): the INT_MIN literal was
    // writable only in the one position where a plain `c + -9223372036854775808`
    // left this fold before it reached the literal. The leaf rule (OVH-014's
    // accepted narrowing) still applies to the negated value, so
    // `-99999999999999999999 + 1` stays rejected.
    const bool OperandIsLiteral =
        dynamic_cast<const NumberExprAST *>(UE->getOperand()) != nullptr;
    // For a direct literal operand the magnitude check is deferred to the
    // negated value below; for anything else IsTopLevel propagates as before
    // ("-(a + b)" is not "the same literal", and "- -BIG" keeps top-level-ness).
    auto Operand = tryFoldUntypedIntConstant(UE->getOperand(),
                                             OperandIsLiteral ? true : IsTopLevel);
    if (!Operand)
      return std::nullopt;
    llvm::APInt Widened = llvm::APInt(*Operand).sext(Operand->getBitWidth() + 1);
    llvm::APInt Negated = -Widened;
    llvm::APSInt Result(std::move(Negated), /*isUnsigned=*/false);
    if (OperandIsLiteral && !IsTopLevel && !Result.isSignedIntN(64)) {
      llvm::SmallString<48> S;
      Result.toString(S, 10, /*Signed=*/true);
#ifndef TYPECHECKER_NO_ERRORS
      IntegerLiteralOutOfRangeError(UE->getLoc(), S.str().str(), "int",
                                    "-9223372036854775808 .. 9223372036854775807")
          .raise();
#else
      throw std::runtime_error("IntegerLiteralOutOfRangeError");
#endif
      return std::nullopt;
    }
    return Result;
  }

  if (const auto *BE = dynamic_cast<const BinaryExprAST *>(E)) {
    int Op = BE->getOp();
    if (Op != '+' && Op != '-' && Op != '*')
      return std::nullopt;
    // Always false: a binary operator's own operands are independent
    // leaves, not "the same literal" -- see this method's own doc comment.
    //
    // Both sides are folded before either's failure is acted on: the leaf
    // check inside the fold raises as a side effect, so bailing out after a
    // non-constant LHS meant a runtime-variable on the left skipped the check
    // on the right -- `c + 9223372036854775808` compiled and silently added
    // INT_MIN (found by turf-fuzz, with the mirror `9223372036854775808 + c`
    // correctly rejected).
    auto L = tryFoldUntypedIntConstant(BE->getLHS(), false);
    auto R = tryFoldUntypedIntConstant(BE->getRHS(), false);
    if (!L || !R)
      return std::nullopt;
    // Generous headroom (never itself a source of overflow -- only the
    // FINAL destination check, in checkLiteralRepresentable(), is allowed
    // to reject a value) so the fold itself is exact arbitrary-precision
    // arithmetic, per FREEZE.md §6.2 row 6.
    unsigned FoldWidth = std::max(L->getBitWidth(), R->getBitWidth()) * 2 + 8;
    llvm::APInt LW = llvm::APInt(*L).sext(FoldWidth);
    llvm::APInt RW = llvm::APInt(*R).sext(FoldWidth);
    llvm::APInt Result = Op == '+' ? (LW + RW) : Op == '-' ? (LW - RW) : (LW * RW);
    return llvm::APSInt(std::move(Result), /*isUnsigned=*/false);
  }

  // OVH-014 (docs/development/changes/OVH-014.md), FREEZE.md §6.2 row 6:
  // a reference to an `int`-typed compile-time constant (a local `immut`
  // this same fold already proved literal-arithmetic when IT was declared
  // -- VariableSymbol::HasFoldedIntConstant, ResolverSymbolBase.h -- or an
  // `export immut` constant, ResolverConstantSymbol::IntVal) folds exactly
  // like the literal it was initialized from, so `immut a: int =
  // 9223372036854775807; immut b = a + 1;` is now caught HERE at compile
  // time instead of only at runtime (EmitCheckedIntArith). Both fields are
  // plain decimal strings, never an llvm::APSInt, because ResolverSymbolBase.h
  // is deliberately LLVM-free (see either field's own doc comment) -- this
  // is the one place that string gets turned back into a real APSInt for
  // the TypeChecker, the identical getBitsNeeded()-then-APInt(bits, digits,
  // 10) pattern CodegenConstantValue() (CodegenCore.cpp) already uses to do
  // the same conversion at Codegen time.
  if (const auto *VE = dynamic_cast<const VariableExprAST *>(E)) {
    const std::string *Digits = nullptr;
    if (sem::resolvedConstant(*VE) && sem::resolvedConstant(*VE)->Type &&
        sem::resolvedConstant(*VE)->Type->isNamed("int")) {
      Digits = &sem::resolvedConstant(*VE)->IntVal;
    } else if (const VariableSymbol *VS = sem::getResolvedSymbol(*VE)) {
      if (VS->IsImmutable && VS->HasFoldedIntConstant)
        Digits = &VS->FoldedIntConstant;
    }
    if (!Digits)
      return std::nullopt;
    bool Negative = !Digits->empty() && (*Digits)[0] == '-';
    llvm::StringRef Magnitude = Negative ? llvm::StringRef(*Digits).drop_front()
                                          : llvm::StringRef(*Digits);
    unsigned Bits = llvm::APInt::getBitsNeeded(Magnitude, 10) + 1;
    llvm::APInt Value(Bits, Magnitude, 10);
    if (Negative)
      Value = -Value;
    return llvm::APSInt(std::move(Value), /*isUnsigned=*/false);
  }

  return std::nullopt;
}


void TypeChecker::checkLiteralRepresentable(const ExprAST *ValueExpr,
                                            const TurfType *DestType,
                                            SourceLocation Loc) {
  if (!ValueExpr || !DestType)
    return;

  bool IsInt = DestType->isNamed("int");
  bool IsInt32 = DestType->isNamed("int32");
  bool IsDouble = DestType->isNamed("double");
  if (!IsInt && !IsInt32 && !IsDouble)
    return;

  auto Folded = tryFoldUntypedIntConstant(ValueExpr, /*IsTopLevel=*/true);
  if (!Folded)
    return; // not a pure literal-arithmetic tree -- nothing to check here

  const llvm::APSInt &V = *Folded;
  llvm::SmallString<48> S;
  V.toString(S, 10, /*Signed=*/true);
  std::string ExactStr = S.str().str();
  // The primary span is the literal itself, not the declaration it sits in.
  if (ValueExpr->getSpan().Line > 0)
    Loc = ValueExpr->getSpan();

#ifndef TYPECHECKER_NO_ERRORS
  if (IsInt) {
    if (!V.isSignedIntN(64))
      IntegerLiteralOutOfRangeError(Loc, ExactStr, "int",
                                    "-9223372036854775808 .. 9223372036854775807")
          .raise();
  } else if (IsInt32) {
    if (!V.isSignedIntN(32))
      IntegerLiteralOutOfRangeError(Loc, ExactStr, "int32",
                                    "-2147483648 .. 2147483647")
          .raise();
  } else if (IsDouble) {
    // See TypeChecker.h's own doc comment on why this requires fitting
    // int64 FIRST, rather than checking double-exactness against the
    // literal's true (possibly wider) value directly.
    if (!V.isSignedIntN(64)) {
      IntegerLiteralOutOfRangeError(Loc, ExactStr, "int",
                                    "-9223372036854775808 .. 9223372036854775807")
          .raise();
      return;
    }
    llvm::APFloat AsDouble(0.0);
    llvm::APFloat::opStatus St =
        AsDouble.convertFromAPInt(V, /*IsSigned=*/true, llvm::APFloat::rmNearestTiesToEven);
    if (St & llvm::APFloat::opInexact)
      IntegerLiteralNotExactAsDoubleError(Loc, ExactStr).raise();
  }
#else
  (void)ExactStr;
  if ((IsInt && !V.isSignedIntN(64)) || (IsInt32 && !V.isSignedIntN(32)))
    throw std::runtime_error("IntegerLiteralOutOfRangeError");
#endif
}


bool TypeChecker::untypedLiteralAcquiresInt32(const ExprAST *Val, const TurfType *Dest) {
  if (!Val || !Dest || !Dest->isInt32())
    return false;
  return tryFoldUntypedIntConstant(Val, /*IsTopLevel=*/true).has_value();
}


bool TypeChecker::arrayLiteralWidensToNullableRefs(const ExprAST *Val,
                                                   const TurfType *Dest) {
  if (!dynamic_cast<const ArrayLiteralExprAST *>(Val))
    return false;
  TurfTypePtr From = getType(Val);
  const auto *L = dynamic_cast<const ::ArrayType *>(Dest);
  const auto *R = dynamic_cast<const ::ArrayType *>(From.get());
  if (!L || !R || L->getSize() < 0 || L->getSize() != R->getSize() ||
      !L->getElementType()->isNullableReference())
    return false;
  const auto *LE = dynamic_cast<const TurfPointerType *>(L->getElementType());
  const auto *RE = dynamic_cast<const TurfPointerType *>(R->getElementType());
  // Every element `null` (the literal is `null[n]`), or every one `&N`.
  const bool Widens =
      LE && (R->getElementType()->isNull() ||
             (RE && R->getElementType()->isReference() &&
              LE->getPointee()->getName() == RE->getPointee()->getName()));
  if (!Widens)
    return false;
  // Codegen builds the literal from its CachedType: `null[n]` has no
  // pointer element type of its own.
  auto Widened = makeArrayType(L->getElementTypePtr(), L->getSize());
  sem::setTypeFor(*Val, SemanticModel::TypeRole::Literal, Widened);
  setType(Val, Widened);
  return true;
}


bool TypeChecker::nullablePlaceNarrows(const ExprAST *Val, const TurfType *Dest) {
  // A `&?T` is never a `&T` by type (typesCompatible()); a variable or field
  // path is, where NullabilityPass proves it non-null (AN-4).
  if (!Val || !Dest || !Dest->isReference() || Dest->isNullableReference())
    return false;
  TurfTypePtr From = getType(Val);
  if (!From || !From->isNullableReference() || !NullablePlace::isPlace(Val))
    return false;
  const auto *S = static_cast<const TurfPointerType *>(From.get());
  const auto *D = dynamic_cast<const TurfPointerType *>(Dest);
  if (!D || !S->getPointee() || !D->getPointee() ||
      !typesCompatible(S->getPointee().get(), D->getPointee().get()) ||
      !typesCompatible(D->getPointee().get(), S->getPointee().get()))
    return false;
  markNeedsNonNull(Val->getNodeID());
  return true;
}


void TypeChecker::checkCallArgsRepresentable(
    const std::vector<std::unique_ptr<ExprAST>> &Args,
    const std::vector<FunctionParam> &Params, SourceLocation Loc,
    size_t ParamOffset) {
  if (ParamOffset >= Params.size())
    return;
  size_t Count = std::min(Args.size(), Params.size() - ParamOffset);
  for (size_t i = 0; i < Count; ++i) {
    const TurfType *ParamTy = Params[i + ParamOffset].Type.get();
    if (ParamTy)
      checkLiteralRepresentable(Args[i].get(), ParamTy, Loc);
  }
}


// ─── Overload-resolution type compatibility ───────────────────────────────────

// ─── Binary type inference ────────────────────────────────────────────────────

bool TypeChecker::inferArithmeticType(SourceLocation Loc, int Op,
                                      const TurfType *LhsTy,
                                      const TurfType *RhsTy,
                                      TurfTypePtr &ResultOut) {
  // If either side is unknown (nullptr), we can't check — be permissive.
  if (!LhsTy || !RhsTy) {
    ResultOut = nullptr;
    return true;
  }

  // String arithmetic ('+' concatenation) is no longer hardcoded here -- it
  // goes through operator overload resolution in visitBinary() (see
  // strings.tr's `operator +(string, string)`), which runs BEFORE this
  // function is ever called and returns early on a match. Reaching this
  // function with a string-typed operand therefore means no operator
  // matched (either `strings` isn't imported, or the combination genuinely
  // has no overload, e.g. `s - 1`) -- fall through to the generic mismatch
  // error below, which gets a string-specific hint.

  // ── numeric arithmetic ───────────────────────────────────────────────────
  if (LhsTy->isNumeric() && RhsTy->isNumeric()) {
    // Promote to double if either operand is double
    if (LhsTy->isDouble() || RhsTy->isDouble()) {
      ResultOut = TurfDouble();
    } else {
      // int/bool arithmetic → int
      ResultOut = TurfInt();
    }
    return true;
  }

  // ── anything else is a mismatch ──────────────────────────────────────────
  std::string Hint;
  if (LhsTy->isString() || RhsTy->isString()) {
    Hint = "Convert the operand that is not a `string` first, e.g. `n to "
           "string`: `" + OpToDisplayString(Op) + "` on strings comes from the "
           "`strings` module, which works on two `string`s.";
  } else if (LhsTy->isStruct() || RhsTy->isStruct()) {
    // Distinguishes two different reasons this can happen: no overload was
    // ever declared for this operator on these types at all, OR one WAS
    // declared but didn't match because operator resolution requires an
    // EXACT type match on both operands (no int->double widening the way
    // ordinary function-call arguments get, see visitBinary()'s operator-
    // resolution gate) -- e.g. only `operator +(Vec2, double)` exists and
    // this call passed an int. Naming both possibilities here avoids the
    // false impression that no '+' overload exists at all when one
    // actually does, just not for this exact pairing.
    // The result type is the operator's to choose; the struct operand's own
    // type is the likeliest, and a real type reads better than a placeholder.
    const std::string Result = (LhsTy->isStruct() ? LhsTy : RhsTy)->getName();
    const bool Numeric = (LhsTy->isInt() || LhsTy->isDouble() || RhsTy->isInt() ||
                          RhsTy->isDouble());
    Hint = "Declare `operator " + OpToDisplayString(Op) + "(a: " +
           LhsTy->getName() + ", b: " + RhsTy->getName() + "): " + Result +
           " { ... }`, or make the operands match an existing overload's "
           "parameter types exactly" +
           std::string(Numeric ? ": an operator never converts an `int` to a `double`."
                               : ".");
  }
  reportError(Loc,
              codeForMismatch(LhsTy, RhsTy, ErrCode::ArithmeticOperand),
              "I cannot use `" + OpToDisplayString(Op) + "` on " +
                  SpanLabels::aType(LhsTy) + " and " + SpanLabels::aType(RhsTy) + ".",
              {}, hintForMismatch(LhsTy, RhsTy, Hint));
  ResultOut = nullptr;
  return false;
}


TurfTypePtr TypeChecker::inferRelationalType(SourceLocation Loc, int Op,
                                             const TurfType *LhsTy,
                                             const TurfType *RhsTy) {
  // Unknown types — let it pass (permissive)
  if (!LhsTy || !RhsTy)
    return TurfBool();

  // Logical operators (&& / ||) take two bools; there is no truthiness, and
  // Codegen lowers them on `i1` values.
  if (Op == -20 /*TOK_AND*/ || Op == -21 /*TOK_OR*/) {
    if (LhsTy->isBool() && RhsTy->isBool())
      return TurfBool();
    reportError(Loc, ErrCode::ArithmeticOperand,
                "I cannot use `" + std::string(Op == -20 ? "&&" : "||") +
                    "` on " + SpanLabels::aType(LhsTy) + " and " +
                    SpanLabels::aType(RhsTy) + ": both operands must be `bool`s.",
                {}, "Write a comparison, e.g. `n != 0 && m != 0`.");
    return TurfBool();
  }

  // Equality (== / !=): same type, or both numeric.
  //
  // Only -9/-10 (TOK_EQ/TOK_NEQ, the real tokens for == and !=) actually
  // reach here in practice -- the 'e'/'n'/'='/'!' character checks that used
  // to sit alongside them were similarly dead: the lexer never emits a bare
  // 'e' or 'n' token (those characters only ever appear inside identifiers),
  // '=' alone is TOK_ASSIGN (a different token, not routed to this
  // function), and a bare '!' is consumed entirely inside ParseUnary()
  // (desugared into `operand != true`, never surviving as its own binary
  // operator token). Removed rather than left in as a source of confusion
  // about some alternate operator encoding that doesn't exist.
  if (Op == -9 /*TOK_EQ*/ || Op == -10 /*TOK_NEQ*/) {
    // Struct instances specifically -- reject BEFORE the "same name" check
    // below, which would otherwise accept two same-struct-typed operands
    // (both getName() == "Point") and hand back TurfBool() as if this were
    // a real, meaningful comparison. Codegen has no struct-equality
    // lowering at all -- it emits a raw FCmp/ICmp on the whole aggregate
    // LLVM struct value, which is invalid IR for anything but a true
    // scalar. Confirmed via two `Point{x:1}` instances compiled with `==`:
    // "Internal compiler error: generated LLVM IR is invalid... Invalid
    // operand types for FCmp instruction" -- a confusing ICE for what's
    // actually just an unsupported (for now) language feature, not a
    // compiler bug.
    // Two values of one generic instance (`List<int>`, `Box<int>`) are
    // structs too, though their type is a GenericType rather than a
    // TurfStructType. Two different instances fall through to the "Cannot
    // compare A with B" message below, which names both.
    const bool SameGenericInstance =
        dynamic_cast<const GenericType *>(LhsTy) &&
        dynamic_cast<const GenericType *>(RhsTy) &&
        LhsTy->getName() == RhsTy->getName();
    auto PayloadEnum = [](const TurfType *T) {
      const TurfTypePtr R = Symbols() ? Symbols()->LookupType(T->getName()) : nullptr;
      return T->isPayloadEnum() || (R && R->isPayloadEnum());
    };
    if (LhsTy->getName() == RhsTy->getName() && PayloadEnum(&*LhsTy)) {
      const std::string Name = TypeIdentity::bareName(LhsTy->getName());
      reportError(Loc, ErrCode::InvalidComparison,
                  "I cannot compare two `" + Name + "` values with `" + OpToDisplayString(Op) +
                      "`, because its variants carry fields.",
                  {},
                  "Match the variant with `compare`, e.g. `compare s { " + Name +
                      "::V(..) => true, _ => false }`, or declare `operator ==` for the type.");
      return TurfBool();
    }
    if (LhsTy->isStruct() || RhsTy->isStruct() || SameGenericInstance) {
      reportError(Loc, ErrCode::InvalidComparison,
                  "I cannot compare two `" + LhsTy->getName() + "` structs with `" +
                      OpToDisplayString(Op) + "`: a struct has no built-in comparison.",
                  {},
                  "Compare the fields you care about, e.g. `a.x == b.x`, or "
                  "declare `operator ==` for the type.");
      return TurfBool();
    }
    // Arrays, for the same reason: two `int[3]`s share a type name, so the
    // check below let `a == b` through to a raw FCmp on the whole aggregate
    // (an internal compiler error), and two slices compared their
    // `{ ptr, length }` pairs the same way. Whether two views are "equal"
    // could mean same elements or same storage, so it is spelled out instead.
    if (LhsTy->isArray() || RhsTy->isArray()) {
      reportError(Loc, ErrCode::InvalidComparison,
                  "I cannot compare arrays with `" + OpToDisplayString(Op) + "`.",
                  {},
                  "Compare their lengths, then their elements in a loop, e.g. "
                  "`for (i, x) in a { if x != b[i] { ... } }`.",
                  "");
      return TurfBool();
    }
    // `err == MathError::DivisionByZero` inside `recover as err run { ... }`
    // (docs/architecture/errors_and_recover.md): `err`'s type is AnyErrorType
    // (its real concrete error type isn't knowable at compile time -- `!T`
    // doesn't restrict which declared error type a call can fail with), so the
    // ordinary "same getName()" check below can never match it against a
    // real TurfUserErrorType. Allowed specifically (and only) when one side
    // is AnyErrorType and the other is a genuine declared error-type value.
    if ((LhsTy->isAnyError() && RhsTy->isUserError()) ||
        (RhsTy->isAnyError() && LhsTy->isUserError()))
      return TurfBool();

    // Same type or both numeric is fine -- EXCLUDING string. Two strings
    // must resolve via an `operator ==`/`operator !=` overload instead (see
    // STRING_UFCS_OPERATOR_CHAR_RFC.md's build notes, "Blocker 2"): leaving
    // string in this same-name shortcut would let `s1 == s2` compile to a
    // raw pointer-identity ICmp on the underlying i8* whenever no operator
    // overload is visible -- silently comparing addresses while LOOKING
    // like a real string comparison, which is far worse than a compile
    // error. visitBinary()'s operator-resolution gate (above, before this
    // function is ever called) already handles the case where an overload
    // IS visible; reaching here with two strings means none was.
    if (LhsTy->getName() == RhsTy->getName() && !LhsTy->isString())
      return TurfBool();
    if (LhsTy->isNumeric() && RhsTy->isNumeric())
      return TurfBool();

    // Allow comparing pointers to null -- but not two strings against each
    // other (same rationale as directly above). A string still legitimately
    // compares against null/an actual pointer type here.
    if (!(LhsTy->isString() && RhsTy->isString())) {
      bool isLhsPtrOrNull = LhsTy->isPointer() || LhsTy->isNull() || LhsTy->isNamed("ptr") || LhsTy->isNamed("void*") || LhsTy->isString();
      bool isRhsPtrOrNull = RhsTy->isPointer() || RhsTy->isNull() || RhsTy->isNamed("ptr") || RhsTy->isNamed("void*") || RhsTy->isString();
      if (isLhsPtrOrNull && isRhsPtrOrNull)
        return TurfBool();
    }

    reportError(Loc, ErrCode::InvalidComparison,
                "I cannot compare " + SpanLabels::aType(LhsTy) + " with " +
                         SpanLabels::aType(RhsTy) + ".",
                {},
                (LhsTy->isNull() || RhsTy->isNull())
                    ? "Remove the comparison, or make the variable a pointer or "
                      "a `&?` reference: only those can be `null`."
                    : "Compare two operands of the same type, converting one "
                      "with `to` where they differ.");
    return TurfBool(); // continue with bool to limit cascade errors
  }

  // Ordering operators (< > <= >=): both must be numeric. String ordering
  // used to be hardcoded here (byte-by-byte via strcmp) but now goes through
  // operator overload resolution instead (strings.tr's `operator </>/<=/>=`),
  // handled by visitBinary()'s operator-resolution gate before this function
  // is ever called -- reaching here with two strings means no overload was
  // visible, so it correctly falls through to the generic error below.

  // char ordering is built in (byte-value comparison) but, per
  // STRING_UFCS_OPERATOR_CHAR_RFC.md \u00a73, char is deliberately NOT isNumeric()
  // -- so without this explicit branch it would fall through to the
  // isNumeric()&&isNumeric() check below and be rejected. This branch is the
  // one place char's built-in ordering actually gets granted.
  if (LhsTy->isChar() && RhsTy->isChar())
    return TurfBool();

  if (LhsTy->isEnum() || RhsTy->isEnum()) {
    std::string EnumName = LhsTy->isEnum() ? LhsTy->getName() : RhsTy->getName();
    reportError(Loc, ErrCode::InvalidComparison,
                "I cannot order the enum `" + EnumName + "` with `" +
                     OpToDisplayString(Op) + "`: only `==` and `!=` compare enum variants.",
                {}, "Convert both to `int` first: `(a to int) < (b to int)`.");
    return TurfBool();
  }

  if (LhsTy->isNumeric() && RhsTy->isNumeric())
    return TurfBool();

  // #337: two values of one type that has no order get a hint about that
  // type; converting with `to` only helps operands of different types.
  std::string OrderHint =
      "Compare two operands of the same type, converting one with `to` where they differ.";
  if (LhsTy->getName() == RhsTy->getName()) {
    const std::string OpText = OpToDisplayString(Op);
    if (const auto *ST = defaultStructOf(LhsTy)) {
      const std::string Field = ST->getFields().empty() ? "" : ST->getFields().front().Name;
      OrderHint = (Field.empty() ? std::string("Order by a field")
                                 : "Order by a field, e.g. `a." + Field + " " + OpText + " b." +
                                       Field + "`") +
                  ", or declare `operator " + OpText + "(a: " + ST->getName() + ", b: " +
                  ST->getName() + "): bool` for `" + ST->getName() + "`.";
    } else {
      OrderHint = "Only numbers, `char`s, `string`s and types that declare `operator " + OpText +
                  "` have an order; compare something of one of those types instead.";
    }
  }
  reportError(Loc, ErrCode::InvalidComparison,
              "I cannot compare " + SpanLabels::aType(LhsTy) + " with " +
                       SpanLabels::aType(RhsTy) + " using `" +
                       OpToDisplayString(Op) + "`.",
              {}, OrderHint);
  return TurfBool(); // continue with bool
}
