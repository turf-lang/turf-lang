/**
 * @file ResolverTypeRegistry.cpp
 * @brief Struct/enum/user-error-type registry half of the Resolver's symbol
 *        table (Issue #2), split from the original monolithic
 *        ResolverSymbolTable.cpp -- see
 *        docs/architecture/compiler_pipeline.md.
 *
 * @author a2ys
 * @copyright Copyright (c) 2026 TurfLang contributors.  Apache License.
 */

#include "resolve/ResolverTypeRegistry.h"

#include "sema/Types.h" // TypeIdentity

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>

// INV-TYPE-3 (FDN-003): every registration's key must be exactly the
// TypeIdentity of (ModuleName, bare name). A mismatch means some caller built
// the key from a spelling, or registered a module's type under the main
// file's namespace -- the precise shape of the pre-FDN-003 global-namespace
// bug. Always on (not an assert(): the release build defines NDEBUG, and a
// registry keyed wrongly produces silent wrong-type lookups, not a crash).
static void checkIdentityKey(const std::string &Identity,
                             const std::string &ModuleName, const char *Kind) {
  if (TypeIdentity::owningModule(Identity) == ModuleName)
    return;
  std::fprintf(stderr,
               "Internal compiler error: %s type '%s' registered as owned by "
               "module '%s' (INV-TYPE-3). This is a compiler bug.\n",
               Kind, Identity.c_str(),
               ModuleName.empty() ? "(main file)" : ModuleName.c_str());
  std::abort();
}

std::optional<ResolverSourceLocation>
ResolverTypeRegistry::registerStruct(const std::string &Name,
                                     ResolverSourceLocation Loc,
                                     const std::string &ModuleName) {
  checkIdentityKey(Name, ModuleName, "struct");
  auto It = RegisteredStructs_.find(Name);
  if (It != RegisteredStructs_.end())
    return It->second; // duplicate -- caller raises DuplicateTypeNameError
  RegisteredStructs_.emplace(Name, Loc);
  TypeOwningModule_.emplace(Name, ModuleName);
  return std::nullopt;
}

bool ResolverTypeRegistry::isKnownStruct(const std::string &Name) const {
  return RegisteredStructs_.count(Name) > 0;
}

bool ResolverTypeRegistry::isStructDeclaredAt(const std::string &Name,
                                              ResolverSourceLocation Loc) const {
  auto It = RegisteredStructs_.find(Name);
  return It != RegisteredStructs_.end() && It->second.Line == Loc.Line &&
         It->second.Col == Loc.Col;
}

std::vector<std::string> ResolverTypeRegistry::getAllStructNames() const {
  std::vector<std::string> Names;
  Names.reserve(RegisteredStructs_.size());
  for (const auto &Pair : RegisteredStructs_)
    Names.push_back(Pair.first);
  std::sort(Names.begin(), Names.end());
  return Names;
}

std::string ResolverTypeRegistry::getTypeOwningModule(const std::string &Name) const {
  auto It = TypeOwningModule_.find(Name);
  return It == TypeOwningModule_.end() ? "" : It->second;
}

std::vector<std::string>
ResolverTypeRegistry::getModuleTypeNames(const std::string &ModuleName) const {
  std::vector<std::string> Names;
  for (const auto &Pair : TypeOwningModule_)
    if (Pair.second == ModuleName)
      Names.push_back(TypeIdentity::bareName(Pair.first));
  std::sort(Names.begin(), Names.end());
  return Names;
}

bool ResolverTypeRegistry::isKnownTypeIdentity(const std::string &Identity) const {
  return TypeOwningModule_.count(Identity) > 0;
}

void ResolverTypeRegistry::markTypeVisibility(const std::string &Identity,
                                              TypeVisibilityInfo Info) {
  TypeVisibility_[Identity] = std::move(Info);
}

const ResolverTypeRegistry::TypeVisibilityInfo *
ResolverTypeRegistry::typeVisibility(const std::string &Identity) const {
  auto It = TypeVisibility_.find(Identity);
  return It == TypeVisibility_.end() ? nullptr : &It->second;
}

