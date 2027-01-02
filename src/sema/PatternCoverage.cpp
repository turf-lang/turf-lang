/**
 * @file PatternCoverage.cpp
 * @brief The search behind PatternCoverage.h: a value one pattern matches and
 *        a list of others does not.
 *
 * @details The usual matrix algorithm. A row is a list of patterns, one per
 *          column, and starts as one header in one column. A step looks at the
 *          first column: it picks a shape a value there can have (a variant, a
 *          `bool` value, an interval no range splits), keeps the rows that
 *          accept that shape, and replaces the column by the shape's fields.
 *          With no columns left, a value escaped when no row is left either.
 */

#include "sema/PatternCoverage.h"

#include "frontend/AST.h"
#include "resolve/SymbolTable.h"
#include "sema/Decisions.h"

#include <algorithm>

namespace {

struct Shape {
  std::string Name;
  std::vector<std::string> Fields;
};

// The values an integer or `char` pattern's type has.
struct Domain {
  int64_t Low, High;
  bool Char;
};

} // namespace

// The shapes a value of one type can have. Open: they cannot be listed (a
// `string`, an error of any type), so a value of no listed shape always exists.
struct PatternCoverage::ShapeSet {
  bool Open = false;
  bool Struct = false; // written `Name { field: p, .. }`, not `Name(p, ..)`
  std::vector<Shape> Shapes;
};

struct PatternCoverage::Pat {
  enum Kind { Any, Shaped, Interval, Text, Or, Nothing } K = Any;
  // Shaped
  std::shared_ptr<const ShapeSet> Set;
  std::string Name;
  std::vector<std::shared_ptr<Pat>> Subs;
  // Interval, both ends included
  int64_t Low = 0, High = 0;
  Domain Of{0, 0, false};
  // Text: the string literal, in Name
  // Or
  std::vector<std::shared_ptr<Pat>> Alternatives;
};

