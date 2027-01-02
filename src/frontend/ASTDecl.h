#ifndef AST_DECL_H
#define AST_DECL_H

#include <cstdint>
#include <optional>
#include "frontend/AST.h"
#include "frontend/Annotation.h"

// Which of the four `import` forms this statement used. Bare is the
// original, only-ever-supported form (`import io;`) -- qualified-access
// only, nothing pasted flat. The other three are on-demand: they each pull
// SPECIFIC symbols into the importing file's own flat (unqualified)
// namespace, instead of the old blanket "importing a module makes
// everything in it bare-visible" behavior.
enum class ImportMode {
  Bare,       // import io;
  Symbol,     // import io::printline;
  SymbolList, // import io::[print, input, printline];
  Wildcard,   // import io::[*];
};

// One requested name in a Symbol/SymbolList/Wildcard import. Carries its
// own SourceLocation (not just the enclosing import statement's) so
// collision diagnostics can point at exactly which name in a list caused
// the problem, and so a future LSP can offer go-to-definition on the
// individual symbol name, not just the import line as a whole.
struct ImportedSymbolRef {
  std::string Name;
  SourceLocation Loc;
};

class ModuleImportExprAST : public ExprAST {
  SourceLocation Loc;         ///< location of the `import` statement itself
  std::string ModuleName;
  // Location of the module NAME token specifically (distinct from Loc, the
  // `import` keyword's own position) -- see issue #230. Defaults equal to
  // Loc for prelude imports (ParsePreludeImports()), which are synthesized
  // with no real second source position to point at.
  SourceLocation NameLoc;
  std::string ResolvedPath;   ///< canonical path the module was actually loaded
                              ///< from (one of ParseImport()'s 3 search
                              ///< candidates) -- the identity key circular-
                              ///< import detection and per-file import
                              ///< scoping both key off of, so neither has to
                              ///< re-derive "what file is this" separately.
  std::unique_ptr<ExprAST> Body;
  ImportMode Mode = ImportMode::Bare;
  std::vector<ImportedSymbolRef> RequestedSymbols; // empty for Bare/Wildcard

public:
  ModuleImportExprAST(SourceLocation Loc, std::string ModuleName,
                      SourceLocation NameLoc, std::string ResolvedPath,
                      std::unique_ptr<ExprAST> Body,
                      ImportMode Mode = ImportMode::Bare,
                      std::vector<ImportedSymbolRef> RequestedSymbols = {})
      : Loc(Loc), ModuleName(std::move(ModuleName)), NameLoc(NameLoc),
        ResolvedPath(std::move(ResolvedPath)), Body(std::move(Body)),
        Mode(Mode), RequestedSymbols(std::move(RequestedSymbols)) {}

  const SourceLocation &getLoc() const { return Loc; }
  const SourceLocation &getNameLoc() const { return NameLoc; }
  const std::string &getModuleName() const { return ModuleName; }
  const std::string &getResolvedPath() const { return ResolvedPath; }
  const ExprAST *getBody() const { return Body.get(); }
  ImportMode getMode() const { return Mode; }
  const std::vector<ImportedSymbolRef> &getRequestedSymbols() const {
    return RequestedSymbols;
  }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitModuleImport(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<ModuleImportExprAST>(Loc, ModuleName, NameLoc,
                                                 ResolvedPath,
                                                 CloneExprAST(Body.get()),
                                                 Mode, RequestedSymbols);
  }
};