bool ResolverTypeRegistry::isTypePublic(const std::string &Identity) const {
  auto *Info = typeVisibility(Identity);
  return Info && Info->IsPublic;
}

std::vector<std::string> ResolverTypeRegistry::getModulePublicTypeNames(
    const std::string &ModuleName) const {
  std::vector<std::string> Names;
  for (const auto &Pair : TypeOwningModule_)
    if (Pair.second == ModuleName && isTypePublic(Pair.first))
      Names.push_back(TypeIdentity::bareName(Pair.first));
  std::sort(Names.begin(), Names.end());
  return Names;
}

std::vector<std::string>
ResolverTypeRegistry::identitiesWithBareName(const std::string &BareName) const {
  std::vector<std::string> Ids;
  for (const auto &Pair : TypeOwningModule_)
    if (TypeIdentity::bareName(Pair.first) == BareName)
      Ids.push_back(Pair.first);
  std::sort(Ids.begin(), Ids.end());
  return Ids;
}

std::optional<ResolverSourceLocation>
ResolverTypeRegistry::registerEnumType(const std::string &Name,
                                       ResolverSourceLocation Loc,
                                       std::shared_ptr<TurfEnumType> ET,
                                       const std::string &ModuleName) {
  checkIdentityKey(Name, ModuleName, "enum");
  auto LocIt = EnumDeclLocs_.find(Name);
  if (LocIt != EnumDeclLocs_.end())
    return LocIt->second; // duplicate -- caller raises DuplicateTypeNameError
  EnumDeclLocs_.emplace(Name, Loc);
  RegisteredEnums_[Name] = std::move(ET);
  TypeOwningModule_.emplace(Name, ModuleName);
  return std::nullopt;
}

std::shared_ptr<TurfEnumType> ResolverTypeRegistry::lookupEnumType(const std::string& Name) const {
  auto It = RegisteredEnums_.find(Name);
  if (It != RegisteredEnums_.end()) {
    return It->second;
  }
  return nullptr;
}

std::optional<ResolverSourceLocation>
ResolverTypeRegistry::registerPayloadEnum(const std::string &Name, ResolverSourceLocation Loc,
                                          std::shared_ptr<TurfPayloadEnumType> ET,
                                          const std::string &ModuleName) {
  checkIdentityKey(Name, ModuleName, "enum");
  auto LocIt = EnumDeclLocs_.find(Name);
  if (LocIt != EnumDeclLocs_.end())
    return LocIt->second; // duplicate -- caller raises DuplicateTypeNameError
  EnumDeclLocs_.emplace(Name, Loc);
  RegisteredPayloadEnums_[Name] = std::move(ET);
  TypeOwningModule_.emplace(Name, ModuleName);
  return std::nullopt;
}

bool ResolverTypeRegistry::isEnumDeclaredAt(const std::string &Name,
                                            ResolverSourceLocation Loc) const {
  auto LocIt = EnumDeclLocs_.find(Name);
  return LocIt != EnumDeclLocs_.end() && LocIt->second.Line == Loc.Line &&
         LocIt->second.Col == Loc.Col;
}

bool ResolverTypeRegistry::replacePayloadEnum(const std::string &Name, ResolverSourceLocation Loc,
                                              std::shared_ptr<TurfPayloadEnumType> ET) {
  if (!isEnumDeclaredAt(Name, Loc))
    return false;
  RegisteredPayloadEnums_[Name] = std::move(ET);
  return true;
}

std::shared_ptr<TurfPayloadEnumType>
ResolverTypeRegistry::lookupPayloadEnum(const std::string &Name) const {
  auto It = RegisteredPayloadEnums_.find(Name);
  return It != RegisteredPayloadEnums_.end() ? It->second : nullptr;
}

bool ResolverTypeRegistry::isEnumName(const std::string& Name) const {
  return RegisteredEnums_.count(Name) > 0;
}

