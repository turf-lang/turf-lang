#include "driver/ColorOutput.h"

#include "diagnostics/Colors.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <streambuf>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace ColorOutput {
namespace {

/// Passes everything through to `Inner` except ANSI escape sequences:
/// ESC `[` parameters final-byte (CSI, what Colors.h writes), and a bare
/// ESC with the byte after it.
class StripEscapes : public std::streambuf {
public:
  explicit StripEscapes(std::streambuf *Inner) : Inner_(Inner) {}
  std::streambuf *inner() const { return Inner_; }

protected:
  int_type overflow(int_type Ch) override {
    if (traits_type::eq_int_type(Ch, traits_type::eof()))
      return Inner_->pubsync() == 0 ? traits_type::not_eof(Ch) : traits_type::eof();
    const char C = traits_type::to_char_type(Ch);
    switch (State_) {
    case State::Text:
      if (C == '\033') {
        State_ = State::Escape;
        return Ch;
      }
      return Inner_->sputc(C);
    case State::Escape:
      State_ = C == '[' ? State::Csi : State::Text;
      return Ch;
    case State::Csi:
      // Parameter and intermediate bytes are 0x20-0x3F; the final byte ends it.
      if (static_cast<unsigned char>(C) >= 0x40 && static_cast<unsigned char>(C) <= 0x7E)
        State_ = State::Text;
      return Ch;
    }
    return Ch;
  }
  int sync() override { return Inner_->pubsync(); }

private:
  enum class State { Text, Escape, Csi };
  std::streambuf *Inner_;
  State State_ = State::Text;
};

StripEscapes *g_Out = nullptr;
StripEscapes *g_Err = nullptr;
bool g_ErrColored = false;

bool envSet(const char *Name) {
  const char *V = std::getenv(Name);
  return V && *V;
}

bool isTerminal(bool Stderr) {
#ifdef _WIN32
  return _isatty(_fileno(Stderr ? stderr : stdout));
#else
  return isatty(Stderr ? STDERR_FILENO : STDOUT_FILENO);
#endif
}

bool decide(Mode M, bool Stderr) {
  if (M == Mode::Always)
    return true;
  if (M == Mode::Never)
    return false;
  if (envSet("NO_COLOR"))
    return false;
  for (const char *Force : {"FORCE_COLOR", "CLICOLOR_FORCE"}) {
    const char *V = std::getenv(Force);
    if (V && *V && std::strcmp(V, "0") != 0)
      return true;
  }
  const char *Term = std::getenv("TERM");
  if (Term && std::strcmp(Term, "dumb") == 0)
    return false;
  return isTerminal(Stderr);
}

// Whether the terminal says it draws 256 colours: `COLORTERM` (truecolor,
// 24bit), a `TERM` ending in -256color, or a terminal known to (Windows
// Terminal, VS Code, iTerm2, WezTerm). Anything else gets the 16 colours.
bool has256Colors() {
  if (const char *CT = std::getenv("COLORTERM"))
    if (std::strcmp(CT, "truecolor") == 0 || std::strcmp(CT, "24bit") == 0)
      return true;
  if (const char *T = std::getenv("TERM"))
    if (std::strstr(T, "256color"))
      return true;
  if (envSet("WT_SESSION"))
    return true;
  if (const char *TP = std::getenv("TERM_PROGRAM"))
    for (const char *Known : {"vscode", "iTerm.app", "WezTerm"})
      if (std::strcmp(TP, Known) == 0)
        return true;
  return false;
}

void apply(std::ostream &Stream, StripEscapes *&Wrapper, bool Colored, bool Stderr) {
  // Unwrap a previous decision first.
  if (Wrapper) {
    Stream.rdbuf(Wrapper->inner());
    delete Wrapper;
    Wrapper = nullptr;
  }
  if (!Colored) {
    Wrapper = new StripEscapes(Stream.rdbuf());
    Stream.rdbuf(Wrapper);
    return;
  }
#ifdef _WIN32
  // A console does not interpret the escapes until asked to.
  HANDLE H = GetStdHandle(Stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
  DWORD ConsoleMode = 0;
  if (H != INVALID_HANDLE_VALUE && GetConsoleMode(H, &ConsoleMode))
    SetConsoleMode(H, ConsoleMode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
#else
  (void)Stderr;
#endif
}

} // namespace

bool parseMode(const std::string &Text, Mode &Out) {
  if (Text == "auto") Out = Mode::Auto;
  else if (Text == "always") Out = Mode::Always;
  else if (Text == "never") Out = Mode::Never;
  else return false;
  return true;
}

void install(Mode M) {
  std::cout.flush();
  std::cerr.flush();
  apply(std::cout, g_Out, decide(M, /*Stderr=*/false), /*Stderr=*/false);
  g_ErrColored = decide(M, /*Stderr=*/true);
  apply(std::cerr, g_Err, g_ErrColored, /*Stderr=*/true);
  Colors::useExtendedPalette(g_ErrColored && has256Colors());
}

bool stderrColored() { return g_ErrColored; }

} // namespace ColorOutput