class VarDeclExprAST : public ExprAST {
  std::string Name;
  TypeReprPtr WrittenType;
  std::unique_ptr<ExprAST> InitVal;
  SourceLocation Loc;      ///< location of the 'mutable'/'immutable' keyword
  SourceLocation NameLoc;  ///< location of the variable's own name token -- see issue #230
  // Location of the declared TYPE annotation (`: int` in `mut x: int = 5;`),
  // distinct from NameLoc. Parser::ParseVarDeclBody() already captures this
  // into a local `TypeLoc` to anchor a void-type error message; this keeps
  // it on the node instead of discarding it, for the same reason as
  // ParamDecl::TypeLoc (see its doc comment) -- TurfType itself carries no
  // source span. Equal to {0,0} default only in the theoretical case of a
  // node built without going through the real parser.
  SourceLocation TypeLoc;
  bool IsImmutable;
  bool HasExplicitInit = true;
  // Set only by `export immut NAME: TYPE = LITERAL;` (see ParseExportDecl()
  // in Parser.cpp). A top-level-only construct enforced semantically by the
  // Resolver (not the parser -- grammar-wise this node parses in any
  // statement position, exactly like an ordinary VarDeclExprAST; Resolver
  // raises ExportOutsideTopLevelError if FunctionNestingDepth_ > 0 when it
  // visits one). A static property of the declaration itself (like
  // IsImmutable), not resolve-time state, so unlike ResolvedSymbol it IS
  // copied by clone().
  bool IsExported = false;
  // DX-8: the parser built this declaration in place of a `mut`/`immut`
  // statement that failed to parse after its name. It declares the name and
  // nothing else; the passes give it the undecided type and check nothing.
  bool ParseFailed = false;
  // SY-5: a module constant (IsExported) is private unless written
  // `pub immut` (or the older `export immut`).
  bool IsPublicConstant = false;

public:
  VarDeclExprAST(SourceLocation Loc, std::string Name, SourceLocation NameLoc,
                 TypeReprPtr Type, std::unique_ptr<ExprAST> InitVal,
                 bool IsImmutable, bool HasExplicitInit = true,
                 SourceLocation TypeLoc = {})
      : Name(std::move(Name)), WrittenType(std::move(Type)),
        InitVal(std::move(InitVal)), Loc(Loc), NameLoc(NameLoc), TypeLoc(TypeLoc),
        IsImmutable(IsImmutable), HasExplicitInit(HasExplicitInit) {}

  const SourceLocation &getLoc() const { return Loc; }
  const SourceLocation &getNameLoc() const { return NameLoc; }
  const SourceLocation &getTypeLoc() const { return TypeLoc; }
  const std::string &getName() const { return Name; }
  /// The type as written (`guess` when inferred), never rewritten after the
  /// parser builds it (F-S3b). What it resolved to: sem::declaredTypePtr()
  /// (sema/Decisions.h).
  const TypeReprPtr &getWrittenTypePtr() const { return WrittenType; }
  const ExprAST *getInitializer() const { return InitVal.get(); }
  bool isImmutable() const { return IsImmutable; }
  bool parseFailed() const { return ParseFailed; }
  void setParseFailed() { ParseFailed = true; }
  bool hasExplicitInit() const { return HasExplicitInit; }
  bool isExported() const { return IsExported; }
  void setExported(bool V) { IsExported = V; }
  bool isPublicConstant() const { return IsPublicConstant; }
  void setPublicConstant(bool V) { IsPublicConstant = V; }