std::vector<std::string> ResolverTypeRegistry::getAllEnumNames() const {
  std::vector<std::string> Names;
  Names.reserve(RegisteredEnums_.size());
  for (const auto& Pair : RegisteredEnums_) {
    Names.push_back(Pair.first);
  }
  std::sort(Names.begin(), Names.end());
  return Names;
}

std::optional<ResolverSourceLocation>
ResolverTypeRegistry::registerErrorType(const std::string &Name,
                                        ResolverSourceLocation Loc,
                                        std::shared_ptr<TurfUserErrorType> ET,
                                        const std::string &ModuleName) {
  checkIdentityKey(Name, ModuleName, "error");
  auto LocIt = ErrorDeclLocs_.find(Name);
  if (LocIt != ErrorDeclLocs_.end())
    return LocIt->second; // duplicate -- caller raises DuplicateTypeNameError
  ErrorDeclLocs_.emplace(Name, Loc);
  RegisteredErrorTypes_[Name] = std::move(ET);
  TypeOwningModule_.emplace(Name, ModuleName);
  return std::nullopt;
}

std::shared_ptr<TurfUserErrorType> ResolverTypeRegistry::lookupErrorType(const std::string& Name) const {
  auto It = RegisteredErrorTypes_.find(Name);
  if (It != RegisteredErrorTypes_.end()) {
    return It->second;
  }
  return nullptr;
}

bool ResolverTypeRegistry::replaceErrorType(const std::string &Name,
                                            ResolverSourceLocation Loc,
                                            std::shared_ptr<TurfUserErrorType> ET) {
  auto LocIt = ErrorDeclLocs_.find(Name);
  if (LocIt == ErrorDeclLocs_.end() || LocIt->second.Line != Loc.Line ||
      LocIt->second.Col != Loc.Col)
    return false;
  RegisteredErrorTypes_[Name] = std::move(ET);
  return true;
}

bool ResolverTypeRegistry::isErrorTypeDeclaredAt(const std::string &Name,
                                                 ResolverSourceLocation Loc) const {
  auto LocIt = ErrorDeclLocs_.find(Name);
  return LocIt != ErrorDeclLocs_.end() && LocIt->second.Line == Loc.Line &&
         LocIt->second.Col == Loc.Col;
}

bool ResolverTypeRegistry::isErrorTypeName(const std::string& Name) const {
  return RegisteredErrorTypes_.count(Name) > 0;
}

std::vector<std::string> ResolverTypeRegistry::getAllErrorTypeNames() const {
  std::vector<std::string> Names;
  Names.reserve(RegisteredErrorTypes_.size());
  for (const auto& Pair : RegisteredErrorTypes_) {
    Names.push_back(Pair.first);
  }
  std::sort(Names.begin(), Names.end());
  return Names;
}

void ResolverTypeRegistry::dumpStructNames(std::ostream &OS) const {
  OS << "--- Registered Struct Names (Pass 1 Hoist) ---\n";
  if (RegisteredStructs_.empty()) {
    OS << "  (none)\n";
  } else {
    auto Names = getAllStructNames(); // sorted
    for (const auto &N : Names)
      OS << "  struct " << N << "\n";
  }
}

void ResolverTypeRegistry::dumpTypeOwnership(std::ostream &OS) const {
  OS << "\n--- Struct/Enum Type Ownership ---\n";
  if (TypeOwningModule_.empty()) {
    OS << "  (no struct/enum types registered)\n";
  } else {
    std::map<std::string, std::vector<std::string>> ByModule; // "" = main file
    for (const auto &Pair : TypeOwningModule_)
      ByModule[Pair.second].push_back(Pair.first);
    for (auto &Pair : ByModule)
      std::sort(Pair.second.begin(), Pair.second.end());
    for (const auto &Pair : ByModule) {
      OS << (Pair.first.empty() ? "(main file)" : "Module '" + Pair.first + "'")
         << " declares:\n";
      for (const auto &TypeName : Pair.second) {
        const char *Kind = RegisteredEnums_.count(TypeName) ? "enum" : "struct";
        OS << "    " << Kind << " " << TypeName << "\n";
      }
    }
  }
}
