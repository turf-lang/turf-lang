/**
 * @file Types.cpp
 * @brief TurfLang frontend type system — Issue #3 implementation.
 *
 * @details
 * Implements the factory singletons and helper functions declared in Types.h.
 *
 * Key changes vs. the previous version
 * ─────────────────────────────────────
 *  - TurfInt(), TurfDouble(), TurfBool(), TurfString(), TurfVoid() now return
 *    instances of the dedicated subclasses (IntType, DoubleType, …) instead of
 *    generic NamedType instances.  This enables dynamic_cast and the typed
 *    predicates (isInt(), isDouble(), …) to work correctly throughout the
 *    compiler without any string comparisons.
 *
 * @author a2ys
 * @author AaravTandon24
 * @author Karan
 *
 * @copyright Copyright (c) 2026 TurfLang contributors. Licensed under the
 * Apache License.
 * @version 2.0.0
 * @date 2026-05-29
 */

#include "sema/Types.h"
#include "sema/TypeWalk.h" // SMP-002: shared containsOpenParam() walker

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <unordered_map>

// ─── Primitive singleton accessors ────────────────────────────────────────────
//
// Each function returns a stable shared_ptr whose lifetime is the process.
// Local-static initialisation is thread-safe in C++11+.
//
// IMPORTANT: The objects are now instances of the dedicated subclasses so that
//   dynamic_cast<const IntType*>(TurfInt().get()) != nullptr   // true
//   TurfInt()->isInt()                                         // true

TurfTypePtr TurfInt() {
  static TurfTypePtr T = std::make_shared<IntType>();
  return T;
}

TurfTypePtr TurfInt32() {
  static TurfTypePtr T = std::make_shared<Int32Type>();
  return T;
}

TurfTypePtr TurfDouble() {
  static TurfTypePtr T = std::make_shared<DoubleType>();
  return T;
}

TurfTypePtr TurfBool() {
  static TurfTypePtr T = std::make_shared<BoolType>();
  return T;
}

TurfTypePtr TurfChar() {
  static TurfTypePtr T = std::make_shared<CharType>();
  return T;
}

TurfTypePtr TurfString() {
  static TurfTypePtr T = std::make_shared<StringType>();
  return T;
}

TurfTypePtr TurfVoid() {
  static TurfTypePtr T = std::make_shared<VoidType>();
  return T;
}

TurfTypePtr TurfNull() {
  static TurfTypePtr T = std::make_shared<TurfNullType>();
  return T;
}

TurfTypePtr TurfPtr() {
  static TurfTypePtr T = std::make_shared<OpaquePointerType>();
  return T;
}

TurfTypePtr TurfAnyError() {
  static TurfTypePtr T = std::make_shared<AnyErrorType>();
  return T;
}

TurfTypePtr TurfGuess() {
  static TurfTypePtr T = std::make_shared<GuessType>();
  return T;
}

TurfTypePtr TurfUndecided() {
  static TurfTypePtr T = std::make_shared<UndecidedType>();
  return T;
}

// ─── Array helpers ────────────────────────────────────────────────────────────

bool isArrayType(const TurfType *T) {
  return dynamic_cast<const ArrayType *>(T) != nullptr;
}

const TurfType *getArrayElementType(const TurfType *T) {
  auto *A = dynamic_cast<const ArrayType *>(T);
  return A ? A->getElementType() : nullptr;
}

/**
 * @brief Constructs a frontend representation of an ArrayType.
 *
 * @param ElemType The type of the elements contained in the array.
 * @param Size     The fixed size of the array (-1 if unspecified/dynamic).
 * @return TurfTypePtr A shared pointer to the newly created ArrayType.
 */
TurfTypePtr settledType(TurfTypePtr T) {
  if (const auto *AT = dynamic_cast<const ArrayType *>(T.get()); AT && AT->isCopiedView())
    return makeArrayType(AT->getElementTypePtr(), ArrayType::kStoredView);
  return T;
}

TurfTypePtr makeArrayType(TurfTypePtr ElemType, int Size) {
  return TypeTable::array(std::move(ElemType), Size);
}

// ─── TypeTable (F-S3b) ───────────────────────────────────────────────────────

