/**
 * @file TypeRepr.cpp
 * @brief Type syntax (F-S3b stage 2): spelling and the unresolved lowering.
 */
#include "frontend/TypeRepr.h"

#include "sema/Types.h"

const char *BuiltinTypeRepr::keyword() const {
  switch (W) {
  case Which::Int: return "int";
  case Which::Int32: return "int32";
  case Which::Double: return "double";
  case Which::Bool: return "bool";
  case Which::Char: return "char";
  case Which::String: return "string";
  case Which::Void: return "void";
  case Which::Ptr: return "ptr";
  case Which::Guess: return "guess";
  }
  return "";
}

bool isVoidRepr(const TypeRepr *R) {
  const auto *B = reprAs<BuiltinTypeRepr>(R);
  return B && B->which() == BuiltinTypeRepr::Which::Void;
}

bool isGuessRepr(const TypeRepr *R) {
  const auto *B = reprAs<BuiltinTypeRepr>(R);
  return B && B->which() == BuiltinTypeRepr::Which::Guess;
}

bool sameTypeSyntax(const TypeRepr *A, const TypeRepr *B) {
  if (A == B)
    return true;
  if (!A || !B || A->kind() != B->kind())
    return false;
  auto SameList = [](const std::vector<TypeReprPtr> &X, const std::vector<TypeReprPtr> &Y) {
    if (X.size() != Y.size())
      return false;
    for (size_t I = 0; I < X.size(); ++I)
      if (!sameTypeSyntax(X[I], Y[I]))
        return false;
    return true;
  };
  switch (A->kind()) {
  case TypeRepr::Kind::Builtin:
    return reprAs<BuiltinTypeRepr>(A)->which() == reprAs<BuiltinTypeRepr>(B)->which();
  case TypeRepr::Kind::Named: {
    const auto *X = reprAs<NamedTypeRepr>(A), *Y = reprAs<NamedTypeRepr>(B);
    return X->module() == Y->module() && X->name() == Y->name() && SameList(X->args(), Y->args());
  }
  case TypeRepr::Kind::Param:
    return reprAs<ParamTypeRepr>(A)->name() == reprAs<ParamTypeRepr>(B)->name();
  case TypeRepr::Kind::Pointer: {
    const auto *X = reprAs<PointerTypeRepr>(A), *Y = reprAs<PointerTypeRepr>(B);
    return X->which() == Y->which() && sameTypeSyntax(X->pointee(), Y->pointee());
  }
  case TypeRepr::Kind::Array: {
    const auto *X = reprAs<ArrayTypeRepr>(A), *Y = reprAs<ArrayTypeRepr>(B);
    return X->size() == Y->size() && X->sizeParam() == Y->sizeParam() &&
           sameTypeSyntax(X->element(), Y->element());
  }
  case TypeRepr::Kind::Function: {
    const auto *X = reprAs<FunctionTypeRepr>(A), *Y = reprAs<FunctionTypeRepr>(B);
    return SameList(X->params(), Y->params()) && sameTypeSyntax(X->returnType(), Y->returnType());
  }
  case TypeRepr::Kind::ErrorUnion:
    return sameTypeSyntax(reprAs<ErrorUnionTypeRepr>(A)->success(),
                          reprAs<ErrorUnionTypeRepr>(B)->success());
  }
  return false;
}

std::string TypeRepr::spelling() const {
  TurfTypePtr T = lowerSyntax(this);
  return T ? T->getName() : "";
}

static TurfTypePtr lowerBuiltin(BuiltinTypeRepr::Which W) {
  using Which = BuiltinTypeRepr::Which;
  switch (W) {
  case Which::Int: return TurfInt();
  case Which::Int32: return TurfInt32();
  case Which::Double: return TurfDouble();
  case Which::Bool: return TurfBool();
  case Which::Char: return TurfChar();
  case Which::String: return TurfString();
  case Which::Void: return TurfVoid();
  case Which::Ptr: return TurfPtr();
  case Which::Guess: return TurfGuess();
  }
  return nullptr;
}

static TurfTypePtr lowerOnce(const TypeRepr *R);

TurfTypePtr lowerSyntax(const TypeRepr *R) {
  if (!R)
    return nullptr;
  std::call_once(R->LowerOnce, [R] { R->Lowered = lowerOnce(R); });
  return R->Lowered;
}

static TurfTypePtr lowerOnce(const TypeRepr *R) {
  switch (R->kind()) {
  case TypeRepr::Kind::Builtin:
    return lowerBuiltin(static_cast<const BuiltinTypeRepr *>(R)->which());
  case TypeRepr::Kind::Named: {
    const auto *N = static_cast<const NamedTypeRepr *>(R);
    if (N->isGeneric()) {
      std::vector<TurfTypePtr> Args;
      Args.reserve(N->args().size());
      for (const auto &A : N->args())
        Args.push_back(lowerSyntax(A));
      return std::make_shared<GenericType>(N->name(), std::move(Args), N->module());
    }
    return std::make_shared<NamedType>(N->name(), N->module());
  }
  case TypeRepr::Kind::Param:
    return std::make_shared<TurfGenericParamType>(static_cast<const ParamTypeRepr *>(R)->name());
  case TypeRepr::Kind::Pointer: {
    const auto *P = static_cast<const PointerTypeRepr *>(R);
    TurfTypePtr Pointee = lowerSyntax(P->pointee());
    switch (P->which()) {
    case PointerTypeRepr::Which::Raw:
      return std::make_shared<TurfPointerType>(std::move(Pointee));
    case PointerTypeRepr::Which::Reference:
      return std::make_shared<TurfReferenceType>(std::move(Pointee));
    case PointerTypeRepr::Which::NullableReference:
      return std::make_shared<TurfNullableReferenceType>(std::move(Pointee));
    }
    return nullptr;
  }
  case TypeRepr::Kind::Array: {
    const auto *A = static_cast<const ArrayTypeRepr *>(R);
    TurfTypePtr Elem = lowerSyntax(A->element());
    if (!A->sizeParam().empty())
      return std::make_shared<ArrayType>(std::move(Elem), A->sizeParam());
    return makeArrayType(std::move(Elem), A->size());
  }
  case TypeRepr::Kind::Function: {
    const auto *F = static_cast<const FunctionTypeRepr *>(R);
    std::vector<TurfTypePtr> Params;
    Params.reserve(F->params().size());
    for (const auto &P : F->params())
      Params.push_back(lowerSyntax(P));
    return std::make_shared<FuncType>(lowerSyntax(F->returnType()), std::move(Params));
  }
  case TypeRepr::Kind::ErrorUnion:
    return std::make_shared<TurfErrorUnionType>(
        lowerSyntax(static_cast<const ErrorUnionTypeRepr *>(R)->success()));
  }
  return nullptr;
}
