#ifndef TYPE_CHECKER_INTERNAL_H
#define TYPE_CHECKER_INTERNAL_H

// Private, implementation-only forward declarations shared across the 5
// TypeCheckerCore/Expr/Stmt/Decl/Call.cpp files (the split of the original
// monolithic TypeChecker.cpp -- see docs/architecture/compiler_pipeline.md).
// NOT part of the compiler's public interface (that's TypeChecker.h) -- these
// are free functions (not TypeChecker:: methods, which are already all
// visible across files via the class declaration in TypeChecker.h) that used
// to be `static`/anonymous-namespace-local in the monolith but are called
// from more than one of the new files, so they need real external linkage
// now.

#include "frontend/Lexer.h"                 // SourceLocation
#include "resolve/ResolverSymbolBase.h"    // ResolverSourceLocation
#include "sema/Types.h"                 // TurfType

class ExprAST;
class FuncDefExprAST;
namespace Monomorphize {
class InstantiationCollector;
}

// toSourceLocation() is a single `inline` function shared with the Resolver
// split -- see ResolverSymbolBase.h's doc comment (already pulled in
// transitively via ResolverSymbolBase.h below).

// Defined in TypeCheckerCall.cpp (next to its main partner,
// ufcsReceiverTypeMatches). Exact (no numeric coercion) type-equality check,
// used by TypeCheckerExpr.cpp's visitBinary (operator-overload candidate
// matching) as well as TypeCheckerCall.cpp's own UFCS receiver matching.
bool sameTypeExact(const TurfType *A, const TurfType *B);

// LG-5, defined in TypeCheckerLambda.cpp: whether a lambda still has a
// parameter or return type its writer left out; @p E as such a lambda, or
// null; and whether a call has one among its arguments.
bool hasOmittedTypes(const FuncDefExprAST &Lambda);
const FuncDefExprAST *lambdaWithOmittedTypes(const ExprAST *E);
bool hasOmittedLambda(const std::vector<std::unique_ptr<ExprAST>> &Args);
/// The struct @p T names (a TurfStructType, or the registered struct of a
/// NamedType or GenericType), or null.
const TurfStructType *defaultStructOf(const TurfType *T);

// LANG-001: defined in TypeCheckerCall.cpp, next to sameTypeExact() (its
// self operand is a deliberate, documented relaxation of that rule -- see
// its own doc comment). Used by TypeCheckerCall.cpp's own visitArrayAccess()
// (operator[] read) and TypeCheckerExpr.cpp's visitAssignment()
// (operator[]= write).
bool operatorSelfOperandMatches(const TurfType *ParamTy,
                                const TurfType *BaseTy);

// TYPE-002: defined in TypeCheckerDecl.cpp, next to their only ORIGINAL
// caller (visitVarDecl's `guess`-inference gate). isFullyConcreteType() is
// ALSO used by TypeCheckerCall.cpp's visitFuncCall/visitMethodCall as of
// S14a, to gate their own MonoCollector_->record() calls on the computed
// substitution being genuinely concrete, not just non-empty -- see
// isFullyConcreteType()'s own doc comment for the real bug this fixes
// (a generic function calling another generic function through its own
// still-open type parameter used to record a bogus, non-concrete
// instantiation request, harmless under erasure but a hard INV-GEN-1
// assertion failure once erasure is gone).
bool isOrWrapsGenericParam(const TurfType *Ty);
bool isFullyConcreteType(const TurfType *Ty);

// `G::default()`/`G::new(...)` has the bare type `G` and cannot know its own
// type arguments; when the place it flows into wants a concrete `G<A>` (a
// declaration, an assignment, an argument, a `return`), this hands that type
// to the call (FuncCallExprAST::ConstructedType), which Codegen builds.
// Defined in TypeCheckerCall.cpp.
void noteConstructedType(const ExprAST *E, const TurfTypePtr &Expected);

// Defined and documented in TypeCheckerDecl.cpp. Also called by
// Monomorphize::drainStructRequests() for a struct clone's own fields, since a
// clone is never type-checked: `List<Big>`'s `h: &ListHeader<Big>` (LEC-009)
// has no other site that would request `ListHeader<Big>`.
void recordGenericFieldInstantiations(const TurfTypePtr &Ty, SourceLocation Loc,
                                      ExprAST *Site,
                                      Monomorphize::InstantiationCollector *Collector);

// LEC-003: defined in ResolverDecl.cpp and documented in Resolver.h (declared
// here too so the TypeChecker needn't pull in the whole Resolver). True the
// first time a warning of this kind is reported at this location in the
// current compile -- the TypeChecker runs over every function body twice, and
// a warning raised from it would otherwise print twice.
bool FirstWarningAt(const std::string &Kind, const SourceLocation &Loc);

#endif