namespace {
// The structure of a type as a string: a kind tag, then each part -- a name
// length-prefixed, a number, or a part type's address (the one object for
// that part's structure, when it was built here).
class StructureKey {
  std::string S;

public:
  explicit StructureKey(char Kind) { S.push_back(Kind); }
  StructureKey &name(const std::string &N) {
    S += std::to_string(N.size());
    S.push_back(':');
    S += N;
    return *this;
  }
  StructureKey &number(long long V) {
    S += std::to_string(V);
    S.push_back(';');
    return *this;
  }
  StructureKey &part(const TurfTypePtr &T) {
    S += std::to_string(reinterpret_cast<std::uintptr_t>(T.get()));
    S.push_back(',');
    return *this;
  }
  std::string take() { return std::move(S); }
};

std::mutex &tableMutex() {
  static std::mutex M;
  return M;
}
std::unordered_map<std::string, std::weak_ptr<TurfType>> &table() {
  static auto *T = new std::unordered_map<std::string, std::weak_ptr<TurfType>>();
  return *T;
}

// The one type of this structure: the live one, else @p Build's. A part's
// address in the key stays that part's for as long as the entry is live,
// because the type holds its parts.
template <class T, class BuildFn>
std::shared_ptr<T> intern(StructureKey Key, BuildFn Build) {
  std::lock_guard<std::mutex> Lock(tableMutex());
  auto &Slot = table()[Key.take()];
  if (auto Live = Slot.lock())
    return std::static_pointer_cast<T>(Live);
  std::shared_ptr<T> Made = Build();
  Slot = Made;
  // Drop the entries of types nobody holds any more, now and then, so a
  // long-lived process (turf-lsp) does not keep a key for each one.
  static size_t NextSweep = 4096;
  if (table().size() >= NextSweep) {
    for (auto It = table().begin(); It != table().end();)
      It = It->second.expired() ? table().erase(It) : std::next(It);
    NextSweep = std::max<size_t>(4096, table().size() * 2);
  }
  return Made;
}
} // namespace

std::shared_ptr<NamedType> TypeTable::named(std::string Identity) {
  return intern<NamedType>(StructureKey('N').name(Identity), [&] {
    return std::make_shared<NamedType>(TypeTableKey(), std::move(Identity));
  });
}

std::shared_ptr<GenericType> TypeTable::generic(std::string Base, std::vector<TurfTypePtr> Args) {
  for (auto &A : Args)
    A = settledType(std::move(A));
  StructureKey Key('G');
  Key.name(Base).number(static_cast<long long>(Args.size()));
  for (const auto &A : Args)
    Key.part(A);
  return intern<GenericType>(std::move(Key), [&] {
    return std::make_shared<GenericType>(TypeTableKey(), std::move(Base), std::move(Args));
  });
}

TurfTypePtr TypeTable::array(TurfTypePtr Element, int Size) {
  Element = settledType(std::move(Element));
  return intern<ArrayType>(StructureKey('A').part(Element).number(Size), [&] {
    return std::make_shared<ArrayType>(TypeTableKey(), std::move(Element), Size);
  });
}

TurfTypePtr TypeTable::arrayOfSizeParam(TurfTypePtr Element, std::string SizeParam) {
  return intern<ArrayType>(StructureKey('S').part(Element).name(SizeParam), [&] {
    return std::make_shared<ArrayType>(TypeTableKey(), std::move(Element), std::move(SizeParam));
  });
}

TurfTypePtr TypeTable::pointer(TurfTypePtr Pointee) {
  Pointee = settledType(std::move(Pointee));
  return intern<TurfPointerType>(StructureKey('P').part(Pointee), [&] {
    return std::make_shared<TurfPointerType>(TypeTableKey(), std::move(Pointee));
  });
}

TurfTypePtr TypeTable::reference(TurfTypePtr Pointee) {
  Pointee = settledType(std::move(Pointee));
  return intern<TurfReferenceType>(StructureKey('R').part(Pointee), [&] {
    return std::make_shared<TurfReferenceType>(TypeTableKey(), std::move(Pointee));
  });
}

TurfTypePtr TypeTable::nullableReference(TurfTypePtr Pointee) {
  Pointee = settledType(std::move(Pointee));
  return intern<TurfNullableReferenceType>(StructureKey('Q').part(Pointee), [&] {
    return std::make_shared<TurfNullableReferenceType>(TypeTableKey(), std::move(Pointee));
  });
}

