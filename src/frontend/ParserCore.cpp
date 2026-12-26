/**
 * @file ParserCore.cpp
 * @brief Token stream engine: precedence climbing, ParseType, and the primary-expression dispatcher.
 * @details Part of the recursive-descent parser for TurfLang. The parser is
 *          split by category, mirroring AST.h's ASTExpr/ASTStmt/ASTDecl/
 *          ASTAccess split (see docs/architecture/compiler_pipeline.md).
 *
 * @author a2ys
 * @author AaravTandon24
 * @author Karan
 *
 * @copyright Copyright (c) 2026 TurfLang contributors. Licensed under the
 * Apache License.
 * @version 1.0.0
 * @date 2026-05-25
 */

#include "frontend/Parser.h"
#include "frontend/AST.h"
#include "analysis/Algorithms.h"
#include "sema/Builtins.h"
#include "codegen/Codegen.h"
#include "diagnostics/Errors.h"
#include "frontend/Lexer.h"
#include "diagnostics/SuggestionIndex.h"
#include "resolve/SymbolTable.h"
#include "frontend/ParserInternal.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include <utility>
#include <cstdlib>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The current parser (Parser(), Parser.h). `Idle` is the one with no
// ParserScope live: no lexer, so EOF. A tool that asks for the current token
// or a location outside any parse gets that rather than a dangling pointer.
static ParserState *CurrentParser = nullptr;

ParserState &Parser() {
  static ParserState Idle;
  return CurrentParser ? *CurrentParser : Idle;
}

ParserScope::ParserScope(ParserState &P) : Saved(CurrentParser) {
  CurrentParser = &P;
}

ParserScope::~ParserScope() { CurrentParser = Saved; }

// The current parser's lexer, or an empty one that yields EOF (Lexer.h).
LexerState &Lex() {
  static LexerState Idle;
  LexerState *L = Parser().Lexer;
  return L ? *L : Idle;
}

void resetLexer() {
  ParserState &P = Parser();
  Lex().reset();
  P.BraceDepth = 0;
  P.CurlyDepth = 0;
}

// Forward declaration: ParseBinOpRHS() (below) calls ParseUnary(), which is
// defined later in this file (ParserInternal.h holds the cross-file
// declarations; this one is Core-internal only).
std::unique_ptr<ExprAST> ParseUnary();

// Reads the next token from the Lexer and updates CurTok.
//
// Also maintains BraceDepth (ParserState, Parser.h): consuming '{'/'('/'['
// (i.e. CurTok is one of those RIGHT BEFORE we advance past it) increments
// it, consuming '}'/')'/']' decrements it. This is the single choke point
// every token advance in the entire parser goes through, which is exactly
// why it's the right place for this: it gives SkipToNextTopLevelBoundary()
// an always-accurate nesting depth with zero per-callsite bookkeeping,
// regardless of how deeply a parse failure is nested.
// SY-3 (TDP-2-023): `function` is a spelling of `fn` where a declaration can
// start -- the start of the file, after `;`, `}`, `{` (a top-level `unsafe { }`),
// `)` (an annotation's arguments), `pub`/`public`, `extern`, or an annotation
// name -- and only when a name or `<` follows it (`function main()`,
// `function<T> id(...)`, `extern function malloc(...)`). Everywhere else it is
// an ordinary identifier: `immut function: int = 3;`, a parameter or field
// named `function`, `function(3)`. Function TYPES stay `fn(...)`. The token
// becomes TOK_FN, so every rule `fn` has holds for it; its text is still
// "function" in the source, which the formatter keeps.
static bool mayStartDeclaration(int PrevTok) {
  switch (PrevTok) {
  case 0: case ';': case '}': case '{': case ')':
  case TOK_PUB: case TOK_EXTERN: case TOK_IDENTIFIER: case TOK_CALLER_LOCATION:
    return true;
  default:
    return false;
  }
}

static int contextualKeyword(int PrevTok, int Tok) {
  if (Tok != TOK_IDENTIFIER || Lex().IdentifierStr != "function" ||
      !mayStartDeclaration(PrevTok))
    return Tok;
  const int Next = peekToken(0);
  // `function name` is never an identifier followed by a name, so it is the
  // keyword after any of the tokens above; `function<` is also `function < x`,
  // an expression, which a declaration-start position does not hold.
  if (Next == TOK_IDENTIFIER || (Next == '<' && PrevTok != TOK_IDENTIFIER))
    return TOK_FN;
  return Tok;
}

int getNextToken() {
  ParserState &P = Parser();
  const int Prev = P.CurTok;
  if (P.CurTok == '{' || P.CurTok == '(' || P.CurTok == '[')
    P.BraceDepth++;
  else if ((P.CurTok == '}' || P.CurTok == ')' || P.CurTok == ']') && P.BraceDepth > 0)
    P.BraceDepth--;
  if (P.CurTok == '{')
    P.CurlyDepth++;
  else if (P.CurTok == '}' && P.CurlyDepth > 0)
    P.CurlyDepth--;
  if (!takeLookaheadToken(P.CurTok))
    P.CurTok = gettok(Lex());
  return P.CurTok = contextualKeyword(Prev, P.CurTok);
}

SourceLocation MissingSemicolonLoc() {
  const LexerState &L = Lex();
  if (L.PrevTokEndLine > 0 && L.PrevTokEndCol > 1 && L.CurLoc.Line > L.PrevTokEndLine)
    return SourceLocation{L.PrevTokEndLine, L.PrevTokEndCol, L.CurLoc.Filename,
                          L.PrevTokEndLine, L.PrevTokEndCol + 1};
  return L.CurLoc;
}

SLM::DiagnosticHints MissingSemicolonHints() {
  SLM::DiagnosticHints Hints;
  // Only an unambiguous missing ';': the next token begins a later line (the
  // classic "forgot it at the end of the line"), or closes the block. On the
  // same line anything else could be a missing operator or comma, and a ';'
  // there would validate as a different program than the one meant.
  const bool NextLine = Lex().PrevTokEndLine > 0 && Lex().CurLoc.Line > Lex().PrevTokEndLine;
  if (!NextLine && Parser().CurTok != '}')
    return Hints;
  if (Lex().PrevTokEndLine < 1 || Lex().PrevTokEndCol < 2)
    return Hints;
  // The source must show the previous token ending exactly where the lexer
  // says: text on the line up to that column, and not whitespace just before
  // it. A multi-line token (a string with a raw newline) ends on a line this
  // column does not describe, so it never passes.
  const std::string *Line =
      FixItSourceLine(SourceLocation{Lex().PrevTokEndLine, Lex().PrevTokEndCol, Lex().CurLoc.Filename});
  if (!Line || Lex().PrevTokEndCol > static_cast<int>(Line->size()) + 1 ||
      std::isspace(static_cast<unsigned char>((*Line)[Lex().PrevTokEndCol - 2])))
    return Hints;
  Hints.FixIts.push_back({Lex().PrevTokEndLine, Lex().PrevTokEndCol, Lex().PrevTokEndCol, ";"});
  Hints.FixReason = "Every statement has to end with ';', and this one runs "
                    "straight into what follows it, so the ';' is missing "
                    "right after its last token.";
  return Hints;
}

// Binary operator precedence: '*' > '+'. A constant, like the lexer's
// Keywords; GetTokPrecedence() reads it for every binary expression.
static const std::map<int, int> BinopPrecedence = {
    // Assignment (incl. all compound-assignment forms)
    {'=', 10},
    {TOK_ASSIGN, 10},
    {TOK_PLUS_ASSIGN, 10},
    {TOK_MINUS_ASSIGN, 10},
    {TOK_MUL_ASSIGN, 10},
    {TOK_DIV_ASSIGN, 10},
    {TOK_MOD_ASSIGN, 10},
    {TOK_AND_ASSIGN, 10},
    {TOK_OR_ASSIGN, 10},
    {TOK_XOR_ASSIGN, 10},
    {TOK_LSHIFT_ASSIGN, 10},
    {TOK_RSHIFT_ASSIGN, 10},
    {TOK_POWER_ASSIGN, 10},

    // Cast: just tighter than comparison (31 > 30), so a cast is an operand of
    // a comparison and of `&&`/`||` -- `a < 3 && s to int > 5` is
    // `(a < 3) && ((s to int) > 5)` -- and still of assignment (`y = x to int;`
    // stores the cast value). It stays looser than the bitwise, shift and
    // arithmetic operators, so `1 + 2 to double` is `(1 + 2) to double`.
    {TOK_TO, 31},

    // Logical
    {TOK_OR, 15},  // ||
    {TOK_AND, 20}, // &&

    // Equality
    {TOK_EQ, 25},
    {TOK_NEQ, 25},

    // Relational
    {'<', 30},
    {'>', 30},
    {TOK_LEQ, 30},
    {TOK_GEQ, 30},

    // Bitwise OR
    {'|', 33},

    // Bitwise XOR
    {'^', 35},

    // Bitwise AND
    {'&', 37},

    // Bitwise shifts
    {TOK_LSHIFT, 38},
    {TOK_RSHIFT, 38},

    // Additive
    {'+', 40},
    {'-', 40},

    // Multiplicative
    {'*', 50},
    {'/', 50},
    {'%', 50},

    // Exponentiation (`**`)
    {TOK_POWER, 60},
};


// See Parser.h for the doc comment.
bool IsTopLevelBoundaryToken(int Tok) {
  return Tok == TOK_EOF || Tok == ';' || Tok == TOK_FN || Tok == TOK_STATIC || Tok == TOK_IMMUTABLE || Tok == TOK_STRUCT ||
         Tok == TOK_ENUM || Tok == TOK_MACHINE || Tok == TOK_EXTERN ||
         Tok == TOK_EXPORT || Tok == TOK_PUB ||
         Tok == TOK_OPERATOR || Tok == TOK_ERROR || Tok == TOK_IMPORT ||
         Tok == TOK_UNSAFE;
}

void SkipToNextTopLevelBoundary() {
  // The declaration being skipped failed to parse; its lambdas go with it.
  DiscardHoistedLambdas();
  // Every call site is a top-level per-statement recovery loop (main.cpp's
  // pre-pass/main-pass, the query facade's entry-file loop in
  // AnalysisFacade.cpp), so this runs where nesting should be top level.
  // g_braceDepth can still read wrong there: a failed statement may have
  // opened a '{'/'('/'[' it never closed (e.g. `fn broken(: int {`: the '(' is
  // counted, then the parse fails before any ')'). Left as is, that permanent
  // +1 keeps the do-while below from ever seeing depth 0 again, so it would
  // swallow every remaining top-level declaration up to EOF.
  //
  // The reset is not to 0 but to the CURLY depth, which drops only the stray
  // `(`/`[` imbalance. For an error in a function's own header the two agree
  // (no `{` is open yet). For an error in the BODY (a lambda attempt,
  // `List<int>::default()`, `fn(` where an expression belongs) the body's `{`
  // is still open, and resetting to 0 would stop the skip at the next `;`
  // inside that body: the rest of the body would parse as top-level
  // statements and draw a false "Statements are not allowed outside of a
  // function" ahead of the real error. Keeping the `{` count resynchronises
  // on the function's own closing brace.
  //
  // When the failed construct's brackets are already balanced (e.g.
  // 'operator -(a: Vec2): Vec2 { ... }' rejected for being unary, right after
  // its parameter list), the reset is a no-op and the loop below walks
  // through the untouched '{'...'}' body.
  Parser().BraceDepth = Parser().CurlyDepth;

  if (Parser().CurTok == TOK_EOF) return;

  // If the failed construct already consumed everything through its own
  // natural boundary before rejecting the result (e.g. ParseLetStatement()
  // eats a declaration's trailing ';' as part of building the node, and
  // ParseExportDecl() then rejects the shape of that complete node), CurTok
  // is already on the START of the next legitimate declaration. Forcing a
  // token here would eat that declaration's leading keyword and desync a
  // statement that was never broken (`fn main(): int` would become a bare
  // call `main()` and draw a second, unrelated "Expected ';'").
  if (Parser().BraceDepth == 0 && IsTopLevelBoundaryToken(Parser().CurTok)) return;

  // Otherwise the failed construct left unconsumed text: anywhere from a
  // single bad token (e.g. an unsupported operator symbol, rejected before
  // any '(') to a whole signature and body (e.g. the unary 'operator -'
  // above, with its ': Vec2 { return a; }' tail never parsed). Skip forward,
  // tracking nesting by the `{` count (CurlyDepth, kept by getNextToken()),
  // until back at depth 0 AND on a real boundary. Only braces count: a `(`
  // the failed statement left open (`apply((x) => x + 1, 2);` fails inside
  // `apply(`) is closed by a `)` the skip walks over, and counting it would
  // reach depth 0 inside the function body, at its next `;`. At least one
  // token is always consumed.
  //
  // A lexer error in the skipped text is reported and skipped too: this runs
  // inside a recovery point's catch block, and letting the error propagate
  // would escape that recovery point.
  do {
    try {
      getNextToken();
    } catch (const RecoverUnwind &) {
    }
  } while (Parser().CurTok != TOK_EOF &&
           (Parser().CurlyDepth > 0 || !IsTopLevelBoundaryToken(Parser().CurTok)));

  // Stopped at a top-level boundary, so by definition no `{` is open -- even
  // if the skipped text closed a `(` with a `}` and left the counters
  // disagreeing, which must not leak into the next declaration.
  Parser().BraceDepth = 0;
  Parser().CurlyDepth = 0;
}

