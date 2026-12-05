#pragma once

// How a diagnostic names a struct instantiation. Monomorphize gives a clone a
// symbol-safe name (`A_gen1_B`, instantiatedDeclName()); the user wrote
// `A<B>`. Monomorphize records the pair when it makes the clone, and a
// message that may name a clone reads it back through displayStructName().

#include <string>
#include <unordered_map>

inline std::unordered_map<std::string, std::string> &instantiationDisplayNames() {
  static std::unordered_map<std::string, std::string> Names;
  return Names;
}

inline void recordInstantiationDisplayName(const std::string &Mangled,
                                           const std::string &Display) {
  instantiationDisplayNames()[Mangled] = Display;
}

// The user's spelling of @p Name: `A<B>` for a clone, @p Name itself otherwise.
inline std::string displayStructName(const std::string &Name) {
  auto It = instantiationDisplayNames().find(Name);
  return It == instantiationDisplayNames().end() ? Name : It->second;
}