  llvm::Value *codegen() override;
  /// `-g` only: the DW_TAG_variable for this local, at @p Alloca (CodegenVar.cpp).
  void emitLocalDebugVariable(llvm::AllocaInst *Alloca) const;
  void accept(ASTVisitor &V) override { V.visitVarDecl(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<VarDeclExprAST>(Loc, Name, NameLoc, WrittenType,
                                            CloneExprAST(InitVal.get()), IsImmutable, HasExplicitInit, TypeLoc);
    Cloned->IsExported = IsExported;
    Cloned->IsPublicConstant = IsPublicConstant;
    return Cloned;
  }
  // Kept private access for codegen
  const ExprAST *getInitVal() const { return InitVal.get(); }
};

// A single function parameter descriptor: on the declaration the type is
// syntax (WrittenParam, a TypeRepr), in the resolved signature what it
// resolved to (ParamDecl, a TurfType -- sem::params(), F-S3b).
template <class TypeT> struct BasicParamDecl {
  TypeT Type;
  std::string Name;
  // Location of the parameter's NAME token. Defaults to {0,0} (via
  // SourceLocation's own default member values) for the handful of
  // synthetic ParamDecls the Parser builds without a real source position
  // (e.g. the implicit 'self' parameter) -- everywhere a parameter is
  // parsed from real user source, this is now populated, fixing
  // Resolver::visitFuncDef()'s duplicate-parameter-name diagnostic, which
  // used to hardcode {0,0} here and always report "declared here at line 0,
  // column 0" for the FIRST occurrence, regardless of where it actually was.
  SourceLocation Loc;
  // Location of the parameter's TYPE annotation (the token right after the
  // ':'), distinct from Loc (the parameter NAME's location) above. Every
  // real parse site already computes this into a local `ParamTypeLoc` just
  // to point a void-type error at it, then discarded it -- this just keeps
  // it. Needed for tooling (e.g. an LSP semantic-token span over `: int` in
  // `fn f(x: int)`), which a TurfTypePtr alone can't provide: TurfType is a
  // semantic value object with no source span of its own (types can be
  // shared/interned across unrelated syntactic occurrences). Defaults to
  // {0,0} like Loc for the synthetic 'self' parameter.
  SourceLocation TypeLoc;
};
using ParamDecl = BasicParamDecl<TurfTypePtr>;
using WrittenParam = BasicParamDecl<TypeReprPtr>;
using WrittenField = BasicStructField<TypeReprPtr>;
using WrittenPayloadField = BasicErrorPayloadField<TypeReprPtr>;
using WrittenErrorVariant = BasicErrorVariantInfo<TypeReprPtr>;

/// The fields with each type as the syntax builds it unresolved
/// (lowerSyntax(), TypeRepr.h): the parser's provisional registration, and
/// the answer for a declaration nothing registered resolved fields for.
inline std::vector<StructField> lowerSyntax(const std::vector<WrittenField> &Fields) {
  std::vector<StructField> Out;
  Out.reserve(Fields.size());
  for (const auto &F : Fields)
    Out.push_back(F.withType(lowerSyntax(F.Type)));
  return Out;
}
/// The variants with each payload type as the syntax builds it unresolved.
inline std::vector<ErrorVariantInfo> lowerSyntax(const std::vector<WrittenErrorVariant> &Variants) {
  std::vector<ErrorVariantInfo> Out;
  Out.reserve(Variants.size());
  for (const auto &V : Variants) {
    ErrorVariantInfo Info{V.Name, {}, V.Loc};
    for (const auto &F : V.Fields)
      Info.Fields.push_back({F.Name, lowerSyntax(F.Type), F.Loc, F.TypeLoc});
    Out.push_back(std::move(Info));
  }
  return Out;
}
// The variants @p Written of an `error` or `enum` with their payload types
// resolved: those of the type registered as @p TypeName
// (Resolver::registerResolvedPayloads()), or with none, lowerSyntax()'s.
std::vector<ErrorVariantInfo> resolvedVariantsOf(const std::string &TypeName,
                                                 const std::vector<WrittenErrorVariant> &Written);

/**
 * @brief Mixin carried by every declaration that can be `pub`/`public`
 *        (LEC-002, FREEZE.md §6.15): function/method, extern fn, struct,
 *        enum, error, machine.
 *
 * A mixin instead of a field on ExprAST so an expression node cannot even
 * express "public" -- the parser's only way to set one is through a
 * declaration node, which is what keeps `pub` on a non-declaration a parse
 * error rather than a silently ignored bit. Private by default; clone() of
 * each declaration must copy it (a monomorphized clone is resolved in its
 * template's module and must keep the template's visibility).
 */
class VisibleDecl {
  VisibilityMark Vis_;

public:
  const VisibilityMark &getVisibility() const { return Vis_; }
  bool isPublic() const { return Vis_.IsPublic; }
  void setVisibility(VisibilityMark M) { Vis_ = M; }
};

// fn RetType Name<T>(params...) { body }
/// `error { ConfigError, NetError::Timeout }` after a return type (F-15b,
/// #406), as written. What the names mean: sem::errorSet().
struct WrittenErrorSet {
  struct Entry {
    std::vector<std::string> Path; ///< the names between the `::`s, 1 to 3
    std::string ModuleKey;         ///< Path[0] read as a module (ModuleKeyFor())
    SourceLocation Loc;            ///< the whole path
    std::string spelling() const {
      std::string S;
      for (const auto &P : Path)
        S += (S.empty() ? "" : "::") + P;
      return S;
    }
  };
  std::vector<Entry> Entries;
  SourceLocation Loc; ///< `error` to `}`
};

class FuncDefExprAST : public ExprAST, public VisibleDecl, public AnnotatedDecl {
  std::string Name;
  std::string SourceName; ///< see getSourceName()
  TypeReprPtr WrittenReturnType;
  std::vector<WrittenParam> WrittenParams;
  std::unique_ptr<ExprAST> Body;
  std::vector<std::string> TypeParams;
  SourceLocation Loc;      ///< location of the 'fn'/'operator' keyword
  // Location of the function/method's own NAME token -- for `Struct.method`,
  // this is the METHOD name's position, not the struct name's (the more
  // useful hover/rename target). For a synthesized operator-overload name
  // (ParseOperatorDecl(), no real identifier token backs the name), this
  // equals the operator token's own location. See issue #230.
  SourceLocation NameLoc;
  // Whether the `static` keyword was written at declaration (`fn Rect.area()
  // static: int { ... }`). This is NOT redundant with "self absent from
  // Params": a free, non-struct-bound function also has no self, so
  // Resolver::visitFuncDef() needs this explicit signal to reject `static`
  // written on something that isn't a struct-bound method at all (a case
  // where "self absent" is already unconditionally true and tells it
  // nothing). For a genuine struct-bound method, self-presence and
  // !IsStaticDecl are kept in lockstep by the Parser (ParseFuncDef()), so
  // every OTHER call site can keep using self-presence alone, unchanged.
  bool IsStaticDecl = false;
  // STD-002: `@caller_location` written immediately before `fn` (parsed by
  // ParserCore.cpp's TOK_AT case). Deliberately NOT a Params entry -- see
  // CallerLocationExprAST's own doc comment (ASTExpr.h) for why keeping it
  // out of Params is what keeps this feature's footprint confined to
  // Codegen alone (arity checking, overload resolution, and mangling all
  // stay completely unaware this flag exists).
  bool HasCallerLocation = false;

public:
  FuncDefExprAST(SourceLocation Loc, std::string Name, SourceLocation NameLoc,
                 TypeReprPtr ReturnType,
                 std::vector<WrittenParam> Params, std::unique_ptr<ExprAST> Body,
                 std::vector<std::string> TypeParams = {},
                 bool IsStaticDecl = false,
                 bool HasCallerLocation = false)
      : Loc(Loc), NameLoc(NameLoc), Name(std::move(Name)), WrittenReturnType(std::move(ReturnType)),
        WrittenParams(std::move(Params)), Body(std::move(Body)),
        TypeParams(std::move(TypeParams)), IsStaticDecl(IsStaticDecl),
        HasCallerLocation(HasCallerLocation) {}