std::shared_ptr<FuncType> TypeTable::function(TurfTypePtr Return, std::vector<TurfTypePtr> Params) {
  Return = settledType(std::move(Return));
  for (auto &P : Params)
    P = settledType(std::move(P));
  StructureKey Key('F');
  Key.part(Return).number(static_cast<long long>(Params.size()));
  for (const auto &P : Params)
    Key.part(P);
  return intern<FuncType>(std::move(Key), [&] {
    return std::make_shared<FuncType>(TypeTableKey(), std::move(Return), std::move(Params));
  });
}

TurfTypePtr TypeTable::errorUnion(TurfTypePtr Success) {
  Success = settledType(std::move(Success));
  return intern<TurfErrorUnionType>(StructureKey('E').part(Success), [&] {
    return std::make_shared<TurfErrorUnionType>(TypeTableKey(), std::move(Success));
  });
}

TurfTypePtr TypeTable::param(std::string Name) {
  return intern<TurfGenericParamType>(StructureKey('T').name(Name), [&] {
    return std::make_shared<TurfGenericParamType>(TypeTableKey(), std::move(Name));
  });
}

TurfTypePtr TypeTable::sizeValue(int Value) {
  return intern<TurfSizeValueType>(StructureKey('V').number(Value), [&] {
    return std::make_shared<TurfSizeValueType>(TypeTableKey(), Value);
  });
}

std::shared_ptr<NamedType> makeResolvedNamedType(std::string Identity) {
  return TypeTable::named(std::move(Identity));
}

std::shared_ptr<GenericType> GenericType::withTypeArgs(std::vector<TurfTypePtr> NewArgs) const {
  return TypeTable::generic(BaseName, std::move(NewArgs));
}

// ─── Type coercion helper ───────────────────────────────────────────────────

/**
 * @brief OVH-008: pointee compatibility for the `&T`/`&?T` reference-
 *        widening rules below (2.5/2.6) -- exact structural match, OR the
 *        SAME candidate-matching generic-parameter leniency this file
 *        already grants a bare, unwrapped type pairing a few lines down
 *        (a lone `T`, or two `GenericType`s of the same base name with a
 *        per-argument generic-parameter skip -- see that block's own doc
 *        comment). Needed because Rule 2.5/2.6 compare POINTEES directly
 *        with `isEquivalent()`, which never runs any part of
 *        `typesCompatible()` itself, so a pointee shaped like
 *        `Node<T>`/`Node<int>` never got that leniency at all: `&Node<int>`
 *        (a call site's concrete argument) failed to match a declared
 *        `&?Node<T>` parameter, even though the exact same pairing,
 *        UNWRAPPED, already matches via the block below.
 *
 * Deliberately NOT a full recursive `typesCompatible()` call on the
 * pointees: that would also ride along on the numeric-widening rule
 * further down this function, silently permitting `&int` to widen into
 * `double*` -- a reference's POINTEE type is never itself widened, only
 * its pointer-kind/nullability is (see Rule 2.5's own doc comment for the
 * precedent this preserves). This helper only ever recurses through the
 * two shapes an open type parameter can actually appear in a pointee: bare
 * (`T` itself) or nested one level inside a matching `GenericType`
 * (`Node<T>`) -- recursively, so `Node<Pair<T, T>>` also works.
 */
static bool referencePointeeGenericMatch(const TurfType *A, const TurfType *B) {
  if (!A || !B)
    return false;
  if (A->isEquivalent(B))
    return true;
  if (TypeWalk::containsOpenParam(A, TypeWalk::ParamScope::Bare) ||
      TypeWalk::containsOpenParam(B, TypeWalk::ParamScope::Bare))
    return true;
  const auto *AGen = dynamic_cast<const GenericType *>(A);
  const auto *BGen = dynamic_cast<const GenericType *>(B);
  if (AGen && BGen && AGen->getBaseName() == BGen->getBaseName()) {
    const auto &AArgs = AGen->getTypeArgs();
    const auto &BArgs = BGen->getTypeArgs();
    if (AArgs.size() != BArgs.size())
      return false;
    for (size_t i = 0; i < AArgs.size(); ++i)
      if (!referencePointeeGenericMatch(AArgs[i].get(), BArgs[i].get()))
        return false;
    return true;
  }
  return false;
}