void SkipToNextStatement(int BlockDepth, const SourceLocation &StmtStart) {
  auto StartsStatement = [](int Tok) {
    return Tok == TOK_MUTABLE || Tok == TOK_IMMUTABLE || Tok == TOK_IF || Tok == TOK_WHILE ||
           Tok == TOK_FOR || Tok == TOK_DO || Tok == TOK_RETURN || Tok == TOK_COMPARE;
  };
  // At least one token is consumed unless the failed statement already
  // did, so a statement that fails on its first token cannot stop here again.
  bool Moved = Lex().CurLoc.Line != StmtStart.Line || Lex().CurLoc.Col != StmtStart.Col;
  // A lexer error in the skipped text is reported and skipped, never fatal.
  struct RecoverScope {
    bool Saved = g_recoverActive;
    RecoverScope() { g_recoverActive = true; }
    ~RecoverScope() { g_recoverActive = Saved; }
  } Scope;
  while (Parser().CurTok != TOK_EOF && Parser().CurlyDepth >= BlockDepth) {
    if (Parser().CurlyDepth == BlockDepth) {
      if (Parser().CurTok == '}')
        return; // the block's own `}`: ParseBlock() consumes it
      if (Parser().CurTok == ';') {
        try {
          getNextToken();
        } catch (const RecoverUnwind &) {
        }
        return;
      }
      if (Moved && StartsStatement(Parser().CurTok) && Lex().CurLoc.Line > StmtStart.Line)
        return;
    }
    try {
      getNextToken();
    } catch (const RecoverUnwind &) {
    }
    Moved = true;
  }
}

// Returns the priority of the current operator. If it's not an operator (like a
// number), returns -1.
static int GetTokPrecedence() {
  auto It = BinopPrecedence.find(Parser().CurTok);
  if (It == BinopPrecedence.end() || It->second <= 0)
    return -1;
  return It->second;
}

// list<T> declarations have no dedicated parse function: ParseType() already
// produces a GenericType("list", [elemType]) for any `Name<...>` spelling,
// so `list<int> xs = ...;` flows through the exact same declaration path as
// `int x = ...;` -- ParseLetStatement(), the only variable-declaration
// entry point this parser actually calls.

// ParseType: recursively parse a type expression from the token stream.
// Handles primitives, void, generics like list<int>, and arrays like int[5].
// Trailing [N] brackets are consumed here, making array types fully
// first-class. Returns nullptr on failure. `guess` is accepted only while
// ParserState::AllowGuessType is set, and `[N]` reads N as a size parameter
// only if it is in ParserState::SizeParamsInScope.

// `[N]` in a type, with N a size parameter in scope (`fn<T, N: size>`):
// consumes N and returns its name; otherwise consumes nothing and returns "".
static std::string TakeSizeParamDim() {
  if (Parser().CurTok != TOK_IDENTIFIER ||
      std::find(Parser().SizeParamsInScope.begin(), Parser().SizeParamsInScope.end(),
                Lex().IdentifierStr) == Parser().SizeParamsInScope.end())
    return "";
  std::string Name = Lex().IdentifierStr;
  getNextToken();
  return Name;
}

// Wraps Base in one array dimension: a number, `[]` (-1), or a size
// parameter's name.
static TypeReprPtr WrapArrayDim(TypeReprPtr Base, const std::pair<int, std::string> &Dim) {
  SourceLocation Loc = Base->loc();
  return std::make_shared<ArrayTypeRepr>(std::move(Base), Dim.second.empty() ? Dim.first : -1,
                                         Dim.second, std::move(Loc));
}

static TypeReprPtr ParseTrailingArrayDims(TypeReprPtr Base);

// LG-1: if the '<' at CurTok opens a list of type-shaped tokens that closes
// with its '>', the kind of the token after that '>' (0 otherwise), and in
// `SawTypeKeyword` whether the list names a built-in type (`int`, `string`,
// ...), which no operand can be. Only tokens that can appear in a type are
// read, at most a few dozen, and none is consumed (peekToken()).
static int TypeArgListFollower(bool *SawTypeKeyword = nullptr,
                               size_t *FollowerAt = nullptr) {
  constexpr size_t MaxTokens = 64;
  int Depth = 1;
  bool Keyword = false;
  for (size_t I = 0; I < MaxTokens; ++I) {
    // An array size (`int[3]`) is the one place a number appears in a type.
    if (peekToken(I) == TOK_INT_LITERAL && (I == 0 || peekToken(I - 1) != '['))
      return 0;
    switch (peekToken(I)) {
    case '<': ++Depth; break;
    case '>': --Depth; break;
    case TOK_RSHIFT: Depth -= 2; break;
    case TOK_TYPE_INT: case TOK_TYPE_INT32: case TOK_TYPE_DOUBLE:
    case TOK_TYPE_BOOL: case TOK_TYPE_CHAR: case TOK_TYPE_STRING:
    case TOK_TYPE_VOID: case TOK_PTR:
      Keyword = true;
      break;
    case TOK_IDENTIFIER: case TOK_SCOPE: case ',': case '[': case ']':
    case TOK_INT_LITERAL: case '*': case '&': case '?': case '!': case TOK_FN:
    case '(': case ')': case TOK_COLON:
      break;
    default:
      return 0;
    }
    if (Depth == 0) {
      if (SawTypeKeyword)
        *SawTypeKeyword = Keyword;
      if (FollowerAt)
        *FollowerAt = I + 1;
      return peekToken(I + 1);
    }
    if (Depth < 0)
      return 0;
  }
  return 0;
}

// LG-1: does the '<' at CurTok open a type-argument list that closes with
// '>' immediately followed by '::' (`List<int>::default()`)? Anything else
// means the '<' is less-than. Committing is safe because `a < b > ::c` is a
// syntax error with '<' as less-than: '::' cannot begin an operand, so only
// programs rejected before change meaning.
static bool TypeArgsThenScopeAhead() {
  return TypeArgListFollower() == TOK_SCOPE;
}

// LG-7: is the `(` at peekToken(At) an argument list no parenthesised
// operand can be: `()`, or a `,` outside any nested bracket? Turf has no
// tuples, so `less < P > (a, b)` cannot be a comparison.
static bool ParenIsArgumentListAt(size_t At) {
  constexpr size_t MaxTokens = 256;
  if (peekToken(At + 1) == ')')
    return true;
  int Depth = 0;
  for (size_t I = At; I < At + MaxTokens; ++I) {
    switch (peekToken(I)) {
    case '(': case '[': case '{': ++Depth; break;
    case ')': case ']': case '}':
      if (--Depth == 0)
        return false;
      break;
    case ',':
      if (Depth == 1)
        return true;
      break;
    case ';': case TOK_EOF:
      return false;
    default:
      break;
    }
  }
  return false;
}

// A type-argument list, `<T1, T2, ...>`, CurTok at its '<'. Shared by a
// generic type (`List<int>`) and the expression-position spellings
// `List<int>::default()` (LG-1) and `identity::<int>` (LG-2), so all three
// read type arguments the same way. False after reporting an error.
bool ParseTypeArgList(std::vector<TypeReprPtr> &TypeArgs) {
  getNextToken(); // consume '<'
  while (true) {
    TypeReprPtr Arg = ParseType();
    if (!Arg)
      return false;
    TypeArgs.push_back(std::move(Arg));
    if (Parser().CurTok == '>') {
      getNextToken(); // consume '>'
      break;
    }
    // The lexer's maximal munch (INV-LEX-1 -- never special-
    // cased there) fuses adjacent '>'-family characters into one token
    // whenever a nested generic argument list closes with no space
    // (`List<List<int>>` -> TOK_RSHIFT) or the close is immediately
    // followed by '=' (`List<T>=`/`Map<K, List<V>>=` -> TOK_GEQ/
    // TOK_RSHIFT_ASSIGN). The PARSER splits one '>' off such a token
    // here by replacing CurTok with whatever is left over -- crucially,
    // WITHOUT calling getNextToken(), which would ask the lexer for a
    // brand new token and silently skip the leftover instead of handing
    // it to whichever level of nesting (or the ordinary '=' this type
    // annotation is followed by) actually owns it next. `break`ing with
    // the replaced CurTok, rather than looping again, mirrors the real
    // '>' branch just above: this level's own list is closed either way,
    // real or split.
    if (Parser().CurTok == TOK_RSHIFT) {        // '>>' -> '>' then '>'
      Parser().CurTok = '>';
      break;
    }
    if (Parser().CurTok == TOK_RSHIFT_ASSIGN) { // '>>=' -> '>' then '>='
      Parser().CurTok = TOK_GEQ;
      break;
    }
    if (Parser().CurTok == TOK_GEQ) {           // '>=' -> '>' then '=' -- reached
                                        // directly (`List<T>=`) or as the
                                        // second split of a '>>=' above
      Parser().CurTok = TOK_ASSIGN;
      break;
    }
    if (Parser().CurTok != ',') {
      SyntaxError(Lex().CurLoc, ErrCode::MissingComma, "I expected a `>` or a `,` in this generic type.").raise();
      return false;
    }
    getNextToken(); // consume ','
  }
  return true;
}