  const std::string &getName() const { return Name; }
  /// TYPE-002 (S12a): renames a monomorphized clone to its unique,
  /// collision-free internal name (Monomorphize::instantiatedDeclName())
  /// BEFORE it is (re-)resolved -- see drainFreeFunctionRequests()'s doc
  /// comment for why this must happen before Resolver::resolve() runs on
  /// the clone. Never used on an ordinary (non-cloned) declaration.
  void setName(std::string N) { Name = std::move(N); }
  /// The template's name (`Box.get`), which a message about a monomorphized
  /// clone shows instead of its internal `Box.get_gen1_int`
  /// (sem::sourceName()). Only a message: every lookup keys on
  /// sem::functionName(). Set by the monomorphizer alone.
  void setSourceName(std::string N) { SourceName = std::move(N); }
  bool hasSourceName() const { return !SourceName.empty(); }
  const std::string &getSourceName() const {
    return SourceName.empty() ? Name : SourceName;
  }
  bool isStaticDecl() const { return IsStaticDecl; }
  bool hasCallerLocation() const { return HasCallerLocation; }

  /// True if a `try` is written anywhere in this function's own body (not in a
  /// nested function's), set by the Parser (LEC-004, FREEZE.md §6.18). A `try`
  /// passes on the error of whatever it wraps, which is an error type no scan
  /// of this function's `return`s can name -- so, like the old `recover as err
  /// run { return err; }`, it makes the function "returns a rethrown error":
  /// ResolverFunctionSymbol::ReturnsReboundError is computed from this in
  /// Pass 1, before any expression is visited, which is why the Parser (which
  /// sees every `try`) records it rather than a later scan trying to find one.
  bool UsesTry = false;

  /// F-1 phase 1: this function was written as a lambda, `fn(x: int): int
  /// { ... }` in an expression, and hoisted to the top level by the Parser
  /// (Parser.h, LambdaName()). Its name is LambdaName()'s, which no program
  /// can write, and it is private.
  bool IsLambda = false;

  /// TDP-2-006 (TestRegistry.h): where the first token after the body's `}`
  /// is, set by ParseFuncDef(). A diagnostic from the `fn` up to here is
  /// "inside the test", which is what a compile_error test's outcome is
  /// judged on. Unset (line 0) for an operator, which cannot be a test.
  SourceLocation BodyEnd{0, 0, ""};
  // DX-5: the declared return type as written (`int` in `): int {`), for the
  // span a `return` of the wrong type points back at. Line 0 when unknown.
  SourceLocation RetTypeLoc{0, 0, ""};
  /// The errors the function lists after its return type; none when the
  /// `!T` is open.
  std::optional<WrittenErrorSet> ErrorSet;
  /// Where each of getTypeParams() is written in `<...>` (empty for a lambda,
  /// whose type parameters are its enclosing function's).
  std::vector<SourceLocation> TypeParamLocs;