namespace {

using Pat = PatternCoverage::Pat;
using ShapeSet = PatternCoverage::ShapeSet;
using PatPtr = std::shared_ptr<Pat>;
using Row = std::vector<PatPtr>;
using Witness = std::vector<std::string>;

PatPtr make(Pat::Kind K) {
  auto P = std::make_shared<Pat>();
  P->K = K;
  return P;
}
const PatPtr &any() {
  static const PatPtr P = make(Pat::Any);
  return P;
}

std::shared_ptr<const ShapeSet> boolShapes() {
  static const auto Set = std::make_shared<const ShapeSet>(
      ShapeSet{false, false, {{"true", {}}, {"false", {}}}});
  return Set;
}

template <typename Infos>
std::shared_ptr<const ShapeSet> variantShapes(const std::string &Type, const Infos &Variants) {
  auto Set = std::make_shared<ShapeSet>();
  for (const auto &V : Variants) {
    Shape S{Type + "::" + V.Name, {}};
    for (const auto &F : V.Fields)
      S.Fields.push_back(F.Name);
    Set->Shapes.push_back(std::move(S));
  }
  return Set;
}

// The variants an error set lists, of every type in it, or null for no set.
std::shared_ptr<const ShapeSet> shapesOf(const ErrorSetPtr &Listed) {
  if (!Listed || !Symbols())
    return nullptr;
  auto Set = std::make_shared<ShapeSet>();
  for (const auto &Item : Listed->Items) {
    const TurfTypePtr T = Symbols()->LookupType(Item.Type);
    const auto *E = dynamic_cast<const TurfVariantType *>(T.get());
    if (!E)
      return nullptr; // not known, so nothing is called covered
    const auto Variants = variantShapes(Listed->shown({Item.Type, ""}), E->getVariantInfos());
    for (const Shape &S : Variants->Shapes)
      if (Item.Variant.empty() || S.Name == Listed->shown(Item))
        Set->Shapes.push_back(S);
  }
  if (Set->Shapes.empty())
    return nullptr;
  return Set;
}

// The type's own shapes, or null when it has none to list.
std::shared_ptr<const ShapeSet> shapesOf(const TurfType *T) {
  if (!T)
    return nullptr;
  if (T->isNamed("bool"))
    return boolShapes();
  if (const auto *E = dynamic_cast<const TurfEnumType *>(T)) {
    auto Set = std::make_shared<ShapeSet>();
    for (const auto &V : E->getVariants())
      Set->Shapes.push_back({E->getName() + "::" + V, {}});
    return Set;
  }
  if (const auto *E = dynamic_cast<const TurfVariantType *>(T))
    return variantShapes(TypeIdentity::bareName(E->getName()), E->getVariantInfos());
  return nullptr;
}

std::optional<Domain> domainOf(const TurfType *T) {
  if (T && T->isNamed("char"))
    return Domain{0, 255, true};
  if (T && T->isNamed("int32"))
    return Domain{INT32_MIN, INT32_MAX, false};
  if (T && T->isNamed("int"))
    return Domain{INT64_MIN, INT64_MAX, false};
  return std::nullopt;
}

TurfTypePtr registered(const TurfTypePtr &T) {
  if (const auto *NT = dynamic_cast<const NamedType *>(T.get()))
    if (Symbols())
      if (auto R = Symbols()->LookupType(NT->getName()))
        return R;
  return T;
}

PatPtr shaped(std::shared_ptr<const ShapeSet> Set, const std::string &Name,
              std::vector<PatPtr> Subs = {}) {
  auto P = make(Pat::Shaped);
  P->Set = std::move(Set);
  P->Name = Name;
  P->Subs = std::move(Subs);
  return P;
}

PatPtr interval(int64_t Low, int64_t High, const Domain &D) {
  if (Low > High || Low > D.High || High < D.Low)
    return make(Pat::Nothing);
  auto P = make(Pat::Interval);
  P->Low = std::max(Low, D.Low);
  P->High = std::min(High, D.High);
  P->Of = D;
  return P;
}

// Listed: for an error of any type, the variants that can arrive (or null).
PatPtr read(const ExprAST *E, const TurfTypePtr &Written,
            const std::shared_ptr<const ShapeSet> &Listed = nullptr);

// The sub-patterns of a variant, as many as it has fields.
std::vector<PatPtr> variantSubs(const ErrorVariantPatternExprAST &EV, size_t Fields) {
  std::vector<PatPtr> Subs(Fields, any());
  const auto &Types = sem::fieldTypes(EV);
  for (size_t I = 0; I < EV.getSubs().size() && I < Fields; ++I)
    Subs[I] = read(EV.getSubs()[I].get(), I < Types.size() ? Types[I] : nullptr);
  return Subs;
}

PatPtr read(const ExprAST *E, const TurfTypePtr &Written,
            const std::shared_ptr<const ShapeSet> &Listed) {
  const TurfTypePtr T = registered(Written);
  if (dynamic_cast<const WildcardPatternExprAST *>(E) ||
      dynamic_cast<const BindingPatternExprAST *>(E))
    return any();
  if (const auto *O = dynamic_cast<const OrPatternExprAST *>(E)) {
    auto P = make(Pat::Or);
    for (const auto &A : O->getAlternatives())
      P->Alternatives.push_back(read(A.get(), T, Listed));
    return P;
  }
  if (const auto *R = dynamic_cast<const RangePatternExprAST *>(E)) {
    const auto D = domainOf(T.get());
    const auto Low = PatternCoverage::literalValue(R->getLow());
    const auto High = PatternCoverage::literalValue(R->getHigh());
    if (!D || (R->getLow() && !Low) || (R->getHigh() && (!High || *High == INT64_MIN)))
      return make(Pat::Nothing);
    return interval(Low.value_or(D->Low), High ? *High - 1 : D->High, *D);
  }
  if (const auto V = PatternCoverage::literalValue(E))
    if (const auto D = domainOf(T.get()))
      return interval(*V, *V, *D);
  if (const auto *B = dynamic_cast<const BoolExprAST *>(E))
    return shaped(boolShapes(), B->getVal() ? "true" : "false");
  if (const auto *S = dynamic_cast<const StringExprAST *>(E)) {
    auto P = make(Pat::Text);
    P->Name = S->getValue();
    return P;
  }
  if (const auto *S = dynamic_cast<const ScopeAccessExprAST *>(E)) {
    const auto Set = shapesOf(T.get());
    if (Set && sem::resolvedKind(*S) == ScopeAccessKind::EnumVariant)
      return shaped(Set, T->getName() + "::" + S->getVariant());
    return make(Pat::Nothing);
  }
  if (const auto *EV = dynamic_cast<const ErrorVariantPatternExprAST *>(E)) {
    const auto *Head = dynamic_cast<const ScopeAccessExprAST *>(EV->getHead());
    TurfTypePtr Of = Head && Symbols() ? Symbols()->LookupType(sem::leftName(*Head)) : nullptr;
    auto Set = T && T->isAnyError() && Listed ? Listed : shapesOf(Of.get());
    if (!Set || !Of)
      return make(Pat::Nothing);
    // The whole name first: a set that lists two types of one name has it.
    std::string Name = Of->getName() + "::" + Head->getRightName();
    const auto Named = [&](const Shape &S) { return S.Name == Name; };
    auto It = std::find_if(Set->Shapes.begin(), Set->Shapes.end(), Named);
    if (It == Set->Shapes.end()) {
      Name = TypeIdentity::bareName(Of->getName()) + "::" + Head->getRightName();
      It = std::find_if(Set->Shapes.begin(), Set->Shapes.end(), Named);
    }
    if (It == Set->Shapes.end())
      return make(Pat::Nothing);
    const size_t Fields = It->Fields.size();
    if (T && T->isAnyError() && !Listed) {
      // Any error type's variants can arrive here, so no list is complete.
      auto Open = std::make_shared<ShapeSet>(*Set);
      Open->Open = true;
      Set = Open;
    }
    return shaped(Set, Name, variantSubs(*EV, Fields));
  }
  if (const auto *S = dynamic_cast<const StructPatternExprAST *>(E)) {
    TurfTypePtr Of = sem::patternType(*S);
    if (Of && Symbols())
      if (auto R = Symbols()->LookupType(Of->getName()))
        Of = R;
    const auto *ST = dynamic_cast<const TurfStructType *>(Of.get());
    if (!ST)
      return make(Pat::Nothing);
    auto Set = std::make_shared<ShapeSet>();
    Set->Struct = true;
    Set->Shapes.push_back({TypeIdentity::bareName(ST->getName()), {}});
    std::vector<PatPtr> Subs;
    const auto &Types = sem::fieldTypes(*S);
    for (const auto &Field : ST->getFields()) {
      Set->Shapes[0].Fields.push_back(Field.Name);
      PatPtr Sub = any();
      for (size_t I = 0; I < S->getFields().size(); ++I)
        if (S->getFields()[I].Name == Field.Name)
          Sub = read(S->getFields()[I].Sub.get(), I < Types.size() ? Types[I] : nullptr);
      Subs.push_back(Sub);
    }
    return shaped(Set, Set->Shapes[0].Name, std::move(Subs));
  }
  return make(Pat::Nothing);
}

std::string spellValue(int64_t V, const Domain &D) {
  if (!D.Char)
    return std::to_string(V);
  if (V == '\n') return "'\\n'";
  if (V == '\t') return "'\\t'";
  if (V == '\r') return "'\\r'";
  if (V == 0) return "'\\0'";
  if (V == '\'' || V == '\\') return std::string("'\\") + char(V) + "'";
  if (V >= 32 && V < 127) return std::string("'") + char(V) + "'";
  return "";
}
std::string spellInterval(int64_t Low, int64_t High, const Domain &D) {
  if (Low == D.Low && High == D.High)
    return "_";
  if (Low == High && !spellValue(Low, D).empty())
    return spellValue(Low, D);
  const std::string From = Low == D.Low ? "" : spellValue(Low, D);
  const std::string To = High == D.High ? "" : spellValue(High + 1, D);
  if (From.empty() && To.empty())
    return "_"; // a `char` with no spelling of its own
  return From + ".." + To;
}
std::string spellShape(const ShapeSet &Set, const Shape &S, const Witness &W) {
  if (Set.Struct) {
    std::string Out;
    for (size_t I = 0; I < S.Fields.size(); ++I)
      if (W[I] != "_")
        Out += (Out.empty() ? "" : ", ") + S.Fields[I] + ": " + W[I];
    if (Out.empty())
      return "_";
    return S.Name + " { " + Out + ", .. }";
  }
  if (S.Fields.empty())
    return S.Name;
  std::string Out = S.Name + "(";
  for (size_t I = 0; I < S.Fields.size(); ++I)
    Out += (I ? ", " : "") + W[I];
  return Out + ")";
}

class Search {
  // A budget: the search is exponential in the worst case, and a `compare`
  // that needs more than this is told it is not covered.
  int Steps = 200000;

