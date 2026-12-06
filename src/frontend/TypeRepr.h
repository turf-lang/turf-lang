/**
 * @file TypeRepr.h
 * @brief Type syntax: a type as the source writes it (F-S3b stage 2, #375).
 *
 * The parser builds a TypeRepr for every type it reads (ParseType()) and the
 * AST holds only these. A TypeRepr is syntax: `Node` is the name `Node` with
 * no module, `T` is the name `T` whether or not a type parameter of that name
 * is in scope, and nothing about it is ever resolved. What a written type
 * MEANS is a TurfType (sema/Types.h), which only the Resolver builds from a
 * TypeRepr and which is recorded in the SemanticModel or a registry
 * (sema/Decisions.h's `sem::` accessors) -- so a syntax tree cannot hold a
 * resolved type by construction (INV-TYPE-4).
 *
 * Immutable and shared: a monomorphized clone shares its template's
 * TypeReprs, and nothing distinguishes the two copies but the node they hang
 * off.
 *
 * Deliberately not polymorphic (no virtual function): kind() and reprAs<>()
 * are the only way to look inside one, and a dynamic_cast from a TypeRepr to
 * a TurfType class -- which would compile for polymorphic classes and always
 * yield null -- does not compile. Always held by a shared_ptr made with
 * make_shared<Derived>, which destroys it as what it is.
 */
#ifndef TURF_FRONTEND_TYPEREPR_H
#define TURF_FRONTEND_TYPEREPR_H

#include "frontend/Lexer.h" // SourceLocation

#include <memory>
#include <mutex>
#include <string>
#include <vector>

class TurfType;
using TurfTypePtr = std::shared_ptr<TurfType>;

class TypeRepr;
using TypeReprPtr = std::shared_ptr<const TypeRepr>;

class TypeRepr {
public:
  enum class Kind {
    Builtin,    ///< a keyword type: `int`, `string`, `ptr`, `guess`, ...
    Named,      ///< `Name`, `Module::Name`, `Name<Args>`, `Module::Name<Args>`
    Param,      ///< a declared type parameter the parser itself refers to
    Pointer,    ///< `T*`, `&T`, `&?T`
    Array,      ///< `T[N]`, `T[]`, `T[N]` with N a size parameter
    Function,   ///< `fn(A, B): R`
    ErrorUnion, ///< `!T`
  };

  Kind kind() const { return K; }
  /// Where the type starts in the source ({0,0} for one the parser
  /// synthesized, such as a method's `self`).
  const SourceLocation &loc() const { return Loc; }

  /// The type as diagnostics have always printed it: the name of the type
  /// this syntax builds before resolution (lowerSyntax()->getName()).
  std::string spelling() const;

protected:
  TypeRepr(Kind K, SourceLocation Loc) : K(K), Loc(std::move(Loc)) {}
  ~TypeRepr() = default;

private:
  friend TurfTypePtr lowerSyntax(const TypeRepr *R);
  Kind K;
  SourceLocation Loc;
  // lowerSyntax()'s answer, built once: it depends on nothing but this
  // syntax, and a reader may hold a raw pointer into it as long as it holds
  // the syntax (a node the Resolver never reached answers it, DX-8).
  mutable std::once_flag LowerOnce;
  mutable TurfTypePtr Lowered;
};

class BuiltinTypeRepr : public TypeRepr {
public:
  enum class Which { Int, Int32, Double, Bool, Char, String, Void, Ptr, Guess };
  BuiltinTypeRepr(Which W, SourceLocation Loc) : TypeRepr(Kind::Builtin, std::move(Loc)), W(W) {}
  Which which() const { return W; }
  /// The keyword: "int", "int32", ..., "ptr", "guess".
  const char *keyword() const;

private:
  Which W;
};

/// A type named by the program: `Node`, `json::Node`, `List<int>`. The
/// module is the qualifier exactly as written after alias expansion
/// (ParserModule's ModuleKeyFor()), empty when unqualified.
class NamedTypeRepr : public TypeRepr {
public:
  NamedTypeRepr(std::string Module, std::string Name, std::vector<TypeReprPtr> Args,
                SourceLocation Loc, SourceLocation NameLoc)
      : TypeRepr(Kind::Named, std::move(Loc)), Module(std::move(Module)),
        Name(std::move(Name)), Args(std::move(Args)), NameLoc(std::move(NameLoc)) {}
  const std::string &module() const { return Module; }
  const std::string &name() const { return Name; }
  /// The type arguments of `Name<Args>`; empty for a plain name.
  const std::vector<TypeReprPtr> &args() const { return Args; }
  bool isGeneric() const { return !Args.empty(); }
  /// Where the name itself is written (after any `Module::`).
  const SourceLocation &nameLoc() const { return NameLoc; }

private:
  std::string Module, Name;
  std::vector<TypeReprPtr> Args;
  SourceLocation NameLoc;
};

/// A reference to a type parameter the parser builds itself, never read
/// from a type the source writes (a generic method's own `::<T>` forwarding).
class ParamTypeRepr : public TypeRepr {
public:
  ParamTypeRepr(std::string Name, SourceLocation Loc)
      : TypeRepr(Kind::Param, std::move(Loc)), Name(std::move(Name)) {}
  const std::string &name() const { return Name; }

private:
  std::string Name;
};