  const SourceLocation &getLoc() const { return Loc; }
  const SourceLocation &getNameLoc() const { return NameLoc; }
  ExprAST *getBodyMut() const { return Body.get(); }
  const ExprAST *getBody() const { return Body.get(); }
  /// The parameters and return type as written. With a generic function's
  /// `T` resolved to its open parameter: sem::params(), sem::returnTypePtr()
  /// (sema/Decisions.h).
  const std::vector<WrittenParam> &getWrittenParams() const { return WrittenParams; }
  const TypeReprPtr &getWrittenReturnTypePtr() const { return WrittenReturnType; }
  const std::vector<std::string> &getTypeParams() const { return TypeParams; }
  /// TYPE-002 (S12a): once drainFreeFunctionRequests() has substituted
  /// every TurfGenericParamType in this clone's Params/ReturnType/body
  /// with a concrete type, this is no longer generic -- clearing
  /// TypeParams makes that true structurally, not just in effect: the clone
  /// has no type parameter for the Resolver to open when it is
  /// re-resolved, and it is what sub-pass
  /// 2c/3a/3b's template-skip check (main.cpp) uses to tell a genuine,
  /// still-uninstantiated template apart from a finished clone. Never used
  /// on an ordinary (non-cloned) declaration.
  void clearTypeParams() {
    TypeParams.clear();
    SizeParams.clear();
  }

  /// The type parameters declared `N: size` (a subset of TypeParams, in
  /// declaration order): an array length, not a type. `T[N]` in the
  /// signature or body uses one; in the body `N` also reads as an `int`.
  std::vector<std::string> SizeParams;
  bool isSizeParam(const std::string &Name) const {
    return std::find(SizeParams.begin(), SizeParams.end(), Name) != SizeParams.end();
  }
  /// TypeParams without the size parameters: the names that stand for a
  /// type.
  std::vector<std::string> getTypeOnlyParams() const {
    std::vector<std::string> Out;
    for (const auto &TP : TypeParams)
      if (!isSizeParam(TP))
        Out.push_back(TP);
    return Out;
  }


  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitFuncDef(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<FuncDefExprAST>(
        Loc, Name, NameLoc, WrittenReturnType, WrittenParams, CloneExprAST(Body.get()), TypeParams,
        IsStaticDecl, HasCallerLocation);
    Cloned->setVisibility(getVisibility());
    Cloned->setAnnotations(getAnnotations());
    Cloned->UsesTry = UsesTry;
    Cloned->IsLambda = IsLambda;
    Cloned->BodyEnd = BodyEnd;
    Cloned->RetTypeLoc = RetTypeLoc;
    Cloned->ErrorSet = ErrorSet;
    Cloned->TypeParamLocs = TypeParamLocs;
    Cloned->SizeParams = SizeParams;
    Cloned->SourceName = SourceName;
    return Cloned;
    // Note: ResolvedDef is intentionally NOT copied — cloned ASTs are stale
    // until re-resolved. The default-constructed field is nullptr.
  }
};

// extern fn Name(param: type, ...): ReturnType;
// Declares a C external function visible to this compilation unit.
// No function body is generated — only an LLVM ExternalLinkage prototype.
class ExternFuncDeclExprAST : public ExprAST, public VisibleDecl, public AnnotatedDecl {
  std::string Name_;
  std::vector<std::pair<std::string, TypeReprPtr>> Params_;
  TypeReprPtr ReturnType_;
  SourceLocation Loc_;     ///< location of the 'extern' keyword
  SourceLocation NameLoc_; ///< location of the function name token -- see issue #230
  bool IsVarArg_;        ///< true when the declaration ends with '...'
  std::string LibName_;  ///< non-empty when 'extern from "lib" fn' syntax used

public:
  ExternFuncDeclExprAST(
      SourceLocation Loc, std::string Name, SourceLocation NameLoc,
      std::vector<std::pair<std::string, TypeReprPtr>> Params,
      TypeReprPtr ReturnType,
      bool IsVarArg = false,
      std::string LibName = "")
      : Name_(std::move(Name)), Params_(std::move(Params)),
        ReturnType_(std::move(ReturnType)), Loc_(Loc), NameLoc_(NameLoc),
        IsVarArg_(IsVarArg), LibName_(std::move(LibName)) {}

