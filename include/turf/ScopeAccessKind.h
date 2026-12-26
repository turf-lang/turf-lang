#ifndef TURF_SCOPE_ACCESS_KIND_H
#define TURF_SCOPE_ACCESS_KIND_H

// Part of the query facade (turf/Analysis.h): AnalysisResult::scopeKindOf()
// answers with one of these, from the result's SemanticModel.

// What a `Left::Right` scope-access expression (ScopeAccessExprAST) turns
// out to mean, decided by the Resolver (the parser stays fully agnostic).
// Unresolved is a node the Resolver has not decided -- no entry in the model;
// a clone starts there.
enum class ScopeAccessKind {
    Unresolved,
    EnumVariant,      // Color::Red
    ModuleFunctionRef, // io::printline (as a call target)
    ModuleTypeRef,     // list::List<int> (in type position)
    StaticMethodRef,   // StructName::method(...) (as a call target, no instance)
    ModuleConstantRef, // math::PI -- a qualified reference to an `export immut` constant
    ConstructorCall,   // StructName::new(...) (as a call target)
    DefaultConstruct,  // StructName::default() (as a call target)
    // ErrorType::Variant -- a bare, non-callable reference to a user-
    // declared `error` type's variant
    // (docs/architecture/errors_and_recover.md), e.g. the
    // `MathError::DivisionByZero` in `err == MathError::DivisionByZero` or
    // `return MathError::DivisionByZero;`. Semantically identical to
    // EnumVariant (bare name, no payload, rejected if called) -- kept as a
    // separate kind rather than reusing EnumVariant only because error types
    // lower differently in Codegen (a tag string, not an integer ordinal) and
    // participate in `!T`/`recover`/AnyErrorType comparisons that plain enums
    // don't.
    ErrorVariantRef,
    // `ErrorType::Variant(args)` -- the construction of an error value, as a
    // call target. A variant with N >= 1 declared payload fields takes those N
    // arguments, or N + 1 where the extra trailing `string` is the message
    // (LEC-004, FREEZE.md §6.18); a variant with no fields takes exactly one
    // argument, its message (STD-002, ARCHITECTURE_OVERHAUL.md
    // §8/§15.6(c)). Any other count is rejected by Resolver::visitFuncCall()'s
    // isErrorTypeName() branch (ResolverCall.cpp). Reuses `Left::Right(args)`'s
    // existing generic call parsing (§2.3/§2.5 of errors_and_recover.md) with
    // zero new grammar, exactly like ConstructorCall/DefaultConstruct above.
    // (Named ErrorVariantConstructWithMessage until LEC-004 gave variants
    // fields of their own.)
    ErrorVariantConstruct,
    // Shape::Empty -- a variant of an `enum` some of whose variants carry
    // fields (F-14b): a value where the variant has none, and a pattern's head.
    PayloadEnumVariant,
    // Shape::Circle(2.0) -- builds one, a value per field.
    PayloadEnumConstruct,
};

#endif