  static void expand(const Row &R, std::vector<Row> &Out) {
    if (R[0]->K == Pat::Nothing)
      return;
    if (R[0]->K != Pat::Or) {
      Out.push_back(R);
      return;
    }
    for (const auto &A : R[0]->Alternatives) {
      Row Each = R;
      Each[0] = A;
      expand(Each, Out);
    }
  }
  static Row rest(const Row &R) { return Row(R.begin() + 1, R.end()); }
  static Row opened(const Row &R, size_t Fields) {
    Row Out = R[0]->K == Pat::Shaped ? R[0]->Subs : std::vector<PatPtr>(Fields, any());
    Out.insert(Out.end(), R.begin() + 1, R.end());
    return Out;
  }

public:
  // Every way, up to Limit, a value Q matches is matched by none of Written.
  // Only the first column lists more than one: the others are an example.
  std::vector<Witness> find(const std::vector<Row> &Written, const Row &Q, size_t Limit) {
    if (--Steps < 0)
      return {Witness(Q.size(), "_")};
    if (Q.empty())
      return Written.empty() ? std::vector<Witness>{Witness{}} : std::vector<Witness>{};

    std::vector<Row> Rows, Asked;
    for (const Row &R : Written)
      expand(R, Rows);
    expand(Q, Asked);
    std::vector<Witness> Found;
    for (const Row &A : Asked) {
      if (Found.size() >= Limit)
        break;
      findOne(Rows, A, Limit, Found);
    }
    return Found;
  }

private:
  void findOne(const std::vector<Row> &Rows, const Row &Q, size_t Limit,
               std::vector<Witness> &Found) {
    // What the column holds is read off the first pattern that says.
    const Pat *Tells = Q[0]->K != Pat::Any ? Q[0].get() : nullptr;
    for (const Row &R : Rows)
      if (!Tells && R[0]->K != Pat::Any)
        Tells = R[0].get();

    if (Tells && Tells->K == Pat::Shaped) {
      for (const Shape &S : Tells->Set->Shapes) {
        if (Q[0]->K == Pat::Shaped && Q[0]->Name != S.Name)
          continue;
        if (Found.size() >= Limit)
          return;
        if (Tells->Set->Open && Q[0]->K == Pat::Any)
          break; // some other shape is always left, below
        std::vector<Row> Kept;
        for (const Row &R : Rows)
          if (R[0]->K == Pat::Any || R[0]->Name == S.Name)
            Kept.push_back(opened(R, S.Fields.size()));
        for (Witness &W : find(Kept, opened(Q, S.Fields.size()), 1)) {
          Witness Out{spellShape(*Tells->Set, S, W)};
          Out.insert(Out.end(), W.begin() + S.Fields.size(), W.end());
          Found.push_back(std::move(Out));
        }
      }
      if (!(Tells->Set->Open && Q[0]->K == Pat::Any))
        return;
    } else if (Tells && Tells->K == Pat::Interval) {
      const Domain D = Tells->Of;
      const int64_t From = Q[0]->K == Pat::Interval ? Q[0]->Low : D.Low;
      const int64_t To = Q[0]->K == Pat::Interval ? Q[0]->High : D.High;
      // Where some range begins, or the value after one ends.
      std::vector<int64_t> Starts{From};
      for (const Row &R : Rows)
        if (R[0]->K == Pat::Interval) {
          if (R[0]->Low > From && R[0]->Low <= To)
            Starts.push_back(R[0]->Low);
          if (R[0]->High >= From && R[0]->High < To)
            Starts.push_back(R[0]->High + 1);
        }
      std::sort(Starts.begin(), Starts.end());
      Starts.erase(std::unique(Starts.begin(), Starts.end()), Starts.end());
      // Neighbouring pieces left out for the same reason are one gap.
      std::optional<int64_t> GapLow;
      int64_t GapHigh = 0;
      Witness GapRest;
      auto Close = [&] {
        if (!GapLow)
          return;
        Witness Out{spellInterval(*GapLow, GapHigh, D)};
        Out.insert(Out.end(), GapRest.begin(), GapRest.end());
        Found.push_back(std::move(Out));
        GapLow.reset();
      };
      for (size_t I = 0; I < Starts.size() && Found.size() < Limit; ++I) {
        const int64_t Low = Starts[I];
        const int64_t High = I + 1 < Starts.size() ? Starts[I + 1] - 1 : To;
        std::vector<Row> Kept;
        for (const Row &R : Rows)
          if (R[0]->K == Pat::Any || (R[0]->Low <= Low && High <= R[0]->High))
            Kept.push_back(rest(R));
        const auto W = find(Kept, rest(Q), 1);
        if (W.empty()) {
          Close();
          continue;
        }
        if (GapLow && GapRest != W[0])
          Close();
        if (!GapLow) {
          GapLow = Low;
          GapRest = W[0];
        }
        GapHigh = High;
      }
      if (Found.size() < Limit)
        Close();
      return;
    }

    // Text, an open set, or a column no pattern looks at: a value none of the
    // listed ones is, unless Q names one.
    std::vector<Row> Kept;
    for (const Row &R : Rows)
      if (R[0]->K == Pat::Any ||
          (Q[0]->K == Pat::Text && R[0]->K == Pat::Text && R[0]->Name == Q[0]->Name))
        Kept.push_back(rest(R));
    for (Witness &W : find(Kept, rest(Q), 1)) {
      W.insert(W.begin(), "_");
      Found.push_back(std::move(W));
    }
  }
};

} // namespace