  const std::string &getName()     const { return Name_; }
  const auto        &getParams()   const { return Params_; }
  const TypeReprPtr &getReturnType()const { return ReturnType_; }
  const SourceLocation &getLoc()   const { return Loc_; }
  const SourceLocation &getNameLoc() const { return NameLoc_; }
  bool               isVarArg()    const { return IsVarArg_; }
  const std::string &getLibName()  const { return LibName_; }
  /// Where each parameter's type and the return type are written, for a
  /// diagnostic about one of them (parallel to getParams()).
  std::vector<SourceLocation> ParamTypeLocs;
  SourceLocation RetTypeLoc;

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitExternFuncDecl(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<ExternFuncDeclExprAST>(
        Loc_, Name_, NameLoc_, Params_, ReturnType_, IsVarArg_, LibName_);
    Cloned->setVisibility(getVisibility());
    Cloned->ParamTypeLocs = ParamTypeLocs;
    Cloned->RetTypeLoc = RetTypeLoc;
    Cloned->setAnnotations(getAnnotations());
    return Cloned;
  }
};

class EnumDeclExprAST : public ExprAST, public VisibleDecl {
    std::string              Name;
    std::vector<std::string> Variants;
    TypeReprPtr              UnderlyingType;  // nullptr = TurfInt32 default
    SourceLocation           Loc;
public:
    EnumDeclExprAST(SourceLocation Loc, std::string Name,
                    std::vector<std::string> Variants,
                    TypeReprPtr UnderlyingType = nullptr)
        : Name(std::move(Name)), Variants(std::move(Variants)),
          UnderlyingType(std::move(UnderlyingType)), Loc(Loc) {}
    const std::string&              getName()     const { return Name; }
    const std::vector<std::string>& getVariants() const { return Variants; }
    const SourceLocation&           getLoc()      const { return Loc; }
    /// The variants with their fields, as written, when at least one has any
    /// (F-14b); empty for an enum of names alone.
    std::vector<WrittenErrorVariant> Payloads;
    bool                            hasPayloads() const { return !Payloads.empty(); }
    /// The enum's name token; a diagnostic about the enum points there.
    SourceLocation                  NameLoc;
    const SourceLocation&           getNameLoc()  const { return NameLoc; }
    const TypeReprPtr &             getUnderlyingType() const { return UnderlyingType; }
    llvm::Value* codegen() override;
    void accept(ASTVisitor& V) override { V.visitEnumDecl(*this); }
    std::unique_ptr<ExprAST> clone() const override {
        auto Cloned = std::make_unique<EnumDeclExprAST>(Loc, Name, Variants, UnderlyingType);
        Cloned->setVisibility(getVisibility());
        Cloned->NameLoc = NameLoc;
        Cloned->Payloads = Payloads;
        return Cloned;
    }
};

// One declared transition edge inside a `machine` block: `From -> To`.
struct MachineEdge {
    std::string    From;
    std::string    To;
    SourceLocation Loc;
};

// `machine Name { State -> State, ... }` -- an enum whose variants ("states")
// carry a compiler-checked transition graph. Kept as its own AST node rather
// than bolting an edge list onto EnumDeclExprAST, for the same reason
// ErrorDeclExprAST stays distinct from EnumDeclExprAST below despite a
// near-identical variant-name shape: the declaration's own semantics
// (edge validation, a dedicated TurfMachineType) diverge enough to earn a
// separate node, even though `MachineName::State` access downstream reuses
// the ordinary enum-variant machinery unchanged (TurfMachineType subclasses
// TurfEnumType -- see src/sema/Types.h).
class MachineDeclExprAST : public ExprAST, public VisibleDecl {
    std::string               Name;
    std::vector<std::string>  States;   // first-appearance order = ordinal, same role as EnumDeclExprAST::Variants
    std::vector<MachineEdge>  Edges;    // declared transitions, in source order
    SourceLocation            Loc;
public:
    MachineDeclExprAST(SourceLocation Loc, std::string Name,
                       std::vector<std::string> States,
                       std::vector<MachineEdge> Edges)
        : Name(std::move(Name)), States(std::move(States)),
          Edges(std::move(Edges)), Loc(Loc) {}
    const std::string&              getName()   const { return Name; }
    const std::vector<std::string>& getStates() const { return States; }
    const std::vector<MachineEdge>& getEdges()  const { return Edges; }
    const SourceLocation&           getLoc()    const { return Loc; }
    /// The machine's name token; a diagnostic about the machine points there.
    SourceLocation                  NameLoc;
    const SourceLocation&           getNameLoc() const { return NameLoc; }
    llvm::Value* codegen() override;
    void accept(ASTVisitor& V) override { V.visitMachineDecl(*this); }
    std::unique_ptr<ExprAST> clone() const override {
        auto Cloned = std::make_unique<MachineDeclExprAST>(Loc, Name, States, Edges);
        Cloned->setVisibility(getVisibility());
        Cloned->NameLoc = NameLoc;
        return Cloned;
    }
};

// `error Name { Variant, ... }` (docs/architecture/errors_and_recover.md).
// Named ErrorDeclExprAST (not e.g. ErrorExprAST) deliberately to stay well
// clear of TurfError (src/diagnostics/Errors.h), the compiler's own internal diagnostic
// base class -- an unrelated concept that happens to share the English word
// "error". `IsBareForm` distinguishes the sugar `error Name;` (a single
// implicit `DEFAULT` variant) from the full braced form. A variant is a bare
// name or carries typed payload fields (`NotFound(path: string)`, LEC-004,
// FREEZE.md §6.18); `getVariants()` is the names alone (what an enum's is) and
// `getVariantInfos()` the declarations.
class ErrorDeclExprAST : public ExprAST, public VisibleDecl {
    std::string                   Name;
    std::vector<WrittenErrorVariant> VariantInfos;
    std::vector<std::string>      Variants;
    bool                          IsBareForm;
    SourceLocation                Loc;
public:
    ErrorDeclExprAST(SourceLocation Loc, std::string Name,
                     std::vector<WrittenErrorVariant> VariantInfos, bool IsBareForm)
        : Name(std::move(Name)), VariantInfos(std::move(VariantInfos)),
          IsBareForm(IsBareForm), Loc(Loc) {
        for (const auto &V : this->VariantInfos)
            Variants.push_back(V.Name);
    }
    const std::string&              getName()       const { return Name; }
    const std::vector<std::string>& getVariants()    const { return Variants; }
    /// As written. With the payload types resolved: resolvedVariantsOf()
    /// (resolve/SymbolTable.h, F-S3b).
    const std::vector<WrittenErrorVariant>& getVariantInfos() const { return VariantInfos; }
    bool                             isBareForm()     const { return IsBareForm; }
    const SourceLocation&            getLoc()         const { return Loc; }
    /// Where the error type's name is written.
    SourceLocation                   NameLoc;
    const SourceLocation&            getNameLoc()     const { return NameLoc; }
    llvm::Value* codegen() override;
    void accept(ASTVisitor& V) override { V.visitErrorDecl(*this); }
    std::unique_ptr<ExprAST> clone() const override {
        // Field types are syntax, shared with the original (TypeRepr.h).
        auto Cloned = std::make_unique<ErrorDeclExprAST>(Loc, Name, VariantInfos, IsBareForm);
        Cloned->setVisibility(getVisibility());
        Cloned->NameLoc = NameLoc;
        return Cloned;
    }
};

// Array declaration: int[5] arr   or   int[3] arr = [1, 2, 3]
class ArrayDeclExprAST : public ExprAST {
  std::string Name;
  TypeReprPtr ElementType;                        // as written, e.g. `int`
  int Size;                                       // compile-time constant size
  std::vector<std::unique_ptr<ExprAST>> InitList; // optional initializer list
  std::unique_ptr<ExprAST> InitExpr;              // optional general initializer
  bool IsImmutable;
  SourceLocation Loc;

public:
  ArrayDeclExprAST(SourceLocation Loc, std::string Name,
                   TypeReprPtr ElementType, int Size,
                   std::vector<std::unique_ptr<ExprAST>> InitList,
                   std::unique_ptr<ExprAST> InitExpr,
                   bool IsImmutable = false)
      : Name(std::move(Name)), ElementType(std::move(ElementType)), Size(Size),
        InitList(std::move(InitList)), InitExpr(std::move(InitExpr)), IsImmutable(IsImmutable), Loc(Loc) {}

