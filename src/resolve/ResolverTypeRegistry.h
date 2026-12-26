#ifndef RESOLVER_TYPE_REGISTRY_H
#define RESOLVER_TYPE_REGISTRY_H

#include "resolve/ResolverSymbolBase.h" // ResolverSourceLocation

#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief Struct/enum/user-error-type registry half of the Resolver's symbol
 * table (split out of the original monolithic ResolverSymbolTable -- see
 * docs/architecture/compiler_pipeline.md). Tracks every struct, enum,
 * and `error` type name declared in the current file or any transitively-
 * imported module, plus which module owns each one.
 *
 * FDN-003: every key is a TypeIdentity (Types.h) -- `M::Name` for a type
 * declared in module M, bare `Name` for the main file's -- so two modules'
 * same-named types are two entries, never a collision. Registration checks
 * the key really is (ModuleName, name)'s identity (INV-TYPE-3). What a bare
 * SPELLING means from some file is not this registry's question: that is
 * ResolverSymbolTable::unqualifiedTypeCandidates() (own type + on-demand
 * imports) and the Resolver's spelling -> identity step on top of it.
 */
class ResolverTypeRegistry {
public:
  // ── Struct name registry ─────────────────────────────────────────────────
  // Tracks struct names declared in the current file so the Resolver can
  // validate NamedType references in Pass 2 without asking the TypeChecker.
  // Populated during Pass 1 (hoistTopLevel); queried during visitStructDecl
  // and any future pass that needs to distinguish struct names from unknowns.

  /**
   * @brief Register a struct name hoisted from a top-level StructDeclExprAST.
   *
   * Returns the ORIGINAL declaration's location if @p Name was already
   * registered (so the caller can raise a clean DuplicateTypeNameError
   * instead of reaching Codegen at all), or std::nullopt if this is a fresh
   * registration.
   *
   * @p ModuleName records WHICH module actually declares this type ("" for
   * the main file) -- powers getTypeOwningModule(), used to validate an
   * explicit `Module::TypeName` qualifier actually names the RIGHT module,
   * not just A real one.
   */
  std::optional<ResolverSourceLocation>
  registerStruct(const std::string &Name, ResolverSourceLocation Loc,
                 const std::string &ModuleName = "");

  /**
   * @brief True if @p Name was registered as a struct in the current file.
   * Used by the Resolver to validate NamedType field references.
   */
  bool isKnownStruct(const std::string &Name) const;

  /// F-S3b: true if the struct registered as @p Name is the declaration at
  /// @p Loc -- the first one, which a second declaration of the same name
  /// (E034) never replaces. Pass 1b and visitStructDecl() ask before they
  /// register a declaration's resolved fields.
  bool isStructDeclaredAt(const std::string &Name, ResolverSourceLocation Loc) const;

  /**
   * @brief Return all registered struct names (sorted).
   * Used as the candidate list for Damerau-Levenshtein suggestions when an
   * unknown named type is encountered in a struct field declaration.
   */
  std::vector<std::string> getAllStructNames() const;

  // ── Enum registry ─────────────────────────────────────────────────────────

  // Keyed by TypeIdentity, same as registerStruct() above (enums share the
  // type namespace with structs at the Codegen/LLVM layer too). Returns the
  // original declaration's location on a duplicate identity -- a
  // same-MODULE redeclaration -- std::nullopt on a fresh registration.
  std::optional<ResolverSourceLocation>
  registerEnumType(const std::string& Name, ResolverSourceLocation Loc,
                   std::shared_ptr<TurfEnumType> ET,
                   const std::string &ModuleName = "");
  std::shared_ptr<TurfEnumType> lookupEnumType(const std::string& Name) const;
  /// An `enum` with payloads (F-14b) is an enum to a reader and, here, a type
  /// of its own: every isEnumName() caller means one that is an integer. Its
  /// declaration shares registerEnumType()'s duplicate check.
  std::optional<ResolverSourceLocation>
  registerPayloadEnum(const std::string &Name, ResolverSourceLocation Loc,
                      std::shared_ptr<TurfPayloadEnumType> ET,
                      const std::string &ModuleName = "");
  /// As replaceErrorType(), for an enum with payloads.
  bool replacePayloadEnum(const std::string &Name, ResolverSourceLocation Loc,
                          std::shared_ptr<TurfPayloadEnumType> ET);
  bool isEnumDeclaredAt(const std::string &Name, ResolverSourceLocation Loc) const;
  std::shared_ptr<TurfPayloadEnumType> lookupPayloadEnum(const std::string &Name) const;
  bool isEnumName(const std::string& Name) const;
  std::vector<std::string> getAllEnumNames() const;

  // ── User-declared `error` type registry ───────────────────────────────────
  // (docs/architecture/errors_and_recover.md)

  // Same shape as the enum registry above -- keyed by TypeIdentity, own
  // duplicate map (not cross-checked against structs/enums, same as struct
  // vs. enum today). Returns the original declaration's location on a
  // duplicate identity, std::nullopt on a fresh registration.
  std::optional<ResolverSourceLocation>
  registerErrorType(const std::string& Name, ResolverSourceLocation Loc,
                    std::shared_ptr<TurfUserErrorType> ET,
                    const std::string &ModuleName = "");
  std::shared_ptr<TurfUserErrorType> lookupErrorType(const std::string& Name) const;
  /// F-S3b: @p ET, the error type with its payload types resolved, replaces
  /// the one registered as @p Name, when the declaration at @p Loc is the one
  /// registered (never for a duplicate). False otherwise.
  bool replaceErrorType(const std::string &Name, ResolverSourceLocation Loc,
                        std::shared_ptr<TurfUserErrorType> ET);
  /// Whether the declaration at @p Loc is the one registered as @p Name.
  bool isErrorTypeDeclaredAt(const std::string &Name, ResolverSourceLocation Loc) const;
  bool isErrorTypeName(const std::string& Name) const;
  std::vector<std::string> getAllErrorTypeNames() const;