bool typesCompatible(const TurfType *From, const TurfType *To) {
  if (!From || !To)
    return false;
  // DX-8: a type an earlier error left undecided fits anything.
  if (From->isUndecided() || To->isUndecided())
    return true;

  // Rule 1 (§9.6, ARCHITECTURE_OVERHAUL.md): an unresolved generic type
  // parameter is compatible with anything.
  //
  // TYPE-002 (S14a): this is a CANDIDATE-MATCHING convenience for
  // type-checking a generic TEMPLATE's own, still-unsubstituted body --
  // NOT an erasure-model leniency (that framing stopped being accurate the
  // moment monomorphization landed, S12a-S14a). It stays correct, and
  // stays in the code UNCHANGED, at every later stage of this group,
  // because it is now structurally UNREACHABLE outside that one context:
  // a TurfGenericParamType never appears in any typesCompatible() call
  // once a declaration is either ordinarily concrete (never generic) or a
  // monomorphized clone (every TurfGenericParamType already substituted to
  // a concrete type before the clone is re-typechecked, Monomorphize.cpp)
  // -- INV-GEN-1 (INVARIANTS.md, `holds` as of S14a) is precisely the
  // invariant that guarantees this. Deleting this rule would break
  // ordinary template type-checking (a generic function/method/
  // constructor's own body, checked once, generically, as part of the
  // whole program's ordinary resolveAll()/checkAll() BEFORE the
  // monomorphizer ever clones it) -- it is not dead code, just narrower in
  // scope than its old name implied.
  //
  // Checked FIRST -- before both the array rule and the general exact-match
  // check below -- so an unresolved generic parameter keeps matching against
  // literally anything, exactly as it always has. This has to come before
  // the array rule specifically: a generic function like
  // `fn<T> firstElem(arr: T[]): T` has a parameter type of
  // ArrayType(TurfGenericParamType("T")), and the array rule below requires
  // BOTH sides to be arrays -- a bare, unwrapped `T` on either side needs to
  // be caught here first, or it would incorrectly fall into "one side is an
  // array, the other isn't -> false".
  if (TypeWalk::containsOpenParam(From, TypeWalk::ParamScope::Bare) ||
      TypeWalk::containsOpenParam(To, TypeWalk::ParamScope::Bare))
    return true;

  // Array compatibility -- handled separately from the generic "exact match"
  // check below, because ArrayType::getName() intentionally omits the
  // compile-time size ("int[]" for both int[5] and int[10]; the size isn't
  // meaningful in a human-readable type name). A bare getName() comparison
  // therefore cannot tell int[5] and int[10] apart and would call them "the
  // same type" -- which used to let a size-mismatched assignment like
  // `mut a: int[5] = ...; mut b: int[10] = ...; a = b;` compile with no
  // diagnostic at all. That is not just a missed type error: Codegen's
  // CastToType() has the identical getName()-equality fast path, so the
  // mismatch survived all the way to a raw LLVM `store` of an 80-byte array
  // value into a's 40-byte stack allocation -- a genuine stack buffer
  // overflow, reproduced and confirmed before this fix.
  //
  // Two arrays are compatible when their element types are equivalent AND
  // either their sizes match exactly OR the destination is "unsized"
  // (Size == -1, the `int[]` spelling used for array function parameters
  // that must accept an argument of any concrete length, e.g.
  // `fn sum(arr: int[]): int` called with an int[5] or int[10] argument --
  // a real, working feature that must keep working). Two concretely-sized
  // arrays of DIFFERENT sizes are correctly NOT compatible with each other.
  if (From->isArray() || To->isArray()) {
    if (!From->isArray() || !To->isArray())
      return false; // one side is an array, the other isn't
    const auto *FromArr = dynamic_cast<const ArrayType *>(From);
    const auto *ToArr = dynamic_cast<const ArrayType *>(To);
    // One direction only (issue #260): any array may become a `T[]` view,
    // but a `T[]` (whose length is only known at run time) never silently
    // becomes a `T[N]` -- `mut b: int[5] = someSlice;` or passing a slice to
    // an `int[5]` parameter used to be accepted here, and Codegen then
    // stored a slice (or, before slices, a pointer) into a 5-element array.
    // A generic declaration's `T[N]` (size parameter N) takes any fixed
    // size; the call binds N to it (TypeWalk::unify()).
    bool SizeOk = FromArr->getSize() == ToArr->getSize() ||
                  ToArr->getSize() == -1 ||
                  // A copy is on the GC heap, so a `Slice<T>` may keep it.
                  (ToArr->isStoredView() && FromArr->isStoredView()) ||
                  (ToArr->hasSymbolicSize() && FromArr->getSize() > 0);
    if (!SizeOk)
      return false;

    // Element-type check: same type-erasure leniency as the top-level check
    // above, one level deeper (an array of an unresolved generic parameter,
    // e.g. the T in `T[]`, must match an array of any concrete element
    // type). Anything else requires isEquivalent() -- NOT a recursive call
    // back into typesCompatible() -- which is the exact same strictness the
    // old getName()-based check already had for element types (differing
    // concrete element types, e.g. int[] vs double[], always produced
    // different getName() strings and were therefore already incompatible).
    // This fix only corrects the SIZE handling; it does not newly permit
    // numeric widening (int[5] -> double[5]) through arrays that wasn't
    // allowed before. isEquivalent()'s default implementation is itself
    // just a getName() comparison, so this stays transparently compatible
    // with the NamedType-placeholder-vs-resolved-TurfStructType leniency
    // struct element types already depend on elsewhere (see ParseFuncDef's
    // lazy `self` type).
    const TurfType *FromElem = FromArr->getElementType();
    const TurfType *ToElem = ToArr->getElementType();
    if (TypeWalk::containsOpenParam(FromElem, TypeWalk::ParamScope::Bare) ||
        TypeWalk::containsOpenParam(ToElem, TypeWalk::ParamScope::Bare))
      return true;
    return FromElem->isEquivalent(ToElem);
  }

  // Pointer-to-generic-parameter compatibility -- same Rule 1 candidate-
  // matching leniency (TYPE-002 S14a: NOT a type-erasure leniency, see that
  // rule's own updated comment above) as the bare-T and array-of-T rules
  // above: `T*` (a generic function's own
  // type parameter behind a pointer, e.g. `fn<T> identityPtr(x: T*): T*`)
  // must match a concrete pointer of ANY pointee type (int*, double*, a
  // struct pointer, ...), not just a pointer whose pointee's getName()
  // happens to equal "T". Checked narrowly -- only when BOTH sides are
  // genuinely TurfPointerType -- so it can't interfere with the
  // ptr/void*-coercion rules (Rule 2) or the null-compatibility rule (Rule 1)
  // below, which apply to a broader notion of "pointer-like" than this one
  // check cares about.
  if (const auto *FromPtr = dynamic_cast<const TurfPointerType *>(From)) {
    if (const auto *ToPtr = dynamic_cast<const TurfPointerType *>(To)) {
      if (TypeWalk::containsOpenParam(FromPtr->getPointee().get(), TypeWalk::ParamScope::Bare) ||
          TypeWalk::containsOpenParam(ToPtr->getPointee().get(), TypeWalk::ParamScope::Bare))
        return true;
    }
  }

  // Struct-literal / generic-struct compatibility: a plain struct-init like
  // `Box { val: null }` always produces the bare NamedType("Box") -- this
  // language has no syntax for `Box<int> { val: null }` (an explicit
  // type-argument list on a brace literal), so TypeChecker::visitStructInit()
  // can never produce a GenericType itself. Without this, `mut b: Box<int> =
  // Box { val: null };` was flatly rejected ("Cannot initialise 'Box<int>'
  // variable 'b' with value of type 'Box'"), making generic structs
  // impossible to construct under ANY existing syntax.
  //
  // TYPE-002 (S13a): this leniency's justification is NOT the type-erasure
  // model -- it was originally written that way, but that stopped being
  // accurate once S13a gave each concrete instantiation (`Box<int>`,
  // `Box<double>`, ...) its own real, independent TurfStructType/LLVM
  // layout (see Monomorphize.cpp's drainStructRequests()). The real reason
  // this rule is safe, unconditionally, at every stage of TYPE-002 including
  // after monomorphization fully lands (S14a-S14b), is U-5
  // (docs/development/changes/TYPE-002.md): a generic struct instantiation's
  // concrete type arguments are determined ENTIRELY by the DECLARED type at
  // the binding site (the variable/parameter/field/return-type annotation),
  // NEVER by the initializer expression -- which structurally CANNOT carry
  // them, since no brace-literal syntax exists to write them. This function
  // is a TypeChecker-only CANDIDATE-MATCHING rule (typesCompatible()'s own
  // Rule 1 framing, §9.6) that runs strictly BEFORE the monomorphizer picks
  // which concrete instantiation a use-site actually needs -- it never has
  // to choose BETWEEN layouts, so it remains correct regardless of how many
  // distinct layouts exist by the time Codegen runs.
  {
    const auto *FromGen = dynamic_cast<const GenericType *>(From);
    const auto *ToGen = dynamic_cast<const GenericType *>(To);
    if (FromGen && !ToGen && FromGen->getBaseName() == To->getName())
      return true;
    if (ToGen && !FromGen && ToGen->getBaseName() == From->getName())
      return true;

    // Two GenericTypes of the SAME base ("Map<string, V>" vs
    // "Map<string, string>", say) -- per-type-argument compatibility,
    // recursing one level so a bare unresolved generic parameter in ONE
    // argument slot (e.g. a function generic only over V, taking a
    // `Map<string, V>` parameter) still matches a fully concrete argument
    // (`Map<string, string>`). Same type-erasure leniency as the "T[]" /
    // "T*" rules above, just one level deeper for a GenericType's own
    // argument list -- that recursion was already relied on by
    // collectGenericSubstitution() (TypeCheckerCall.cpp) to fill in the
    // substitution map itself, but nothing upstream of it recursed the
    // same way for the plain "is this candidate even a match" check,
    // so a call site like this was rejected before substitution ever
    // ran ("No matching overload" against the ONE candidate whose
    // signature is, in fact, the correct match). Each argument pair uses
    // isEquivalent(), not a recursive typesCompatible() call -- deliberately
    // stricter than full compatibility (no numeric widening between type
    // ARGUMENTS; `Map<int, int>` must not satisfy a `Map<double, double>`
    // parameter just because int widens to double for ordinary values).
    if (FromGen && ToGen && FromGen->getBaseName() == ToGen->getBaseName()) {
      const auto &FA = FromGen->getTypeArgs();
      const auto &TA = ToGen->getTypeArgs();
      if (FA.size() == TA.size()) {
        bool AllArgsCompatible = true;
        for (size_t i = 0; i < FA.size(); ++i) {
          if (TypeWalk::containsOpenParam(FA[i].get(), TypeWalk::ParamScope::Bare) ||
              TypeWalk::containsOpenParam(TA[i].get(), TypeWalk::ParamScope::Bare))
            continue;
          if (!FA[i]->isEquivalent(TA[i].get())) {
            AllArgsCompatible = false;
            break;
          }
        }
        if (AllArgsCompatible)
          return true;
      }
    }
  }

  // FuncType candidate-matching leniency (STD-003) -- same shape as the
  // pointer/array/GenericType rules above, for a callback parameter like
  // `cmp: fn(T, T): int`. Before this, a candidate's `FuncType` parameter
  // was only ever compared via the plain getName() exact-match check below,
  // which correctly matches two fully CONCRETE function types (how
  // first-class function values already worked, tests/24_first_class_functions/)
  // but can never match a still-generic `fn(T, T): int` against a caller's
  // concrete `fn(int, int): int` argument, since their getName() strings
  // differ and nothing recurses INTO the parameter/return list to apply the
  // same generic-param leniency Rule 1 already grants a bare `T`. Checked
  // before the exact-match fallback, mirroring where every other structural
  // leniency rule above sits. Same arity required; each parameter position
  // and the return type recurse through typesCompatible() itself (not
  // isEquivalent()), so a generic parameter anywhere inside the signature
  // matches like Rule 1 already does for a bare `T`, and ordinary numeric
  // widening still applies to any already-concrete position exactly like it
  // would for a plain argument.
  if (const auto *FromFT = dynamic_cast<const FuncType *>(From)) {
    if (const auto *ToFT = dynamic_cast<const FuncType *>(To)) {
      const auto &FP = FromFT->getParamTypes();
      const auto &TP = ToFT->getParamTypes();
      if (FP.size() == TP.size()) {
        bool AllParamsOk = true;
        for (size_t i = 0; i < FP.size(); ++i) {
          if (!typesCompatible(FP[i].get(), TP[i].get())) {
            AllParamsOk = false;
            break;
          }
        }
        if (AllParamsOk &&
            typesCompatible(FromFT->getReturnType().get(),
                            ToFT->getReturnType().get()))
          return true;
      }
    }
  }

  // Exact match
  if (From->getName() == To->getName())
    return true;

  // Rule 1: null is only compatible with pointer-like types (ptr,
  // void*, T*, &?T). It must NEVER be compatible with plain numerics, bool,
  // or string. A `&T` safe reference (issue #238) is deliberately EXCLUDED
  // here even though isPointer() is true for it (inherited from
  // TurfPointerType) -- `&T`'s whole point is a compiler-guaranteed
  // non-null contract, so `null` must never be assignable to it. `&?T`
  // (LANG-002) is the opposite case -- nullability IS its whole point --
  // and needs no separate clause here: it's `isPointer() && !isReference()`
  // (isReference() stays false for it, see TurfNullableReferenceType's own
  // doc comment), so this existing check already accepts it unchanged.
  auto isPointerLikeStrict = [](const TurfType *T) {
    return (T->isPointer() && !T->isReference()) ||
           T->isNamed("ptr") || T->isNamed("void*");
  };
  if (From->isNull())
    return isPointerLikeStrict(To);
  if (To->isNull())
    return isPointerLikeStrict(From);

  // Rule 2: ptr / void* mutually coercible with typed pointers (T*) only.
  // Deliberately NOT extended to `string` — string and T* remain distinct.
  // The raw-ptr/void* -> To direction excludes `&T` targets (`!To->isReference()`)
  // for the same non-null-contract reason as Rule 1 -- a raw/opaque pointer
  // might be null, so it must go through an explicit `to`-cast inside
  // `unsafe { }` to become a `&T`, never an implicit coercion. The reverse
  // direction (`&T` decaying into `ptr`/`void*`) is unaffected: it's
  // always sound, since a non-null reference is always a valid raw pointer.
  auto isOpaquePtr = [](const TurfType *T) {
    return T->isNamed("ptr") || T->isNamed("void*");
  };
  if (isOpaquePtr(From) && To->isPointer() && !To->isReference())
    return true;
  if (isOpaquePtr(To) && From->isPointer())
    return true;

  // Rule 2.5 (issue #238): a safe reference (&T) always widens implicitly
  // into a concrete raw pointer of an equivalent pointee type -- this
  // direction is unconditionally sound (a non-null &T is always a valid
  // T*), so no `unsafe` gate applies to the widening itself (only to the
  // raw pointer TYPE's use at the target location, which the TypeChecker
  // gates separately). The reverse (raw T*/ptr -> &T) is deliberately NOT
  // handled here -- with no matching rule anywhere above, it correctly
  // falls through to `false` below, forcing an explicit `to`-cast inside
  // `unsafe { }`. Pointee comparison uses referencePointeeGenericMatch()
  // (isEquivalent() plus the SAME narrow generic-parameter leniency this
  // file's own candidate-matching rules already grant elsewhere, OVH-008)
  // -- not a full recursive typesCompatible() call, so this still doesn't
  // accidentally also permit unsound pointee widening (e.g. &int ->
  // double* through int->double's numeric-widening rule below).
  if (const auto *FromRef = dynamic_cast<const TurfReferenceType *>(From)) {
    if (!To->isReference()) {
      if (const auto *ToPtr = dynamic_cast<const TurfPointerType *>(To)) {
        if (referencePointeeGenericMatch(FromRef->getPointee().get(),
                                         ToPtr->getPointee().get()))
          return true;
      }
    }
  }

  // Rule 2.6 (LANG-002): a NULLABLE safe reference (&?T) also widens
  // implicitly into a concrete raw pointer of an equivalent pointee type --
  // this is Rule 2.5's identical reasoning (the LLVM value never changes,
  // widening to raw is always sound) applied to the OTHER safe-reference
  // kind. Needs its OWN rule rather than falling under Rule 2.5 above
  // because TurfNullableReferenceType is a SIBLING of TurfReferenceType, not
  // a subclass of it (see that class's own doc comment, Types.h) --
  // `dynamic_cast<const TurfReferenceType *>` does NOT match a `&?T` value.
  // `&T -> &?T` (the OTHER new direction LANG-002 introduces) needs no rule
  // here at all: `&?T` is itself `!isReference()`, so it already satisfies
  // Rule 2.5's existing `!To->isReference()` guard as a target, and
  // `dynamic_cast<TurfPointerType*>(To)` already matches it (TurfPointerType
  // is `&?T`'s own base) -- Rule 2.5 widens `&T -> &?T` correctly, unchanged.
  if (const auto *FromNRef = dynamic_cast<const TurfNullableReferenceType *>(From)) {
    if (!To->isReference() && !To->isNullableReference()) {
      if (const auto *ToPtr = dynamic_cast<const TurfPointerType *>(To)) {
        if (referencePointeeGenericMatch(FromNRef->getPointee().get(),
                                         ToPtr->getPointee().get()))
          return true;
      }
    }
  }

  // void and string are never compatible with anything else past this point
  if (From->isVoid() || To->isVoid())
    return false;
  if (From->isString() || To->isString())
    return false;

  // Enums are strictly typed and do not coerce implicitly to ints or other enums
  if (From->isEnum() || To->isEnum())
    return false;

  // Rule 4: bool is strictly isolated — never coerces to/from numerics.
  if (From->isBool() || To->isBool())
    return false;

  // Rule 3: numeric widening/narrowing.
  // int -> double (widening): allowed.
  // double -> int (narrowing): rejected, requires explicit cast.
  // int32 -> int / int32 -> double (widening, no precision loss): allowed --
  // int32 exists purely as an honest extern-fn ABI declaration type (see
  // Int32Type's doc comment in Types.h), so it should widen into normal
  // `int` usage exactly as freely as `int` widens into `double`.
  // int -> int32 (narrowing): rejected, requires explicit cast, same
  // reasoning as double -> int.
  if (From->isNumeric() && To->isNumeric()) {
    if (From->isInt() && To->isDouble())
      return true;
    if (From->isDouble() && To->isInt())
      return false;
    if (From->isInt32() && (To->isInt() || To->isDouble()))
      return true;
    if (To->isInt32() && !From->isInt32())
      return false;
    // Same-kind numerics not already caught by the exact-name check above
    // (shouldn't normally be reached, but keep as a safe explicit case).
    return false;
  }

  // Anything else (e.g. struct-to-struct name mismatch, pointer-to-struct,
  // etc.) is not implicitly compatible.
  return false;
}