  const SourceLocation &getLoc() const { return Loc; }
  const std::string &getName() const { return Name; }
  /// As written; as resolved: sem::elementType() (F-S3b).
  const TypeReprPtr &getElementTypePtr() const { return ElementType; }
  int getSize() const { return Size; }
  /// Where the written type `T[N]` is; for a diagnostic about the type.
  SourceLocation TypeLoc;
  /// `mut a: int[] = 1..100;`: the array holds RangeStart, RangeStart + 1, ...
  /// and InitExpr is the range as written, checked but never run.
  std::optional<int64_t> RangeStart;
  /// `mut r: T[N];` in a `fn<T, N: size>`: the size is the size parameter
  /// N (Size is ArrayType::kSymbolicSize) until the monomorphizer sets it.
  std::string SizeParam;
  void setSize(int S) {
    Size = S;
    SizeParam.clear();
  }
  const std::vector<std::unique_ptr<ExprAST>> &getInitList() const {
    return InitList;
  }
  const std::unique_ptr<ExprAST> &getInitExpr() const { return InitExpr; }
  bool isImmutable() const { return IsImmutable; }


  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitArrayDecl(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<ArrayDeclExprAST>(Loc, Name, ElementType, Size,
                                              CloneExprList(InitList), 
                                              CloneExprAST(InitExpr.get()),
                                              IsImmutable);
    Cloned->SizeParam = SizeParam;
    Cloned->TypeLoc = TypeLoc;
    Cloned->RangeStart = RangeStart;
    return Cloned;
  }
};

// struct StructName<T> { type field1, type field2 }
class StructDeclExprAST : public ExprAST, public VisibleDecl {
  std::string Name;
  std::vector<WrittenField> Fields;
  std::vector<std::string> TypeParams;
  SourceLocation Loc;      ///< location of the 'struct' keyword
  SourceLocation NameLoc;  ///< location of the struct's own name token -- see issue #230

public:
  StructDeclExprAST(SourceLocation Loc, std::string Name, SourceLocation NameLoc,
                    std::vector<WrittenField> Fields,
                    std::vector<std::string> TypeParams = {})
      : Loc(Loc), NameLoc(NameLoc), Name(std::move(Name)), Fields(std::move(Fields)), TypeParams(std::move(TypeParams)) {}