  /**
   * @brief Which module declares type identity @p Name ("" for the main
   * file, or if @p Name isn't a known type identity at all). Always equal
   * to TypeIdentity::owningModule(Name) for a registered identity --
   * registration enforces it (INV-TYPE-3).
   */
  std::string getTypeOwningModule(const std::string &Name) const;

  /**
   * @brief Every struct/enum name declared directly by @p ModuleName (not
   * transitively -- a nested import inside that module doesn't count).
   * Used by registerOnDemandImports()'s Wildcard branch to flat-import
   * every type a module owns, mirroring ResolverModuleTable::
   * getModuleFunctionNames(). Returns BARE names (FDN-003) -- what an
   * import list or a "did you mean" suggestion spells, not identities. Operates purely on TypeOwningModule_ below,
   * same as getTypeOwningModule() -- kept here rather than on
   * ResolverModuleTable for that reason, even though it's queried "by
   * module name" the way several ResolverModuleTable methods are.
   */
  std::vector<std::string> getModuleTypeNames(const std::string &ModuleName) const;

  /// FDN-003: true if @p Identity (a TypeIdentity -- `M::Name`, or a bare
  /// main-file name) is a registered struct/enum/machine/error type.
  bool isKnownTypeIdentity(const std::string &Identity) const;

  /// LEC-002: what the declaration said about visibility, and where it
  /// stands, kept beside the registry so a diagnostic about a private type
  /// can point at it without walking the AST again.
  struct TypeVisibilityInfo {
    bool IsPublic = false;
    ResolverSourceLocation DeclLoc;
    std::string Keyword; ///< "struct" | "enum" | "error" | "machine"
  };
  /// Records @p Identity's visibility. Called once per declaration by Pass 1a
  /// (hoistTypesIn); a type never marked is private, the frozen default.
  void markTypeVisibility(const std::string &Identity, TypeVisibilityInfo Info);
  /// nullptr if @p Identity was never marked (local types, monomorphized
  /// clones) -- callers treat that as private but never need to report it.
  const TypeVisibilityInfo *typeVisibility(const std::string &Identity) const;
  bool isTypePublic(const std::string &Identity) const;
  /// Bare names of @p ModuleName's `pub` types, sorted -- the "use one of
  /// these instead" list in a private-access hint.
  std::vector<std::string> getModulePublicTypeNames(const std::string &ModuleName) const;

  /// FDN-003: every registered type identity whose bare name is
  /// @p BareName, sorted -- one per module that declares a type spelled that
  /// way. Answers "does this spelling name a type ANYWHERE" (for "isn't
  /// visible here" vs "unknown type" diagnostics) and "which ones" (for an
  /// ambiguity note); never used to pick one of them as THE type.
  std::vector<std::string> identitiesWithBareName(const std::string &BareName) const;

  /// Emits the "Registered Struct Names (Pass 1 Hoist)" section of
  /// ResolverSymbolTable::dump().
  void dumpStructNames(std::ostream &OS) const;

  /// Emits the "Struct/Enum Type Ownership" section of
  /// ResolverSymbolTable::dumpModules().
  void dumpTypeOwnership(std::ostream &OS) const;

private:
  /// Struct names declared in the current file or any transitively-imported
  /// module (hoisted in Pass 1), mapped to their declaration site so a
  /// same-named second declaration can be reported with a "first declared
  /// here" related location. Queried in Pass 2 to validate NamedType field
  /// references without involving the TypeChecker or LLVM.
  std::unordered_map<std::string, ResolverSourceLocation> RegisteredStructs_;

  /// Enums declared in the current file or any transitively-imported module.
  std::unordered_map<std::string, std::shared_ptr<TurfEnumType>> RegisteredEnums_;
  std::unordered_map<std::string, std::shared_ptr<TurfPayloadEnumType>> RegisteredPayloadEnums_;

  /// Parallel to RegisteredEnums_, since TurfEnumType itself carries no
  /// declaration location -- see registerEnumType()'s doc comment.
  std::unordered_map<std::string, ResolverSourceLocation> EnumDeclLocs_;

  /// User-declared `error` types (docs/architecture/errors_and_recover.md),
  /// declared in the current file or any transitively-imported module. Parallel
  /// shape to RegisteredEnums_/EnumDeclLocs_ above.
  std::unordered_map<std::string, std::shared_ptr<TurfUserErrorType>> RegisteredErrorTypes_;
  std::unordered_map<std::string, ResolverSourceLocation> ErrorDeclLocs_;

  /// Which module owns each struct/enum/error name ("" = main file). See
  /// getTypeOwningModule()'s doc comment.
  std::unordered_map<std::string, std::string> TypeOwningModule_;

  /// LEC-002: see markTypeVisibility().
  std::unordered_map<std::string, TypeVisibilityInfo> TypeVisibility_;
};

#endif // RESOLVER_TYPE_REGISTRY_H
