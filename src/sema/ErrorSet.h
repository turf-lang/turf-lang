#ifndef TURF_ERROR_SET_H
#define TURF_ERROR_SET_H

/**
 * @file ErrorSet.h
 * @brief The errors a function declares it can fail with (F-15b, #406,
 *        FREEZE.md §6.18 / F-ERR-4): `!Config error { ConfigError, NetError::Timeout }`.
 *
 * @details A null `std::shared_ptr<const ErrorSet>` everywhere means the error
 *          is open: any declared error can arrive, which is what a `!T` with no
 *          list says. The set belongs to the declaration and is no part of the
 *          type `!T`, so a function value and every type comparison ignore it.
 */

#include "sema/Types.h"

#include <memory>
#include <string>
#include <vector>

struct ErrorSet {
  struct Item {
    std::string Type;    ///< the error type's TypeIdentity
    std::string Variant; ///< one variant, or empty for the whole type
  };
  std::vector<Item> Items;

  /// Whether an error of @p Type's @p Variant is listed (an empty @p Variant
  /// asks for the whole type by name, not for all its variants one by one).
  bool lists(const std::string &Type, const std::string &Variant) const {
    for (const Item &I : Items)
      if (I.Type == Type && (I.Variant.empty() || I.Variant == Variant))
        return true;
    return false;
  }

  /// Whether every entry of @p Other is listed.
  bool listsAll(const ErrorSet &Other) const {
    for (const Item &I : Other.Items)
      if (!lists(I.Type, I.Variant))
        return false;
    return true;
  }

  /// `NetError::Timeout`, or `NetError` for a whole type. The module is there
  /// only when the set lists two types of that name.
  std::string shown(const Item &I) const {
    std::string Type = TypeIdentity::bareName(I.Type);
    for (const Item &Other : Items)
      if (Other.Type != I.Type && TypeIdentity::bareName(Other.Type) == Type) {
        Type = I.Type;
        break;
      }
    return Type + (I.Variant.empty() ? "" : "::" + I.Variant);
  }
};

using ErrorSetPtr = std::shared_ptr<const ErrorSet>;

#endif