class PointerTypeRepr : public TypeRepr {
public:
  enum class Which { Raw, Reference, NullableReference }; ///< `T*`, `&T`, `&?T`
  PointerTypeRepr(Which W, TypeReprPtr Pointee, SourceLocation Loc)
      : TypeRepr(Kind::Pointer, std::move(Loc)), W(W), Pointee(std::move(Pointee)) {}
  Which which() const { return W; }
  const TypeReprPtr &pointee() const { return Pointee; }

private:
  Which W;
  TypeReprPtr Pointee;
};

class ArrayTypeRepr : public TypeRepr {
public:
  /// @p Size is -1 for `T[]` and for a size parameter, named in @p SizeParam.
  ArrayTypeRepr(TypeReprPtr Element, int Size, std::string SizeParam, SourceLocation Loc)
      : TypeRepr(Kind::Array, std::move(Loc)), Element(std::move(Element)), Size(Size),
        SizeParam(std::move(SizeParam)) {}
  const TypeReprPtr &element() const { return Element; }
  int size() const { return Size; }
  const std::string &sizeParam() const { return SizeParam; }

private:
  TypeReprPtr Element;
  int Size;
  std::string SizeParam;
};

class FunctionTypeRepr : public TypeRepr {
public:
  FunctionTypeRepr(std::vector<TypeReprPtr> Params, TypeReprPtr Return, SourceLocation Loc)
      : TypeRepr(Kind::Function, std::move(Loc)), Params(std::move(Params)),
        Return(std::move(Return)) {}
  const std::vector<TypeReprPtr> &params() const { return Params; }
  const TypeReprPtr &returnType() const { return Return; }

private:
  std::vector<TypeReprPtr> Params;
  TypeReprPtr Return;
};

class ErrorUnionTypeRepr : public TypeRepr {
public:
  ErrorUnionTypeRepr(TypeReprPtr Success, SourceLocation Loc)
      : TypeRepr(Kind::ErrorUnion, std::move(Loc)), Success(std::move(Success)) {}
  const TypeReprPtr &success() const { return Success; }

private:
  TypeReprPtr Success;
};

/// The kind-checked downcast: null when @p R is not a @p T.
template <class T> const T *reprAs(const TypeRepr *R);
template <> inline const BuiltinTypeRepr *reprAs(const TypeRepr *R) {
  return R && R->kind() == TypeRepr::Kind::Builtin ? static_cast<const BuiltinTypeRepr *>(R) : nullptr;
}
template <> inline const NamedTypeRepr *reprAs(const TypeRepr *R) {
  return R && R->kind() == TypeRepr::Kind::Named ? static_cast<const NamedTypeRepr *>(R) : nullptr;
}
template <> inline const ParamTypeRepr *reprAs(const TypeRepr *R) {
  return R && R->kind() == TypeRepr::Kind::Param ? static_cast<const ParamTypeRepr *>(R) : nullptr;
}
template <> inline const PointerTypeRepr *reprAs(const TypeRepr *R) {
  return R && R->kind() == TypeRepr::Kind::Pointer ? static_cast<const PointerTypeRepr *>(R) : nullptr;
}
template <> inline const ArrayTypeRepr *reprAs(const TypeRepr *R) {
  return R && R->kind() == TypeRepr::Kind::Array ? static_cast<const ArrayTypeRepr *>(R) : nullptr;
}
template <> inline const FunctionTypeRepr *reprAs(const TypeRepr *R) {
  return R && R->kind() == TypeRepr::Kind::Function ? static_cast<const FunctionTypeRepr *>(R) : nullptr;
}
template <> inline const ErrorUnionTypeRepr *reprAs(const TypeRepr *R) {
  return R && R->kind() == TypeRepr::Kind::ErrorUnion ? static_cast<const ErrorUnionTypeRepr *>(R) : nullptr;
}

/// Whether @p A and @p B are the same type syntax: the same kinds, names,
/// modules and sizes, wherever they are written. Either may be null.
bool sameTypeSyntax(const TypeRepr *A, const TypeRepr *B);
inline bool sameTypeSyntax(const TypeReprPtr &A, const TypeReprPtr &B) {
  return sameTypeSyntax(A.get(), B.get());
}

/// True for bare `void`, the one written type only a return type may be.
bool isVoidRepr(const TypeRepr *R);
/// True for `guess`.
bool isGuessRepr(const TypeRepr *R);

/**
 * @brief The type @p R builds with nothing resolved: every name is the
 *        spelling (a bare `NamedType`/`GenericType`), a type parameter is a
 *        name like any other.
 *
 * For a reader that has no resolution to go by and wants the type as the
 * parser alone can know it: the parser's own provisional registrations
 * (a struct's fields before the Resolver registers resolved ones), the
 * `sem::` accessors' answer for a node the Resolver never reached (DX-8
 * recovery), and the Resolver's input. Null for null.
 */
TurfTypePtr lowerSyntax(const TypeRepr *R);
inline TurfTypePtr lowerSyntax(const TypeReprPtr &R) { return lowerSyntax(R.get()); }

#endif // TURF_FRONTEND_TYPEREPR_H