PatternCoverage::PatternCoverage(TurfTypePtr Subject, const ErrorSetPtr &Listed)
    : Subject_(std::move(Subject)), Listed_(shapesOf(Listed)) {}
PatternCoverage::~PatternCoverage() = default;

void PatternCoverage::add(const ExprAST *Pattern) { Rows_.push_back(read(Pattern, Subject_, Listed_)); }

bool PatternCoverage::covers(const ExprAST *Pattern) const {
  const PatPtr P = read(Pattern, Subject_, Listed_);
  if (P->K == Pat::Nothing)
    return false;
  std::vector<Row> Rows;
  for (const auto &R : Rows_)
    Rows.push_back({R});
  return Search().find(Rows, {P}, 1).empty();
}

std::vector<std::string> PatternCoverage::missing() const {
  std::vector<Row> Rows;
  for (const auto &R : Rows_)
    Rows.push_back({R});
  // A type whose values can be listed is listed even when no header names one.
  PatPtr All = any();
  if (const auto Set = Listed_ ? Listed_ : shapesOf(Subject_.get())) {
    All = make(Pat::Or);
    for (const Shape &S : Set->Shapes)
      All->Alternatives.push_back(
          shaped(Set, S.Name, std::vector<PatPtr>(S.Fields.size(), any())));
  }
  std::vector<std::string> Out;
  for (const Witness &W : Search().find(Rows, {All}, 64))
    Out.push_back(W[0]);
  return Out;
}

std::optional<int64_t> PatternCoverage::literalValue(const ExprAST *E) {
  bool Negative = false;
  while (const auto *U = dynamic_cast<const UnaryExprAST *>(E)) {
    if (U->getOpcode() != '-')
      return std::nullopt;
    Negative = !Negative;
    E = U->getOperand();
  }
  if (const auto *C = dynamic_cast<const CharExprAST *>(E))
    return Negative ? std::nullopt
                    : std::optional<int64_t>(static_cast<unsigned char>(C->getVal()));
  const auto *N = dynamic_cast<const NumberExprAST *>(E);
  if (!N || !N->isInteger())
    return std::nullopt;
  llvm::APSInt V = N->getIntValExact().extend(N->getIntValExact().getBitWidth() + 1);
  V.setIsSigned(true);
  if (Negative)
    V = -V;
  if (!V.isSignedIntN(64))
    return std::nullopt;
  return V.getSExtValue();
}
