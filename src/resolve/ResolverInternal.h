#ifndef RESOLVER_INTERNAL_H
#define RESOLVER_INTERNAL_H

// Private, implementation-only forward declarations shared across the 5
// ResolverCore/Expr/Stmt/Decl/Call.cpp files (the split of the original
// monolithic Resolver.cpp -- see docs/architecture/compiler_pipeline.md).
// NOT part of the compiler's public interface (that's Resolver.h) -- these
// are free functions (not Resolver:: methods, which are already all visible
// across files via the class declaration in Resolver.h) that used to be
// `static` in the monolith but are called from more than one of the new
// files, so they need real external linkage now.

#include "frontend/Lexer.h"         // SourceLocation
#include "resolve/ResolverSymbolBase.h" // ResolverSourceLocation
#include "sema/Types.h"         // TurfTypePtr

#include <string>
#include <vector>

// toSourceLocation() used to be declared here too, but it's now a single
// `inline` function shared with the TypeChecker split -- see
// ResolverSymbolBase.h's doc comment (already pulled in transitively via
// ResolverSymbolBase.h below).

#endif
