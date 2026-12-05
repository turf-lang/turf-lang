#ifndef TURF_COLORS_H
#define TURF_COLORS_H

#include <string>

namespace Colors {
// Standard ANSI escape codes for basic colors
const std::string RESET = "\033[0m";
const std::string BLACK = "\033[30m";
const std::string RED = "\033[31m";
const std::string GREEN = "\033[32m";
const std::string YELLOW = "\033[33m";
const std::string BLUE = "\033[34m";
const std::string MAGENTA = "\033[35m";
const std::string CYAN = "\033[36m";
const std::string WHITE = "\033[37m";

// Bright variants
const std::string BRIGHT_BLACK = "\033[90m";
const std::string BRIGHT_RED = "\033[91m";
const std::string BRIGHT_GREEN = "\033[92m";
const std::string BRIGHT_YELLOW = "\033[93m";
const std::string BRIGHT_BLUE = "\033[94m";
const std::string BRIGHT_MAGENTA = "\033[95m";
const std::string BRIGHT_CYAN = "\033[96m";
const std::string BRIGHT_WHITE = "\033[97m";

// Modifiers
const std::string BOLD = "\033[1m";
const std::string UNDERLINE = "\033[4m";

/// The colours a diagnostic is drawn with, by role. The text of a message
/// still carries the plain codes above (BRIGHT_RED for its words, CYAN for a
/// name); printDiag() (Lexer.cpp) maps those onto these roles when it draws.
/// 256 colours where the terminal says it has them, else the 16-colour
/// fallback; ColorOutput::install() decides (driver/ColorOutput.cpp).
struct Palette {
  std::string Error, Warning, Hint, Note, Assist, Name, Gutter;
};

inline Palette makePalette(bool Extended) {
  if (Extended)
    return {"\033[38;5;209m", "\033[38;5;214m", "\033[38;5;114m", "\033[38;5;110m",
            "\033[38;5;147m", "\033[38;5;223m", "\033[38;5;243m"};
  return {BRIGHT_RED, BRIGHT_YELLOW, BRIGHT_GREEN, BRIGHT_BLUE,
          BRIGHT_MAGENTA, BOLD, BRIGHT_BLACK};
}

inline Palette &palette() {
  static Palette P = makePalette(false);
  return P;
}

inline void useExtendedPalette(bool Extended) { palette() = makePalette(Extended); }
} // namespace Colors

#endif // TURF_COLORS_H
