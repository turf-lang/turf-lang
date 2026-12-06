#ifndef TURF_DRIVER_COLOR_OUTPUT_H
#define TURF_DRIVER_COLOR_OUTPUT_H

#include <string>

/// When `turfc` writes colour, decided once per process for stdout and
/// stderr apart (`--color=auto|always|never`, interface 1.16).
///
/// The compiler's text carries ANSI escapes (diagnostics/Colors.h) wherever it
/// is built. Colour is applied or removed at the stream, not at each of those
/// sites: when a stream is not to be coloured, its buffer is wrapped in one
/// that drops every escape sequence, so a pipe, a file, a CI log or a GitHub
/// issue receives plain text.
///
/// `auto` (the default) colours a stream that is a terminal, unless
/// `NO_COLOR` is set to anything non-empty or `TERM` is `dumb`; a non-empty
/// `FORCE_COLOR` or `CLICOLOR_FORCE` other than `0` colours it anyway, for a
/// tool that shows the output in a terminal of its own. `always` and `never`
/// ignore the environment.
namespace ColorOutput {

enum class Mode { Auto, Always, Never };

/// `auto`, `always` or `never`; false for anything else.
bool parseMode(const std::string &Text, Mode &Out);

/// Wraps std::cout and std::cerr as `M` decides. Call once, before anything
/// is printed; a second call re-decides.
void install(Mode M);

/// Whether stderr is coloured (after install()).
bool stderrColored();

} // namespace ColorOutput

#endif // TURF_DRIVER_COLOR_OUTPUT_H