  const SourceLocation &getLoc() const { return Loc; }
  const SourceLocation &getNameLoc() const { return NameLoc; }
  const std::string &getName() const { return Name; }
  /// The fields as written. With their types resolved (every spelling its
  /// identity, a generic struct's `T` an open parameter) they are the
  /// registered TurfStructType's: resolvedFieldsOf() (SymbolTable.h, F-S3b).
  const std::vector<WrittenField> &getFields() const { return Fields; }
  const std::vector<std::string> &getTypeParams() const { return TypeParams; }

  /// TYPE-002 (S13a): rename a monomorphized clone to its unique mangled
  /// name (Monomorphize::instantiatedDeclName()) -- same contract as
  /// FuncDefExprAST::setName() (S12a): must run BEFORE the clone is
  /// re-resolved, since Resolver::visitStructDecl() registers whatever
  /// name the node currently has.
  void setName(std::string NewName) { Name = std::move(NewName); }
  /// TYPE-002 (S13a): mark a clone "no longer generic" once every field's
  /// TurfGenericParamType has been substituted with a concrete type -- makes
  /// Resolver::visitStructDecl()'s own field-substitution loop a documented
  /// no-op (it only fires when getTypeParams() is non-empty) when the clone
  /// is re-resolved. Unlike FuncDefExprAST, main.cpp's sub-pass 2c codegens
  /// every StructDeclExprAST unconditionally (no TypeParams-empty skip guard
  /// exists or is needed for structs -- StructDeclExprAST::codegen()'s own
  /// by-NAME early-return guard already makes running it twice for the same
  /// name safe, and a generic TEMPLATE's own struct decl is deliberately
  /// left in PrePassASTs and still codegens the shared, erasure-era layout
  /// every existing (non-monomorphized) reference still needs -- see
  /// drainStructRequests()'s own doc comment, Monomorphize.cpp).
  void clearTypeParams() { TypeParams.clear(); }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitStructDecl(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<StructDeclExprAST>(Loc, Name, NameLoc, Fields, TypeParams);
    Cloned->setVisibility(getVisibility());
    return Cloned;
  }
};

#endif