TypeReprPtr ParseType() {
  // Where this type starts: every TypeRepr built below records it.
  const SourceLocation TypeStart = Lex().CurLoc;
  // Recurses into itself directly (generic type args, `!T` error unions,
  // pointer types) without going back through ParseExpression(), so it needs
  // its OWN recursion guard: a deeply nested `list<list<list<...>>>` would
  // otherwise be unbounded. See ParseRecursionGuard's doc comment in Lexer.h.
  ParseRecursionGuard RecursionGuard;
  if (RecursionGuard.tooDeep()) {
    LogErrorAt(Lex().CurLoc, ErrCode::NestingTooDeep,
               "I cannot parse this type because it is nested too deeply."
               "\n  Hint: Check for an unclosed `<`, `[` or `!`.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  }

  // `!T` -- a fallible/error-union type
  // (docs/architecture/errors_and_recover.md): T on success, or any declared
  // `error` type value on failure. Unambiguous with the unary logical-not
  // operator ('!' desugars to `x != true` -- see ParseUnary()) since that's
  // parsed entirely inside EXPRESSION parsing; ParseType() is only ever
  // called from type positions (return types, parameter types, var-decl
  // annotations, struct/error-variant fields).
  if (Parser().CurTok == '!') {
    getNextToken(); // consume '!'
    TypeReprPtr SuccessType = ParseType();
    if (!SuccessType)
      return nullptr;
    return std::make_shared<ErrorUnionTypeRepr>(std::move(SuccessType), TypeStart);
  }

  // `&T` -- a compiler-guaranteed non-null safe reference -- and `&?T` -- a
  // nullable, NullabilityPass-checked safe reference. Symmetric to the `!T` branch just above: its own
  // leading-token branch, ahead of the primitive/identifier dispatch below,
  // recursing into ParseType() for the pointee. Unambiguous with the binary
  // bitwise-AND operator ('&') and the unary address-of operator (also '&')
  // since both of those are parsed entirely inside EXPRESSION parsing --
  // ParseType() is a wholly separate function only ever called from type
  // positions. The one-token '?' lookahead right after '&' is similarly
  // unambiguous: '?' has no other meaning anywhere in this grammar.
  // `(&N)[2]` -- an array (or `(&N)[]` slice) of references. `&N[2]` is a
  // reference to an array, because `&` takes the whole type after it, so an
  // array of references needs the parentheses. A function type
  // needs them for the same reason: in `fn(int): int[2]` the `[2]` belongs
  // to the return type, so an array of function values is
  // `(fn(int): int)[2]`. Only those two may be parenthesised, and only to
  // put array dimensions after them: every other type takes `[N]` directly.
  if (Parser().CurTok == '(') {
    SourceLocation OpenLoc = Lex().CurLoc;
    getNextToken(); // consume '('
    if (Parser().CurTok != '&' && Parser().CurTok != TOK_FN) {
      SyntaxError(OpenLoc, ErrCode::ExpectedType,
                  "I accept parentheses in a type only around an array of references "
                  "or of functions, as in `(&Node)[4]` or `(fn(int): int)[2]`.",
                  "Write the type without the parentheses, e.g. `int[4]`.")
          .raise();
      return nullptr;
    }
    TypeReprPtr Elem = ParseType();
    if (!Elem)
      return nullptr;
    if (Parser().CurTok != ')') {
      SyntaxError(Lex().CurLoc, ErrCode::UnclosedDelimiter,
                  "I expected a `)` to close the parenthesised type, "
                  "as in `(&Node)[4]` or `(fn(int): int)[2]`.")
          .raise();
      return nullptr;
    }
    getNextToken(); // consume ')'
    if (Parser().CurTok != '[') {
      SyntaxError(OpenLoc, ErrCode::ExpectedType,
                  "I accept parentheses in a type only around an array of references "
                  "or of functions, so I expected a `[` after the `)`.",
                  "Remove the parentheses around a single type and write `" +
                      Elem->spelling() + "`.")
          .raise();
      return nullptr;
    }
    return ParseTrailingArrayDims(std::move(Elem));
  }

  if (Parser().CurTok == '&') {
    getNextToken(); // consume '&'
    bool IsNullable = false;
    if (Parser().CurTok == '?') {
      IsNullable = true;
      getNextToken(); // consume '?'
    }
    TypeReprPtr Pointee = ParseType();
    if (!Pointee)
      return nullptr;
    return std::make_shared<PointerTypeRepr>(IsNullable
                                                 ? PointerTypeRepr::Which::NullableReference
                                                 : PointerTypeRepr::Which::Reference,
                                             std::move(Pointee), TypeStart);
  }

  // Function-value type: fn(T1, T2, ...): RetType -- e.g. the `f` parameter
  // in `fn apply(f: fn(int): int, x: int): int`. Handled as its own branch,
  // before the primitive/identifier dispatch below, since 'fn' is a keyword
  // token (TOK_FN) here, not a TOK_IDENTIFIER -- this can never collide with
  // a top-level `fn name(...)` declaration, which is parsed by
  // ParseFuncDef() at the statement level and never calls ParseType() to
  // consume its own leading 'fn'.
  if (Parser().CurTok == TOK_FN) {
    getNextToken(); // consume 'fn'
    if (Parser().CurTok != '(') {
      SyntaxError(Lex().CurLoc, ErrCode::MissingOpeningDelimiter, "I expected a `(` after `fn` in a function type.").raise();
      return nullptr;
    }
    getNextToken(); // consume '('
    std::vector<TypeReprPtr> ParamTypes;
    if (Parser().CurTok != ')') {
      while (true) {
        TypeReprPtr ParamTy = ParseType();
        if (!ParamTy)
          return nullptr;
        ParamTypes.push_back(std::move(ParamTy));
        if (Parser().CurTok == ',') {
          getNextToken();
          continue;
        }
        break;
      }
    }
    if (Parser().CurTok != ')') {
      SyntaxError(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `)` to close the parameter list of this function type.").raise();
      return nullptr;
    }
    getNextToken(); // consume ')'
    if (Parser().CurTok != TOK_COLON) {
      SyntaxError(Lex().CurLoc, ErrCode::MissingColon, "I expected a `:` before the return type of this function type.").raise();
      return nullptr;
    }
    getNextToken(); // consume ':'
    TypeReprPtr RetType = ParseType();
    if (!RetType)
      return nullptr;
    return std::make_shared<FunctionTypeRepr>(std::move(ParamTypes), std::move(RetType),
                                              TypeStart);
  }

  if (Parser().CurTok != TOK_IDENTIFIER && Parser().CurTok != TOK_TYPE_INT &&
      Parser().CurTok != TOK_TYPE_INT32 &&
      Parser().CurTok != TOK_TYPE_DOUBLE && Parser().CurTok != TOK_TYPE_BOOL &&
      Parser().CurTok != TOK_TYPE_CHAR &&
      Parser().CurTok != TOK_TYPE_STRING && Parser().CurTok != TOK_TYPE_VOID &&
      Parser().CurTok != TOK_PTR && Parser().CurTok != TOK_GUESS) {
    SyntaxError(Lex().CurLoc, ErrCode::ExpectedType, "I expected a type name.").raise();
    return nullptr;
  }

  // A built-in type is never generic, so a '<' after one is the less-than
  // operator: `(s to int) < n` needs no parentheses, `s to int < n` parses
  // the same way.
  const bool IsBuiltinType = Parser().CurTok != TOK_IDENTIFIER;
  std::string BaseName;
  SourceLocation NameLoc = Lex().CurLoc;
  if (Parser().CurTok == TOK_TYPE_INT)
    BaseName = "int";
  else if (Parser().CurTok == TOK_TYPE_INT32)
    BaseName = "int32";
  else if (Parser().CurTok == TOK_TYPE_DOUBLE)
    BaseName = "double";
  else if (Parser().CurTok == TOK_TYPE_BOOL)
    BaseName = "bool";
  else if (Parser().CurTok == TOK_TYPE_CHAR)
    BaseName = "char";
  else if (Parser().CurTok == TOK_TYPE_STRING)
    BaseName = "string";
  else if (Parser().CurTok == TOK_TYPE_VOID)
    BaseName = "void";
  else if (Parser().CurTok == TOK_PTR) {
    // `ptr` is a terminal type — no generics, no arrays (for now)
    getNextToken(); // consume 'ptr'
    return std::make_shared<BuiltinTypeRepr>(BuiltinTypeRepr::Which::Ptr, TypeStart);
  }
  else if (Parser().CurTok == TOK_GUESS) {
    // `guess` is a terminal type-position placeholder (FREEZE.md §6.3)
    // -- never composed with generics/arrays/pointers, exactly like `ptr`
    // above. TypeChecker::visitVarDecl replaces it with the initializer's
    // real type.
    //
    // F-GUESS-3 (FREEZE.md §6.3): inference is for a local variable's
    // initializer only -- never a parameter, return type, struct field, error
    // payload or generic argument, none of which has an initializer. Allowed
    // there, it would surface later and differently per position (a struct
    // field would compile, a parameter would fail at the call). Only the
    // local-declaration parse (ParseLetStatement) sets the flag.
    if (!Parser().AllowGuessType) {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingInitializer,
                 "I cannot infer a type with `guess` here because there is no "
                 "initializer, so I accept `guess` only on a local variable."
                 "\n  Hint: Write the type of a parameter, return type or struct "
                 "field instead, for example `x: int`.",
                 SLM::ErrorCategory::DECLARATION);
      getNextToken(); // consume 'guess' so the caller's recovery starts after it
      return nullptr;
    }
    getNextToken(); // consume 'guess'
    return std::make_shared<BuiltinTypeRepr>(BuiltinTypeRepr::Which::Guess, TypeStart);
  }
  else
    BaseName = Lex().IdentifierStr; // user-defined

  getNextToken(); // consume the type name

  // Module-qualified type: Module::TypeName<Args> (e.g. list::List<int>).
  // BaseName parsed above was actually the module qualifier; re-bind it to
  // the real type name that follows '::', and carry the qualifier forward
  // into the NamedType/GenericType built below. The Resolver validates it
  // (Resolver::validateModuleQualifier(), reached from resolveWritten())
  // after its first pass has registered every module, which cannot be known
  // here while the program is still being parsed.
  std::string ModuleQualifier;
  if (Parser().CurTok == TOK_SCOPE) {
    getNextToken(); // eat '::'
    if (Parser().CurTok != TOK_IDENTIFIER) {
      SyntaxError(Lex().CurLoc, ErrCode::ExpectedType, "I expected a type name after `::`.").raise();
      return nullptr;
    }
    // The qualifier as written may be an alias for a dependency module's
    // identity (ModuleKeyFor(), ParserModule.cpp).
    ModuleQualifier = ModuleKeyFor(BaseName);
    BaseName = Lex().IdentifierStr;
    NameLoc = Lex().CurLoc;
    getNextToken();
  }

  // Check for generic parameter: BaseName<T1, T2, ...>
  if (Parser().CurTok == '<' && !IsBuiltinType) {
    std::vector<TypeReprPtr> TypeArgs;
    if (!ParseTypeArgList(TypeArgs))
      return nullptr;
    // Arrays of generics are rare but allowed: parse trailing [N]
    TypeReprPtr GenBase = std::make_shared<NamedTypeRepr>(
        ModuleQualifier, BaseName, std::move(TypeArgs), TypeStart, NameLoc);
    while (Parser().CurTok == '*') {
      getNextToken();
      GenBase = std::make_shared<PointerTypeRepr>(PointerTypeRepr::Which::Raw, GenBase, TypeStart);
    }
    std::vector<std::pair<int, std::string>> GenArraySizes;
    while (Parser().CurTok == '[') {
      getNextToken();
      int Size = -1;
      std::string SizeName = TakeSizeParamDim();
      if (SizeName.empty() && Parser().CurTok == TOK_INT_LITERAL) {
        // A best-effort (saturating) reading of the literal: an array size
        // is a small positive int in practice, no NumberExprAST node exists
        // for a type-position literal, and the exact-value representability
        // checks apply to literals used as VALUES, not to this compile-time
        // dimension. See ParseNumberExpr (ParserLiteral.cpp) for the
        // exact-value path a value-position literal takes.
        Size = static_cast<int>(strtoll(Lex().NumLitClean.c_str(), nullptr, Lex().NumLitRadix));
        if (Size <= 0) {
          SyntaxError(Lex().CurLoc, ErrCode::InvalidArraySize, "I need an array size greater than 0.",
                    "Write a positive whole number as the array size, as in `int[5]`.").raise();
          return nullptr;
        }
        getNextToken();
      }
      if (Parser().CurTok != ']') {
        SyntaxError(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `]` to close the array size.").raise();
        return nullptr;
      }
      getNextToken();
      GenArraySizes.push_back({Size, SizeName});
    }
    for (auto it = GenArraySizes.rbegin(); it != GenArraySizes.rend(); ++it) {
      GenBase = WrapArrayDim(GenBase, *it);
    }
    return GenBase;
  }

  // Primitive / named type. A keyword followed by `::` is a module
  // qualifier like any other name (ModuleQualifier is set), never the
  // keyword's type.
  TypeReprPtr Base;
  using Which = BuiltinTypeRepr::Which;
  static const std::pair<const char *, Which> Keywords[] = {
      {"int", Which::Int},   {"int32", Which::Int32},   {"double", Which::Double},
      {"bool", Which::Bool}, {"char", Which::Char},     {"string", Which::String},
      {"void", Which::Void}};
  for (const auto &[Word, W] : Keywords)
    if (BaseName == Word)
      Base = std::make_shared<BuiltinTypeRepr>(W, TypeStart);
  if (!Base)
    Base = std::make_shared<NamedTypeRepr>(ModuleQualifier, BaseName,
                                           std::vector<TypeReprPtr>{}, TypeStart, NameLoc);

  while (Parser().CurTok == '*') {
    getNextToken();
    Base = std::make_shared<PointerTypeRepr>(PointerTypeRepr::Which::Raw, Base, TypeStart);
  }

  return ParseTrailingArrayDims(std::move(Base));
}

// The `[N]` / `[]` suffixes after an element type: int[5], int[5][10], and
// int[] (an unsized slice parameter, size -1). Returns Base unchanged when
// none follow.
static TypeReprPtr ParseTrailingArrayDims(TypeReprPtr Base) {
  std::vector<std::pair<int, std::string>> ArraySizes;
  while (Parser().CurTok == '[') {
    getNextToken(); // eat '['
    int Size = -1;
    std::string SizeName = TakeSizeParamDim();
    if (SizeName.empty() && Parser().CurTok == TOK_INT_LITERAL) {
      // See the identical comment on the other array-size site above (this
      // file, `T[N]` in a generic base type) for why the best-effort
      // NumLitClean/NumLitRadix reading is the right choice here too.
      Size = static_cast<int>(strtoll(Lex().NumLitClean.c_str(), nullptr, Lex().NumLitRadix));
      if (Size <= 0) {
        SyntaxError(Lex().CurLoc, ErrCode::InvalidArraySize,
                    "I need an array size greater than 0.",
                    "Write a positive whole number as the array size, as in `int[5]`.")
            .raise();
        return nullptr;
      }
      getNextToken(); // eat the literal
    }
    if (Parser().CurTok != ']') {
      if (Parser().CurTok == TOK_IDENTIFIER)
        SyntaxError(Lex().CurLoc, ErrCode::InvalidArraySize,
                    "I cannot use `" + Lex().IdentifierStr + "` as an array size, which must be a "
                    "positive whole number or a size parameter.",
                    "Write a number, as in `int[5]`. A generic function can take "
                    "the size as a parameter: `fn<T, " + Lex().IdentifierStr +
                        ": size> f(a: T[" + Lex().IdentifierStr + "])`.")
            .raise();
      else
        SyntaxError(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `]` to close the array size, as in `mut arr: int[5];`.")
            .raise();
      return nullptr;
    }
    getNextToken(); // eat ']'
    ArraySizes.push_back({Size, SizeName});
  }
  for (auto it = ArraySizes.rbegin(); it != ArraySizes.rend(); ++it) {
    Base = WrapArrayDim(Base, *it);
  }

  return Base;
}


/**
 * @brief True if @p T is bare 'void', or an array whose (possibly nested)
 *        element type is bare 'void'.
 *
 * 'void' only has a valid meaning as a function's return type -- there is no
 * LLVM representation for a void-typed local variable, struct field, array
 * element, or parameter, and code further down the pipeline (definite-
 * assignment analysis, GetDefaultValue(), LLVM struct-body construction, ...)
 * assumes it never sees one there (`mut x: void;` and `fn f(x: void): void {}`
 * would hang the compiler). Callers use this predicate to reject the mistake
 * at parse time with a normal diagnostic.
 *
 * Deliberately does NOT match 'void*' (a TurfPointerType wrapping VoidType):
 * TurfPointerType::isVoid() is never overridden and always returns false, so
 * the FFI opaque-pointer idiom used throughout lib/std/mem.tr keeps working.
 * Also does not match a function's return type -- callers must only invoke
 * this on types parsed for a variable/field/parameter position, never on the
 * return-type ParseType() call.
 */
bool isDisallowedVoidType(const TypeRepr *T) {
  if (!T)
    return false;
  if (isVoidRepr(T))
    return true;
  if (const auto *A = reprAs<ArrayTypeRepr>(T))
    return isDisallowedVoidType(A->element().get());
  return false;
}


const char *const TurfLambdaExample = "`fn(x: int): int { return x + 1; }`";

void ReportForeignLambda(SourceLocation At, const std::string &Shape) {
  LogErrorAt(At, ErrCode::UnexpectedToken,
             "I cannot read `" + Shape + "` as a function value, because Turf writes a "
             "lambda with `fn`.\n  Hint: Write it as " + std::string(TurfLambdaExample) +
             ": each parameter with its type, then `:` and the return type, then a block.",
             SLM::ErrorCategory::SYNTAX_ERROR);
}

// `->` or `=>` at lookahead position @p N: the arrow of another language's lambda.
static bool lambdaArrowAt(size_t N) {
  const int T = peekToken(N);
  return T == TOK_ARROW || (T == TOK_ASSIGN && peekToken(N + 1) == '>');
}


// ─── DX-7: expressions written another language's way ───────────────────────
//
// A C cast `(int)x` or `int(x)`, `and`/`or`/`not` for `&&`/`||`/`!`, and
// `{1, 2}` for an array: each recognized where the parser would otherwise
// report an unexpected token (the SL-3 corpus kinds `foreign_cast_c`,
// `foreign_cast_call`, `foreign_logic_word`, `foreign_array_brace`,
// docs/development/changes/DX-7.md). Each fix is checked like any other.

namespace {

struct CompilerFixText {
  std::string Text;
};

bool StartsExpression(int Tok) {
  return Tok == TOK_IDENTIFIER || Tok == TOK_NUMBER || Tok == TOK_INT_LITERAL ||
         Tok == TOK_STRING_LITERAL || Tok == TOK_BOOL_LITERAL || Tok == TOK_CHAR_LITERAL ||
         Tok == TOK_SELF || Tok == '(' || Tok == '[' || Tok == '!' || Tok == '-';
}

bool IsCastTypeToken(int Tok) {
  return Tok == TOK_TYPE_INT || Tok == TOK_TYPE_INT32 || Tok == TOK_TYPE_DOUBLE ||
         Tok == TOK_TYPE_BOOL || Tok == TOK_TYPE_CHAR || Tok == TOK_TYPE_STRING;
}

// The index of the bracket that closes the one at Open, on this line only.
size_t MatchingOnLine(const std::string &Line, size_t Open) {
  const char O = Line[Open], C = O == '(' ? ')' : O == '[' ? ']' : '}';
  int Depth = 0;
  bool InString = false;
  for (size_t I = Open; I < Line.size(); ++I) {
    const char Ch = Line[I];
    if (Ch == '"' && (I == 0 || Line[I - 1] != '\\'))
      InString = !InString;
    if (InString)
      continue;
    if (Ch == O)
      ++Depth;
    else if (Ch == C && --Depth == 0)
      return I;
  }
  return std::string::npos;
}

// The word at 1-based Col of Line.
std::string WordAt(const std::string &Line, int Col) {
  size_t B = static_cast<size_t>(Col - 1), E = B;
  while (E < Line.size() && (std::isalnum(static_cast<unsigned char>(Line[E])) || Line[E] == '_'))
    ++E;
  return Line.substr(B, E - B);
}

// `Operand to Type`, replacing [From, To) of Line (0-based, To exclusive),
// in parentheses unless the text is already the whole of a pair of them.
CompilerFixText ToConversion(const std::string &Line, size_t From, size_t To,
                             const std::string &Operand, const std::string &Type) {
  const bool Wrapped = From > 0 && Line[From - 1] == '(' && To < Line.size() && Line[To] == ')';
  return {Wrapped ? Operand + " to " + Type : "(" + Operand + " to " + Type + ")"};
}

} // namespace

// `(int)x`, with CurTok at the `(`. True when it reported.
static bool ReportCStyleCast() {
  if (!IsCastTypeToken(peekToken(0)) || peekToken(1) != ')' || !StartsExpression(peekToken(2)))
    return false;
  const SourceLocation Open = Lex().CurLoc;
  const std::string *Line = FixItSourceLine(Open);
  const std::string Type = Line ? WordAt(*Line, Lex().Lookahead[0].Loc.Col) : "";
  SyntaxError E(Open, ErrCode::CStyleCast,
                "Turf converts a value with `to`, not with a cast in parentheses.",
                "Write the value, then `to` and the type: `x to " + (Type.empty() ? "int" : Type) + "`.");
  E.withLabel("write `to` and the type after the value instead");
  const LexedToken &OperandTok = Lex().Lookahead[2];
  if (Line && !Type.empty() && OperandTok.Loc.Line == Open.Line) {
    const size_t From = static_cast<size_t>(Open.Col - 1);
    size_t OpStart = static_cast<size_t>(OperandTok.Loc.Col - 1), OpEnd = std::string::npos;
    if (OperandTok.Tok == '(') {
      const size_t Close = MatchingOnLine(*Line, OpStart);
      if (Close != std::string::npos)
        OpEnd = Close + 1;
    } else if (OperandTok.Tok != '[' && OperandTok.Tok != '!' && OperandTok.Tok != '-') {
      // One token: what follows it must not continue it (`f(`, `a.b`, `a[`).
      const int After = peekToken(3);
      const LexedToken &Next = Lex().Lookahead[3];
      if (After != '(' && After != '.' && After != '[' && After != TOK_SCOPE) {
        OpEnd = Next.Loc.Line == Open.Line ? static_cast<size_t>(Next.Loc.Col - 1) : Line->size();
        while (OpEnd > OpStart && ((*Line)[OpEnd - 1] == ' ' || (*Line)[OpEnd - 1] == '\t'))
          --OpEnd;
      }
    }
    if (OpEnd != std::string::npos && OpEnd > OpStart) {
      const auto Text = ToConversion(*Line, From, OpEnd, Line->substr(OpStart, OpEnd - OpStart), Type);
      E.withFixIt(Open.Line, Open.Col, static_cast<int>(OpEnd) + 1, Text.Text)
          .withFixReason("`to` converts a value to the type after it.");
    }
  }
  E.raise();
  return true;
}

// `int(x)`, with CurTok at the type. True when it reported.
static bool ReportCallStyleCast() {
  if (peekToken(0) != '(')
    return false;
  const SourceLocation At = Lex().CurLoc;
  const std::string *Line = FixItSourceLine(At);
  if (!Line)
    return false;
  const std::string Type = WordAt(*Line, At.Col);
  SyntaxError E(At, ErrCode::CStyleCast,
                "Turf converts a value with `to`, not by calling the type `" + Type + "`.",
                "Write the value, then `to` and the type: `x to " + Type + "`.");
  E.withLabel("write `to` and the type after the value instead");
  const LexedToken &Paren = Lex().Lookahead[0];
  if (Paren.Loc.Line == At.Line) {
    const size_t OpenIdx = static_cast<size_t>(Paren.Loc.Col - 1);
    const size_t Close = MatchingOnLine(*Line, OpenIdx);
    if (Close != std::string::npos && Close > OpenIdx + 1) {
      const size_t From = static_cast<size_t>(At.Col - 1);
      const auto Text = ToConversion(*Line, From, Close + 1,
                                     Line->substr(OpenIdx + 1, Close - OpenIdx - 1), Type);
      E.withFixIt(At.Line, At.Col, static_cast<int>(Close) + 2, Text.Text)
          .withFixReason("`to` converts a value to the type after it.");
    }
  }
  E.raise();
  return true;
}

// `{1, 2, 3}` where an expression starts, CurTok at the `{`. Turf has no
// expression that begins with `{`. True when it reported.
static bool ReportBraceArray() {
  const SourceLocation At = Lex().CurLoc;
  const std::string *Line = FixItSourceLine(At);
  if (!Line)
    return false;
  const size_t Open = static_cast<size_t>(At.Col - 1);
  const size_t Close = MatchingOnLine(*Line, Open);
  if (Close == std::string::npos || Line->find(';', Open) < Close ||
      Line->find_first_not_of(" \t", Open + 1) == Close)
    return false;
  // Only where a value goes: after `=`, `(`, `,`, `[` or `return`. A `{`
  // after `defer` or a keyword is a misplaced block, not an array.
  size_t Before = Open;
  while (Before > 0 && ((*Line)[Before - 1] == ' ' || (*Line)[Before - 1] == '\t'))
    --Before;
  const bool ValuePlace =
      Before > 0 && (std::string("=(,[").find((*Line)[Before - 1]) != std::string::npos ||
                     (Before >= 6 && Line->compare(Before - 6, 6, "return") == 0));
  if (!ValuePlace)
    return false;
  SyntaxError E(At, ErrCode::BraceArrayLiteral,
                "Turf writes an array with `[` and `]`, not with braces.",
                "Write the elements between `[` and `]`, as in `[1, 2, 3]`.");
  E.withLabel("write `[` here, and `]` at the end");
  E.withFixIt(At.Line, At.Col, At.Col + 1, "[")
      .withFixIt(At.Line, static_cast<int>(Close) + 1, static_cast<int>(Close) + 2, "]")
      .withFixReason("An array literal is written between `[` and `]`.");
  E.raise();
  return true;
}

// `and`/`or` after a complete expression, CurTok at the word. A word never
// follows a complete expression in Turf, so this is the operator. True when
// it reported.
static bool ReportWordOperator() {
  if (Parser().CurTok != TOK_IDENTIFIER)
    return false;
  const std::string Word = Lex().IdentifierStr;
  const char *Symbol = Word == "and" ? "&&" : Word == "or" ? "||" : nullptr;
  if (!Symbol || !StartsExpression(peekToken(0)))
    return false;
  const SourceLocation At = Lex().CurLoc;
  SyntaxError E(At, ErrCode::WordOperator,
                "Turf writes `" + std::string(Symbol) + "` for `" + Word + "`.",
                "Write `" + std::string(Symbol) + "` instead of `" + Word + "`.");
  E.withLabel("write `" + std::string(Symbol) + "` here");
  E.withTokenFixIt(At, Word, Symbol).withFixReason("`" + std::string(Symbol) + "` is Turf's `" + Word + "`.");
  E.raise();
  return true;
}

// Parse Parentheses
static std::unique_ptr<ExprAST> ParseParenExpr() {
  if (ReportCStyleCast())
    return nullptr;
  // `(x) => x + 1`, `(a, b) -> a + b`, `() -> {}`: a parenthesised list
  // followed by an arrow is another language's lambda. Looked for before the
  // parse, so the mistake is one error at the `(`, not a stray `=>`.
  {
    size_t Depth = 0, N = 0;
    for (; N < 64; ++N) {
      const int T = peekToken(N);
      if (T == TOK_EOF || T == ';' || T == '{' || T == '}')
        break;
      if (T == '(') ++Depth;
      if (T == ')') {
        if (Depth == 0) break;
        --Depth;
      }
    }
    if (N < 64 && peekToken(N) == ')' && lambdaArrowAt(N + 1)) {
      const char *Arrow = peekToken(N + 1) == TOK_ARROW ? "->" : "=>";
      ReportForeignLambda(Lex().CurLoc, std::string(N == 0 ? "()" : "(...)") + " " + Arrow + " ...");
      return nullptr;
    }
  }
  const SourceLocation OpenLoc = Lex().CurLoc;
  getNextToken(); // eat '('
  auto V = ParseValue();
  if (!V)
    return nullptr;

  if (Parser().CurTok != ')') {
    ReportUnclosedParen(OpenLoc, "I did not find the `)` that closes this `(`.");
    return nullptr;
  }
  getNextToken(); // eat ')'
  return V;
}


// "Primary" means the basic building blocks: numbers or parentheses.
static std::unique_ptr<ExprAST> ParsePrimaryBase() {
  switch (Parser().CurTok) {
  default:
    if (Parser().CurTok == '{' && ReportBraceArray())
      return nullptr;
    // `|x| x + 1` and `|| 0`: another language's closure bars.
    if (Parser().CurTok == '|' || Parser().CurTok == TOK_OR) {
      ReportForeignLambda(Lex().CurLoc, Parser().CurTok == '|' ? "|x| ..." : "|| ...");
      return nullptr;
    }
    LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
               "I expected an expression here but found an unexpected token."
                       "\n  Hint: Remove the stray token, or write an expression "
                       "there, such as a number, a name or a call like `f(x)`. "
                       "After a complete expression, write an operator such as "
                       "`+` or `==`.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;

  case TOK_SIZEOF: {
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // eat sizeof
    if (Parser().CurTok != '(') {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter, "I expected a `(` after `sizeof`.", SLM::ErrorCategory::SYNTAX_ERROR);
      return nullptr;
    }
    getNextToken(); // eat '('
    SourceLocation TypeLoc = Lex().CurLoc;
    TypeReprPtr Ty = ParseType();
    if (!Ty)
      return nullptr;
    TypeLoc.EndLine = Lex().PrevTokEndLine;
    TypeLoc.EndCol = Lex().PrevTokEndCol;
    if (Parser().CurTok != ')') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `)` to close `sizeof`.", SLM::ErrorCategory::SYNTAX_ERROR);
      return nullptr;
    }
    getNextToken(); // eat ')'
    auto SizeOf = std::make_unique<SizeOfExprAST>(Loc, Ty);
    SizeOf->TypeLoc = TypeLoc;
    return SizeOf;
  }

  case TOK_CALLER_LOCATION: {
    // Bare keyword, no arguments -- see CallerLocationExprAST's own doc
    // comment (ASTExpr.h) for why this is a dedicated node rather than
    // falling through to the identifier/VariableExprAST path TOK_SELF shares
    // below. Legality (must be lexically inside a function declared
    // '@caller_location') is TypeChecker's job (visitCallerLocation()), not
    // checked here.
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // eat 'caller_location'
    return std::make_unique<CallerLocationExprAST>(Loc);
  }

  case TOK_SELF:
  case TOK_IDENTIFIER: {
    // Snapshot the identifier, then advance so CurTok reflects what follows.
    std::string IdName = Lex().IdentifierStr;
    SourceLocation IdLoc = Lex().CurLoc;
    // `lambda x: x + 1` (Python), and `function(x: int): int { ... }` as a
    // value (`function` spells `fn` only where a declaration starts, SY-3):
    // a typed first parameter, or `()` then `:`, tells it from a call to a
    // function the program happens to name `function`.
    if (IdName == "lambda" && (peekToken(0) == TOK_IDENTIFIER || peekToken(0) == TOK_COLON)) {
      ReportForeignLambda(IdLoc, "lambda x: ...");
      return nullptr;
    }
    if (IdName == "function" && peekToken(0) == '(' &&
        ((peekToken(1) == TOK_IDENTIFIER && peekToken(2) == TOK_COLON) ||
         (peekToken(1) == ')' && peekToken(2) == TOK_COLON))) {
      ReportForeignLambda(IdLoc, "function(...)");
      return nullptr;
    }
    getNextToken(); // consume the identifier; CurTok now = next token

    // Struct brace-init (`Identifier '{' ... '}'`) is not valid syntax: a
    // struct is built with `StructName::new(...)`/`StructName::default()`.
    // Best-effort, not authoritative: if `IdName` is a struct type already
    // registered by this point in the (top-to-bottom, live) parse, give a
    // specific hint instead of letting this fall through to a confusing parse
    // error a few tokens later. A forward-declared struct misses this check,
    // which is fine: the ordinary parse failure that follows is still a real,
    // if less specific, diagnostic.
    if (Parser().CurTok == '{' && Symbols() && !Parser().InPatternHeader) {
      // A struct declared earlier in THIS module is registered under its
      // identity (`M::IdName`), not its bare spelling.
      if (auto T = Symbols()->LookupType(
              TypeIdentity::make(CurrentParseModule(), IdName))) {
        if (dynamic_cast<TurfStructType *>(T.get())) {
          LogErrorAt(IdLoc, ErrCode::RemovedSyntax,
                     "`" + IdName + " { ... }` is not valid syntax for "
                             "constructing a struct."
                             "\n  Hint: Write `" + IdName + "::new(...)` if `" +
                             IdName + "` declares a constructor, or `" + IdName +
                             "::default()`.", SLM::ErrorCategory::DECLARATION);
          return nullptr;
        }
      }
    }

    // ── LG-1: Name<Args>::member ─────────────────────────────────────────────
    // `List<int>::default()`: the type arguments of a generic type, written
    // where the type is used, in its type-position spelling. Taken only when
    // the list closes with `>` immediately followed by `::`
    // (TypeArgsThenScopeAhead()); otherwise this '<' is less-than.
    TypeReprPtr LeftType;
    if (Parser().CurTok == '<' && !Parser().InPatternHeader && TypeArgsThenScopeAhead()) {
      std::vector<TypeReprPtr> TypeArgs;
      if (!ParseTypeArgList(TypeArgs))
        return nullptr;
      LeftType = std::make_shared<NamedTypeRepr>("", IdName, std::move(TypeArgs), IdLoc, IdLoc);
    }

    // LG-7: `identity<int>(3)`, a generic function's type arguments without
    // the `::`. A list naming a built-in type cannot be operands of `<` and
    // `>`, and neither can `less<P>(a, b)`, whose `(...)` holds a `,` or
    // nothing, so this is never a comparison; the fix writes the `::`.
    if (!LeftType && Parser().CurTok == '<' && !Parser().InPatternHeader) {
      bool SawTypeKeyword = false;
      size_t ParenAt = 0;
      if (TypeArgListFollower(&SawTypeKeyword, &ParenAt) == '(' &&
          (SawTypeKeyword || ParenIsArgumentListAt(ParenAt))) {
        SyntaxError(Lex().CurLoc, ErrCode::ExpectedKeyword,
                    "I read `" + IdName + "<` as a comparison, but the type arguments of a "
                    "generic function are written after `::`.",
                    "Write `" + IdName + "::<...>(...)`, e.g. `" + IdName +
                        "::<int>(x)`, or leave the type arguments out and let "
                        "the arguments decide them.")
            .withInsertAfterTokenFixIt(IdLoc, IdName, "::")
            .withFixReason("A generic function's type arguments follow '::' "
                           "(`f::<int>(x)`); without it '<' is less-than.")
            .raise();
        return nullptr;
      }
    }

    // ── LG-2: name::<T> ──────────────────────────────────────────────────────
    // `identity::<int>(3)`, `immut g = identity::<int>;`: type arguments for a
    // generic function. `::` followed by `<` begins nothing else.
    if (!LeftType && Parser().CurTok == TOK_SCOPE && peekToken(0) == '<') {
      getNextToken(); // eat '::'
      auto Var = std::make_unique<VariableExprAST>(IdLoc, IdName);
      if (!ParseTypeArgList(Var->TypeArgs))
        return nullptr;
      return Var;
    }

    // ── Scope access: Left::Right ────────────────────────────────────────────
    // Purely syntax-directed: the parser doesn't know whether `IdName` names
    // an enum, a module, or something else -- ScopeAccessKind disambiguation
    // happens entirely in the Resolver (visitScopeAccess / visitFuncCall).
    // Whatever follows this node syntactically (a postfix '(' for a call, a
    // bare reference, etc.) is handled by the postfix-expression machinery.
    if (Parser().CurTok == TOK_SCOPE) {
      getNextToken(); // eat '::'
      if (LeftType) {
        if (Parser().CurTok != TOK_IDENTIFIER) {
          LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a name after `::`.", SLM::ErrorCategory::DECLARATION);
          return nullptr;
        }
        auto Node = std::make_unique<ScopeAccessExprAST>(IdLoc, IdName, IdLoc,
                                                         Lex().IdentifierStr, Lex().CurLoc);
        getNextToken(); // eat the member name
        Node->LeftType = std::move(LeftType);
        return Node;
      }
      if (Parser().CurTok != TOK_IDENTIFIER) {
        LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a name after `::`.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
      std::string RightName = Lex().IdentifierStr;
      SourceLocation RightLoc = Lex().CurLoc;
      getNextToken(); // eat right-hand name

      // If `IdName` is this file's spelling of a dependency module, every
      // consumer below (the ScopeAccessExprAST, including the 3-part
      // `Module::Enum::Variant` chain's qualifier) must see its identity.
      // Only imported module spellings are ever aliased, so an enum or struct
      // name passes through unchanged.
      IdName = ModuleKeyFor(IdName);

      // Same hint as the bare form above, for the qualified
      // `Module::StructName { ... }` spelling -- looked up by the identity
      // the qualifier names (`IdName::RightName` IS that identity when
      // IdName is the owning module).
      if (Parser().CurTok == '{' && Symbols() && !Parser().InPatternHeader) {
        if (auto T = Symbols()->LookupType(
                TypeIdentity::make(IdName, RightName))) {
          if (dynamic_cast<TurfStructType *>(T.get())) {
            LogErrorAt(IdLoc, ErrCode::RemovedSyntax,
                       "`" + IdName + "::" + RightName + " { ... }` is not "
                               "valid syntax for constructing a struct."
                               "\n  Hint: Write `" + IdName + "::" + RightName +
                               "::new(...)` or `" + IdName + "::" + RightName +
                               "::default()`.", SLM::ErrorCategory::DECLARATION);
            return nullptr;
          }
        }
      }

      // LG-1, qualified: `list::List<int>::default()`. Built like the
      // three-name chain below (`Module::Name::member`), with the type
      // arguments on the middle name.
      if (Parser().CurTok == '<' && !Parser().InPatternHeader && TypeArgsThenScopeAhead()) {
        std::vector<TypeReprPtr> TypeArgs;
        if (!ParseTypeArgList(TypeArgs))
          return nullptr;
        getNextToken(); // eat '::' (TypeArgsThenScopeAhead() saw it)
        if (Parser().CurTok != TOK_IDENTIFIER) {
          LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a name after `::`.", SLM::ErrorCategory::DECLARATION);
          return nullptr;
        }
        auto Node = std::make_unique<ScopeAccessExprAST>(
            IdLoc, RightName, RightLoc, Lex().IdentifierStr, Lex().CurLoc,
            /*ModuleQualifier=*/IdName);
        getNextToken(); // eat the member name
        Node->LeftType = std::make_shared<NamedTypeRepr>(IdName, RightName, std::move(TypeArgs),
                                                         IdLoc, RightLoc);
        return Node;
      }

      // LG-2, qualified: `module::f::<T>`.
      if (Parser().CurTok == TOK_SCOPE && peekToken(0) == '<') {
        getNextToken(); // eat '::'
        auto Node = std::make_unique<ScopeAccessExprAST>(IdLoc, IdName, IdLoc,
                                                         RightName, RightLoc);
        if (!ParseTypeArgList(Node->TypeArgs))
          return nullptr;
        return Node;
      }

      // A THIRD name chained on: `IdName::RightName` just parsed was
      // actually `Module::EnumName`, not the enum-and-variant pair itself
      // -- reinterpret it as such and parse the real variant name that
      // follows this second '::'. `Module::func::whatever` (chaining past
      // a module-function-ref) or any other shape is nonsensical and left
      // to the Resolver to reject once it knows IdName isn't an enum's
      // module-qualifying prefix at all.
      if (Parser().CurTok == TOK_SCOPE) {
        getNextToken(); // eat second '::'
        if (Parser().CurTok != TOK_IDENTIFIER) {
          LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a variant name after `::`.", SLM::ErrorCategory::DECLARATION);
          return nullptr;
        }
        std::string VariantName = Lex().IdentifierStr;
        SourceLocation VariantLoc = Lex().CurLoc;
        getNextToken();
        return std::make_unique<ScopeAccessExprAST>(IdLoc, RightName, RightLoc,
                                                     VariantName, VariantLoc,
                                                     /*ModuleQualifier=*/IdName);
      }

      return std::make_unique<ScopeAccessExprAST>(IdLoc, IdName, IdLoc,
                                                   RightName, RightLoc);
    }

    // SY-3: another language's word for `fn` (`func main()`, `def main()`,
    // `fun main()`) followed by the function's name. Without this, `func`
    // and `def` read as a name and the next token as a missing `;` (E102).
    if (IsForeignFunctionWord(IdName) && Parser().CurTok == TOK_IDENTIFIER &&
        !(Symbols() && Symbols()->LookupSymbol(IdName))) {
      TurfError Err(IdLoc,
                    "`" + IdName + "` is not a Turf keyword, and a function "
                    "declaration starts with `fn`.",
                    "Write `fn` instead of `" + IdName + "`.");
      Err.withCode(ErrCode::UnknownKeyword);
      Err.withTokenFixIt(IdLoc, IdName, "fn");
      // DX-7: the rest is a function; read it as one, so its name is
      // declared and its body is not reported again token by token (the
      // recovery would otherwise stop at the body's `return` and report the
      // closing `}`, then every call of the function as unknown).
      Err.report();
      return ParseFuncDef(false, {}, false, IdLoc);
    }

    // DX-7: `not x` for `!x`, unless something named `not` is in scope. `not(`
    // is a call's shape: a function named `not` may be declared further down,
    // where the parser cannot see it yet, so it stays a name.
    if (IdName == "not" && Parser().CurTok != '(' && StartsExpression(Parser().CurTok) &&
        !(Symbols() && Symbols()->LookupSymbol(IdName))) {
      SyntaxError E(IdLoc, ErrCode::WordOperator, "Turf writes `!` for `not`.",
                    "Write `!` instead of `not`, with no space before the value: `!done`.");
      E.withLabel("write `!` here");
      E.withTokenFixIt(IdLoc, "not", "!", TurfError::EatBlanks::After)
          .withFixReason("`!` is Turf's `not`.");
      E.raise();
      return nullptr;
    }

    bool CouldBeKeywordTypo = false;

    // Only flag a typo if this name is NOT already a known variable.
    bool IsKnownVariable = false;
    if (Symbols())
      IsKnownVariable = (Symbols()->LookupSymbol(IdName) != nullptr);
    if (!IsKnownVariable)
      IsKnownVariable = (NamedValues.find(IdName) != NamedValues.end());

    // Do not flag a keyword typo if the token was actually TOK_SELF.
    if (!IsKnownVariable && IdName != "self" && IdName.length() >= 2) {
      CouldBeKeywordTypo = !SuggestionIndex::suggestKeywords(IdName, 1).empty();
    }

    if (CouldBeKeywordTypo) {
      // Heuristic: If this is a keyword typo (like 'iff x'), the next token is
      // usually an identifier, number, or string — things that cannot
      // directly follow a valid variable expression without an operator.
      //
      // '{' is deliberately NOT one of these triggers: `if x < d2 { ... }`
      // would misfire on 'd2' (an ordinary variable one edit away from the
      // keyword 'do'). Unlike an adjacent identifier/number/string, '{' is
      // not unambiguous evidence of a typo: this language has no parens
      // around if/while/for/compare conditions, so "some expression
      // immediately followed by '{'" is also the ordinary shape of every
      // condition's last token right before its block. A typo'd keyword
      // directly followed by '{' (e.g. 'els { ... }') still gets a real,
      // if less specific, diagnostic from whatever this identifier fails to
      // parse as further down.
      if (Parser().CurTok == TOK_IDENTIFIER || Parser().CurTok == TOK_NUMBER ||
          Parser().CurTok == TOK_INT_LITERAL || Parser().CurTok == TOK_STRING_LITERAL) {
        KeywordError(IdLoc, IdName).raise();
        return nullptr;
      }
    }

    auto Base = std::make_unique<VariableExprAST>(IdLoc, IdName);
    return Base;
  }

  case TOK_NUMBER: {
    auto Num = ParseNumberExpr(false);
    // SY-2 (b): a decimal literal followed by `.` is a receiver written
    // without parentheses. A parenthesized one comes through
    // ParseParenExpr() and never reaches here.
    if (Num && Parser().CurTok == '.')
      if (const auto *N = dynamic_cast<const NumberExprAST *>(Num.get()))
        DecimalLiteralReceiverWarning(N->getLoc(), N->getSpelling())
            .withTokenFixIt(N->getLoc(), N->getSpelling(), "(" + N->getSpelling() + ")")
            .withFixDescription("write '(" + N->getSpelling() + ")'")
            .emit();
    return Num;
  }

  case TOK_INT_LITERAL:
    return ParseNumberExpr(true);

  case TOK_BOOL_LITERAL:
    return ParseBoolExpr();

  case TOK_STRING_LITERAL:
    return ParseStringExpr();

  case TOK_CHAR_LITERAL:
    return ParseCharExpr();

  case TOK_NULL:
    return ParseNullExpr();

  case '[': {
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // eat '['
    std::vector<std::unique_ptr<ExprAST>> Elements;
    while (Parser().CurTok != ']' && Parser().CurTok != TOK_EOF) {
      if (auto Val = ParseExpression()) {
        Elements.push_back(std::move(Val));
      } else {
        return nullptr;
      }
      if (Parser().CurTok == ',') {
        getNextToken(); // eat ','
      } else if (Parser().CurTok != ']') {
        LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `,` or a `]` in this array literal.", SLM::ErrorCategory::ARRAY_ERROR);
        return nullptr;
      }
    }
    if (Parser().CurTok != ']') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `]` to close this array literal.", SLM::ErrorCategory::ARRAY_ERROR);
      return nullptr;
    }
    getNextToken(); // eat ']'
    return std::make_unique<ArrayLiteralExprAST>(Loc, std::move(Elements));
  }

  case '(':
    return ParseParenExpr();

  case TOK_IF:
    return ParseIfExpr();

  case TOK_WHILE:
    return ParseWhileExpr();

  case TOK_DO:
    return ParseDoWhileExpr();

  case TOK_FOR:
    return ParseForExpr();

  case TOK_COMPARE:
    return ParseCompareExpr();

  case TOK_UNSAFE:
    return ParseUnsafeExpr();

  case TOK_ELSE: {
    SourceLocation KeywordLoc = Lex().CurLoc;
    std::string IdName = Lex().IdentifierStr;
    getNextToken();
    LogErrorAt(KeywordLoc, ErrCode::UnexpectedToken,
               "I expected an expression here but found the keyword `" + IdName +
                   "`."
                   "\n  Hint: Move `" +
                   IdName +
                   "` to the start of a statement, because it controls the "
                   "flow of a block and is not part of an expression.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }

  case TOK_TYPE_INT:
  case TOK_TYPE_INT32:
  case TOK_TYPE_DOUBLE:
  case TOK_TYPE_STRING:
  case TOK_TYPE_BOOL:
  case TOK_TYPE_CHAR:
    // A primitive type name is only ever valid after `mut x:` / `->`; here it
    // usually means a generic type argument written in EXPRESSION position in
    // a shape LG-1/LG-2 do not read (`List<int>.f()`, `x < int`) -- say how
    // type arguments are written instead of leaving the user to guess from
    // "begin a declaration".
    if (ReportCallStyleCast())
      return nullptr;
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
               "I expected `mutable` or `immutable` to begin a declaration."
               "\n  Hint: To write a generic type argument in an expression, put a "
               "generic struct's before `::` (`List<int>::default()`) and "
               "a generic function's after it (`identity::<int>(x)`).",
               SLM::ErrorCategory::DECLARATION);
    return nullptr;

  case TOK_TYPE_VOID:
    SyntaxError(Lex().CurLoc, ErrCode::VoidTypeNotAllowed, "I accept `void` only as a function return type.")
        .raise();
    return nullptr;

  case TOK_FN:
    // `fn(` is a lambda (F-1 phase 1); `fn name(` and `fn<T> name(` declare.
    if (peekToken(0) == '(')
      return ParseFuncDef(false, {}, /*AsLambda=*/true);
    return ParseFuncDef();

  case TOK_STATIC:
    return ParseStaticPrefixed();

  // SY-5: `immut NAME: T = value;` where a declaration starts is a private
  // module constant. Only the top level reaches here: a block parses its
  // own `mut`/`immut` statements (ParseBlock()).
  case TOK_IMMUTABLE:
    return ParseModuleConstant(Lex().CurLoc, /*IsPublic=*/false, "");

  // A module-level value is a constant; `mut` there is E087, with `immut`
  // as the Fix (checked: a program that then assigns it gets no fix).
  case TOK_MUTABLE: {
    const SourceLocation MutLoc = Lex().CurLoc;
    const std::string *Line = FixItSourceLine(MutLoc);
    std::string Word = "mut";
    if (LineReadsAt(Line, MutLoc.Col, "mutable"))
      Word = "mutable";
    TurfError Err(MutLoc,
                  "I cannot accept `" + Word +
                      "` outside a function, because a module-level variable is a constant.",
                  "Write `immut` for a module constant (`pub immut` to share it), "
                  "or move the variable into the function that changes it.");
    Err.withCode(ErrCode::MisplacedVisibility);
    Err.withLabel("a module-level variable cannot be `" + Word + "`");
    Err.withTokenFixIt(MutLoc, Word, "immut");
    // Past the `mut` first: recovery stops AT a `mut` (main.cpp), so raising
    // on it would find the same token again, forever.
    getNextToken();
    Err.raise();
    return nullptr;
  }

  case TOK_OPERATOR:
    return ParseOperatorDecl();

  case TOK_AT:
    // `@caller_location` and the general `@name(args)` annotations share one
    // entry point; see ParseAnnotatedDecl() in ParserDecl.cpp.
    return ParseAnnotatedDecl();

  case TOK_IMPORT:
    return ParseImport();

  case TOK_STRUCT:
    return ParseStructDecl();

  case TOK_ENUM:
    return ParseEnumDecl();

  case TOK_MACHINE:
    return ParseMachineDecl();

  case TOK_ERROR:
    return ParseErrorDecl();

  case TOK_EXTERN:
    return ParseExternDecl();

  case TOK_EXPORT:
    return ParseExportDecl();

  case TOK_PUB:
    return ParseVisibilityPrefixed();


  case TOK_RETURN:
    return ParseReturnExpr();
  case TOK_BREAK: {
    SourceLocation KeywordLoc = Lex().CurLoc;
    getNextToken();
    return std::make_unique<BreakExprAST>(KeywordLoc);
  }

  case TOK_CONTINUE: {
    SourceLocation KeywordLoc = Lex().CurLoc;
    getNextToken();
    return std::make_unique<ContinueExprAST>(KeywordLoc);
  }

  case TOK_DEFER:
    return ParseDeferStmt();
  }
}


static std::unique_ptr<ExprAST> ParsePrimary() {
  auto Base = ParsePrimaryBase();
  if (!Base)
    return nullptr;
  // A declaration is no value: `fn f(): void { }(...)` is not a call of `f`,
  // and what follows its `}` starts something new. (A lambda reaches here as
  // the name of its hoisted function, so `fn(x: int): int { ... }(2)` calls.)
  if (dynamic_cast<FuncDefExprAST *>(Base.get()) ||
      dynamic_cast<StructDeclExprAST *>(Base.get()) ||
      dynamic_cast<EnumDeclExprAST *>(Base.get()) ||
      dynamic_cast<ErrorDeclExprAST *>(Base.get()) ||
      dynamic_cast<MachineDeclExprAST *>(Base.get()) ||
      dynamic_cast<ExternFuncDeclExprAST *>(Base.get()))
    return Base;
  return ParsePostfixExpression(std::move(Base));
}


// DX-5: the span from `Start` to the end of the token just read.
SourceLocation spanFrom(const SourceLocation &Start) {
  return SourceLocation{Start.Line, Start.Col, Start.Filename,
                        Lex().PrevTokEndLine, Lex().PrevTokEndCol};
}

// This function handles the "Right Hand Side" of an expression.
// ExprPrec: The precedence of the operator strictly to our left.
static std::unique_ptr<ExprAST> ParseBinOpRHS(int ExprPrec,
                                              std::unique_ptr<ExprAST> LHS,
                                              bool StopAtBar = false) {
  while (true) {
    if (ReportWordOperator())
      return nullptr;
    if (StopAtBar && Parser().CurTok == '|')
      return LHS;
    // Look at the next operator
    int TokPrec = GetTokPrecedence();

    // If this is a low-precedence operator (or not an operator at all), then we
    // are done with the current block. Return what we have. Example: If we are
    // parsing "4 * 5 + 1", and we just built "4 * 5", the next op is "+". Since
    // "+" (20) < "*" (40), we stop and return.
    if (TokPrec < ExprPrec)
      return LHS;

    SourceLocation OpLoc = Lex().CurLoc;
    int BinOp = Parser().CurTok;
    getNextToken(); // consume binop

    if (BinOp == TOK_TO) {
      auto CastType = ParseType();
      if (!CastType)
        return nullptr;
      {
        const SourceLocation Start = LHS->getSpan();
        LHS = std::make_unique<CastExprAST>(OpLoc, CastType, std::move(LHS));
        if (Start.Line > 0)
          LHS->setSpan(spanFrom(Start));
      }
      continue;
    }

    // Parse the primary expression after the binary operator
    auto RHS = ParseUnary();
    if (!RHS)
      return nullptr;

    // LOOKAHEAD: Is the *next* operator even stronger?
    int NextPrec = GetTokPrecedence();
    // Right-associative operators: all assignment forms (so `a = b = c`
    // groups as `a = (b = c)`) and exponentiation (so `2 ** 3 ** 2` groups
    // as `2 ** (3 ** 2)` == 512, as in other languages with a `**`
    // operator, not left-associative like `+`/`*`).
    bool isRightAssociative =
        (BinOp == TOK_ASSIGN || BinOp == TOK_PLUS_ASSIGN ||
         BinOp == TOK_MINUS_ASSIGN || BinOp == TOK_MUL_ASSIGN ||
         BinOp == TOK_DIV_ASSIGN || BinOp == TOK_MOD_ASSIGN ||
         BinOp == TOK_AND_ASSIGN || BinOp == TOK_OR_ASSIGN ||
         BinOp == TOK_XOR_ASSIGN || BinOp == TOK_LSHIFT_ASSIGN ||
         BinOp == TOK_RSHIFT_ASSIGN || BinOp == TOK_POWER_ASSIGN ||
         BinOp == TOK_POWER);
    if (TokPrec < NextPrec || (isRightAssociative && TokPrec == NextPrec)) {
      // Recursively parse the high-priority part first
      RHS = ParseBinOpRHS(isRightAssociative ? TokPrec : TokPrec + 1,
                          std::move(RHS), StopAtBar);
      if (!RHS)
        return nullptr;
    }

    // Merge LHS and RHS into a new node, which spans both (DX-5).
    const SourceLocation LHSStart = LHS->getSpan();
    if (BinOp == TOK_ASSIGN) {
      RHS = ParseRangeAfter(std::move(RHS)); // `r = 1..5`
      if (!RHS)
        return nullptr;
      LHS = std::make_unique<AssignmentExprAST>(OpLoc, std::move(LHS),
                                                std::move(RHS));
    } else if (BinOp == TOK_PLUS_ASSIGN || BinOp == TOK_MINUS_ASSIGN ||
               BinOp == TOK_MUL_ASSIGN || BinOp == TOK_DIV_ASSIGN ||
               BinOp == TOK_MOD_ASSIGN || BinOp == TOK_AND_ASSIGN ||
               BinOp == TOK_OR_ASSIGN || BinOp == TOK_XOR_ASSIGN ||
               BinOp == TOK_LSHIFT_ASSIGN || BinOp == TOK_RSHIFT_ASSIGN ||
               BinOp == TOK_POWER_ASSIGN) {
      // Opcode is the plain operator this desugars to, in the same encoding
      // BinaryExprAST uses (raw ASCII for single-char ops, the token enum for
      // multi-char ones) so TypeChecker/Codegen's per-operator switches can
      // be shared instead of needing a second encoding.
      int Op = '+';
      if (BinOp == TOK_MINUS_ASSIGN)
        Op = '-';
      else if (BinOp == TOK_MUL_ASSIGN)
        Op = '*';
      else if (BinOp == TOK_DIV_ASSIGN)
        Op = '/';
      else if (BinOp == TOK_MOD_ASSIGN)
        Op = '%';
      else if (BinOp == TOK_AND_ASSIGN)
        Op = '&';
      else if (BinOp == TOK_OR_ASSIGN)
        Op = '|';
      else if (BinOp == TOK_XOR_ASSIGN)
        Op = '^';
      else if (BinOp == TOK_LSHIFT_ASSIGN)
        Op = TOK_LSHIFT;
      else if (BinOp == TOK_RSHIFT_ASSIGN)
        Op = TOK_RSHIFT;
      else if (BinOp == TOK_POWER_ASSIGN)
        Op = TOK_POWER;

      LHS = std::make_unique<CompoundAssignmentExprAST>(OpLoc, Op, std::move(LHS),
                                                        std::move(RHS));
    } else {
      LHS = std::make_unique<BinaryExprAST>(OpLoc, BinOp, std::move(LHS),
                                            std::move(RHS));
    }
    if (LHSStart.Line > 0)
      LHS->setSpan(spanFrom(LHSStart));
  }
}


std::unique_ptr<ExprAST> ParseRangeAfter(std::unique_ptr<ExprAST> Start) {
  if (!Start || Parser().CurTok != TOK_RANGE)
    return Start;
  const SourceLocation From = Start->getSpan();
  SourceLocation Loc = Lex().CurLoc;
  getNextToken(); // eat '..'
  auto End = ParseExpression();
  if (!End)
    return nullptr;
  std::vector<std::unique_ptr<ExprAST>> Bounds;
  Bounds.push_back(std::move(Start));
  Bounds.push_back(std::move(End));
  auto Range = std::make_unique<FuncCallExprAST>(
      Loc, std::make_unique<ScopeAccessExprAST>(Loc, "array", "range"), std::move(Bounds));
  Range->IsRange = true;
  if (From.Line > 0)
    Range->setSpan(spanFrom(From));
  return Range;
}

std::unique_ptr<ExprAST> ParseValue() { return ParseRangeAfter(ParseExpression()); }

/**
 * @brief Parses an expression from the current token stream.
 *
 * Uses operator precedence parsing to build the correct AST structure for
 * primary expressions combined with binary operators.
 *
 * @return std::unique_ptr<ExprAST> The fully constructed expression AST.
 */
std::unique_ptr<ExprAST> ParseExpression() {
  const bool StopAtBar = std::exchange(Parser().PatternBarPending, false);
  ParseRecursionGuard RecursionGuard;
  if (RecursionGuard.tooDeep()) {
    LogErrorAt(Lex().CurLoc, ErrCode::NestingTooDeep,
               "I cannot parse this expression because it is nested too deeply."
               "\n  Hint: Check for an unclosed `(`, `[` or `{`.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  }

  auto LHS = ParseUnary();
  if (!LHS)
    return nullptr;

  // A declaration is a whole statement, never the left operand of anything:
  // `fn f(): int { return 0; } % 5` must not read the `%` as an operator and
  // pull the NEXT declaration in as its right-hand side (`import test %`
  // would hide `main` and print an error from inside lib/std). ParseImport()
  // is the entry point for imports; this covers the declarations
  // ParseExpression() builds.
  if (dynamic_cast<FuncDefExprAST *>(LHS.get()) ||
      dynamic_cast<StructDeclExprAST *>(LHS.get()) ||
      dynamic_cast<EnumDeclExprAST *>(LHS.get()) ||
      dynamic_cast<ErrorDeclExprAST *>(LHS.get()) ||
      dynamic_cast<MachineDeclExprAST *>(LHS.get()) ||
      dynamic_cast<ExternFuncDeclExprAST *>(LHS.get()) ||
      dynamic_cast<ModuleImportExprAST *>(LHS.get()))
    return LHS;

  LHS = ParseBinOpRHS(0, std::move(LHS), StopAtBar);
  if (!LHS)
    return nullptr;

  if (Parser().CurTok == TOK_GIVE) {
    SourceLocation OpLoc = Lex().CurLoc;
    getNextToken(); // consume 'give'
    auto ThenExpr = ParseExpression();
    if (!ThenExpr)
      return nullptr;
    if (Parser().CurTok != TOK_OTHERWISE) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword, "I expected `otherwise` after the `give` expression of this ternary.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    SourceLocation ElseLoc = Lex().CurLoc;
    getNextToken(); // consume 'otherwise'
    auto ElseExpr = ParseExpression();
    if (!ElseExpr)
      return nullptr;

    std::vector<CondBranch> Branches;
    Branches.push_back({OpLoc, std::move(LHS), std::move(ThenExpr)});
    return std::make_unique<IfExprAST>(std::move(Branches), std::move(ElseExpr), ElseLoc);
  }

  // `<expr> recover ...` -- handles the failure case of a `!T`-typed call
  // expression at the call site (docs/architecture/errors_and_recover.md).
  // Bound to the whole expression parsed so far (same "loosest binding"
  // position as the give/otherwise ternary just above), since `recover`
  // attaches directly to a call expression, not to a sub-term of a larger
  // arithmetic expression.
  if (Parser().CurTok == TOK_RECOVER) {
    SourceLocation RecoverLoc = Lex().CurLoc;
    getNextToken(); // consume 'recover'

    if (Parser().CurTok == TOK_PRODUCE) {
      getNextToken(); // consume 'produce'
      auto ProduceExpr = ParseExpression();
      if (!ProduceExpr)
        return nullptr;
      return std::make_unique<RecoverExprAST>(
          RecoverLoc, std::move(LHS), RecoverKind::Produce,
          std::move(ProduceExpr), "", nullptr);
    }

    if (Parser().CurTok == TOK_RUN) {
      getNextToken(); // consume 'run'
      auto Block = ParseBlock();
      if (!Block)
        return nullptr;
      return std::make_unique<RecoverExprAST>(RecoverLoc, std::move(LHS),
                                              RecoverKind::Run, nullptr, "",
                                              std::move(Block));
    }

    if (Parser().CurTok == TOK_AS) {
      getNextToken(); // consume 'as'
      if (Parser().CurTok != TOK_IDENTIFIER) {
        LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
                   "I expected a name after `recover as` to bind the error."
                           "\n  Hint: Write `recover as err run { ... }`.", SLM::ErrorCategory::CONTROL_FLOW);
        return nullptr;
      }
      std::string BoundName = Lex().IdentifierStr;
      getNextToken(); // consume the bound name

      if (Parser().CurTok != TOK_RUN) {
        LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
                   "I expected `run` after `recover as " + BoundName +
                               "`."
                               "\n  Hint: Write `recover as " +
                               BoundName + " run { ... }`.", SLM::ErrorCategory::CONTROL_FLOW);
        return nullptr;
      }
      getNextToken(); // consume 'run'

      auto Block = ParseBlock();
      if (!Block)
        return nullptr;
      return std::make_unique<RecoverExprAST>(RecoverLoc, std::move(LHS),
                                              RecoverKind::AsRun, nullptr,
                                              BoundName, std::move(Block));
    }

    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
               "I expected `produce`, `run` or `as` after `recover`."
                       "\n  Hint: Write `recover produce value`, "
                       "`recover run { ... }` or "
                       "`recover as err run { ... }`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }

  return LHS;
}


// Parse API
std::unique_ptr<ExprAST> Parse() {
  if (Parser().CurTok == 0)
    getNextToken();

  return ParseExpression();
}


static std::unique_ptr<ExprAST> ParseUnaryImpl();

// A unary expression -- a literal, a name, a call, a postfix chain, a prefix
// operator and its operand -- with the span it was read from (ExprAST::Span).
std::unique_ptr<ExprAST> ParseUnary() {
  const SourceLocation Start = Lex().CurLoc;
  auto E = ParseUnaryImpl();
  if (E && !E->hasSpan() && Start.Line > 0)
    E->setSpan(spanFrom(Start));
  return E;
}

static std::unique_ptr<ExprAST> ParseUnaryImpl() {
  // Recurses into itself directly for chained prefix operators (`!!!!x`,
  // `~~~x`, `---x`) without going back through ParseExpression(), so it
  // needs its OWN recursion guard: otherwise a long run of `!` is that many
  // C++ stack frames deep, an uncatchable stack overflow. See
  // ParseRecursionGuard's doc comment in Lexer.h.
  ParseRecursionGuard RecursionGuard;
  if (RecursionGuard.tooDeep()) {
    LogErrorAt(Lex().CurLoc, ErrCode::NestingTooDeep,
               "I cannot parse this expression because it is nested too deeply."
               "\n  Hint: Remove the extra unary operators from the long chain.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  }

  // `try <expr>` -- error propagation (FREEZE.md §6.18). A prefix
  // operator with `!`/`-`'s precedence, so `try a() + try b()` is
  // `(try a()) + (try b())` and `try x.f(1)` propagates the whole call.
  if (Parser().CurTok == TOK_TRY) {
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // consume 'try'
    auto Operand = ParseUnary();
    if (!Operand)
      return nullptr;
    Parser().FuncUsesTry = true; // see FuncBodyTryScope (ParserInternal.h)
    return std::make_unique<TryExprAST>(Loc, std::move(Operand));
  }

  if (Parser().CurTok == '!') {
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // consume '!'
    auto Operand = ParseUnary();
    if (!Operand)
      return nullptr;
    // Desugar: !x -> x != true
    auto NotExpr = std::make_unique<BinaryExprAST>(
        Loc, TOK_NEQ,
        std::move(Operand),
        std::make_unique<BoolExprAST>(true)
    );
    // Marks this node as compiler-synthesized, not literal user source --
    // see BinaryExprAST::IsDesugaredNot's doc comment (AST.h) for why
    // Lint.cpp needs to tell the two apart.
    NotExpr->IsDesugaredNot = true;
    return NotExpr;
  }

  // Bitwise NOT: ~expr
  if (Parser().CurTok == '~') {
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // consume '~'
    auto Operand = ParseUnary();
    if (!Operand)
      return nullptr;
    return std::make_unique<UnaryExprAST>(Loc, '~', std::move(Operand));
  }
  // Prefix ++/-- build the same PostfixExprAST node the postfix form uses
  // (see its doc comment, ASTExpr.h) with IsPrefix=true. The operand is
  // parsed via ParsePrimary() -- the primary+postfix-chain parse
  // (ParsePostfixExpression(), ParserLiteral.cpp) -- not restricted to a bare
  // identifier, so `++arr[0]`/`++obj.field` parse exactly like `arr[0]++`,
  // returning the NEW value instead of the old one. A non-lvalue operand
  // (`++(a + b)`) is not a parse error: TypeChecker::visitPostfixExpr()
  // (TypeCheckerExpr.cpp) rejects it with InvalidAssignmentTargetError via the
  // isAssignableLValue() check assignment and compound assignment use.
  if (Parser().CurTok == TOK_PLUS_PLUS || Parser().CurTok == TOK_MINUS_MINUS) {
    int OpType = Parser().CurTok;
    SourceLocation Loc = Lex().CurLoc;
    getNextToken();

    auto Operand = ParsePrimary();
    if (!Operand)
      return nullptr;

    char Op = (OpType == TOK_PLUS_PLUS) ? '+' : '-';
    return std::make_unique<PostfixExprAST>(Loc, Op, std::move(Operand),
                                            /*IsPrefix=*/true);
  }

  // Address-of: &expr — takes the address of an lvalue.
  // The lexer already returns '&' as ASCII for a single ampersand;
  // '&&' is tokenised as TOK_AND and never reaches here.
  if (Parser().CurTok == '&') {
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // eat '&'
    auto Operand = ParseUnary();
    if (!Operand)
      return nullptr;
    return std::make_unique<AddressOfExprAST>(Loc, std::move(Operand));
  }

  // If the current token is not an operator that handles unary (like '-' or
  // '+'), then it must be a primary expression.
  if (Parser().CurTok != '-' && Parser().CurTok != '+')
    return ParsePrimary();

  int Opc = Parser().CurTok;
  SourceLocation Loc = Lex().CurLoc;
  getNextToken();

  if (auto Operand = ParseUnary())
    return std::make_unique<UnaryExprAST>(Loc, Opc, std::move(Operand));

  return nullptr;
}

bool IsForeignFunctionWord(const std::string &Word) {
  return Word == "func" || Word == "def" || Word == "fun";
}

bool AtForeignFunctionKeyword() {
  return Parser().CurTok == TOK_IDENTIFIER && IsForeignFunctionWord(Lex().IdentifierStr) &&
         peekToken(0) == TOK_IDENTIFIER &&
         !(Symbols() && Symbols()->LookupSymbol(Lex().IdentifierStr));
}

// DX-7: an unclosed `(` is reported where it opened, which is the bracket
// the writer has to find, with the place the parser gave up as a related
// span. Where that place is a `;` on the same line (`f(a, b;`), the `)`
// goes just before it; the re-check drops the fix when it is the wrong `)`,
// as in `f(g(x);`.
void ReportUnclosedParen(const SourceLocation &OpenLoc, const std::string &Msg) {
  const SourceLocation Stop = Lex().CurLoc;
  SyntaxError E(OpenLoc, ErrCode::UnclosedDelimiter, Msg,
                "Add a `)` where the expression inside this `(` ends.");
  E.withLabel("this `(` is never closed");
  if (Stop.Line > 0)
    E.withRelated(Stop, "I reached this without finding the `)`");
  if (Parser().CurTok == ';' && Stop.Line == OpenLoc.Line)
    E.withFixIt(Stop.Line, Stop.Col, Stop.Col, ")")
        .withFixReason("The expression ends at the `;`, so its `(` closes there.");
  E.raise();
}