// ─── TurfEnumType ────────────────────────────────────────────────────────────

TurfEnumType::TurfEnumType(std::string Name,
                           std::vector<std::string> Variants,
                           std::shared_ptr<TurfType> UnderlyingType)
    : Name_(std::move(Name)), Variants_(std::move(Variants)),
      UnderlyingType_(UnderlyingType ? std::move(UnderlyingType) : TurfInt()) {
    for (size_t i = 0; i < Variants_.size(); ++i) {
        VariantValues_[Variants_[i]] = static_cast<int>(i);
    }
}

int TurfEnumType::getVariantValue(const std::string& V) const {
    auto it = VariantValues_.find(V);
    if (it != VariantValues_.end()) {
        return it->second;
    }
    return -1;
}

bool TurfEnumType::hasVariant(const std::string& V) const {
    return VariantValues_.find(V) != VariantValues_.end();
}

// ─── TurfMachineType ─────────────────────────────────────────────────────────

TurfMachineType::TurfMachineType(std::string Name,
                                 std::vector<std::string> States,
                                 std::map<std::string, std::set<std::string>> Edges)
    : TurfEnumType(std::move(Name), std::move(States), nullptr),
      Edges_(std::move(Edges)) {}

bool TurfMachineType::hasEdge(const std::string &From, const std::string &To) const {
    auto It = Edges_.find(From);
    if (It == Edges_.end())
        return false;
    return It->second.count(To) > 0;
}
