/**
 * @file ParserStmt.cpp
 * @brief Control-flow and statement parsers: blocks, if/while/do-while/for, compare, let, return.
 * @details Part of the recursive-descent parser for TurfLang, split from the
 *          original monolithic Parser.cpp by category (mirrors AST.h's
 *          ASTExpr/ASTStmt/ASTDecl/ASTAccess split -- see
 *          docs/architecture/compiler_pipeline.md).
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
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

std::unique_ptr<ExprAST> ParseIfExpr() {
  SourceLocation KeywordLoc = Lex().CurLoc;
  getNextToken(); // eat 'if'

  std::unique_ptr<ExprAST> Cond = ParseExpression();
  if (!Cond)
    return nullptr;

  if (Parser().CurTok != '{') {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter, "I expected a `{` after the `if` condition. To choose between two expressions, use `give ... otherwise ...`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }

  auto Then = ParseBlock();
  if (!Then)
    return nullptr;

  std::vector<CondBranch> Branches;
  Branches.push_back({KeywordLoc, std::move(Cond), std::move(Then)});
  while (Parser().CurTok == TOK_ELSEIF) {
    SourceLocation ElseifLoc = Lex().CurLoc;
    getNextToken(); // eat 'elseif'

    std::unique_ptr<ExprAST> ElseifCond = ParseExpression();
    if (!ElseifCond)
      return nullptr;

    if (Parser().CurTok != '{') {
      LogErrorAt(ElseifLoc, ErrCode::MissingOpeningDelimiter,
                 "I expected a `{` to open the body of this `elseif`."
                            "\n  Hint: Wrap the body of an `elseif` in braces: "
                            "`elseif condition { ... }`.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    auto ElseifBody = ParseBlock();
    if (!ElseifBody)
      return nullptr;

    Branches.push_back(
        {ElseifLoc, std::move(ElseifCond), std::move(ElseifBody)});
  }

  std::unique_ptr<ExprAST> ElseBody = nullptr;
  SourceLocation ElseLoc = {0, 0};

  if (Parser().CurTok == TOK_ELSE) {
    ElseLoc = Lex().CurLoc;
    getNextToken(); // eat 'else'

    if (Parser().CurTok == '{') {
      ElseBody = ParseBlock();
    } else {
      ElseBody = ParseExpression();
    }
    if (!ElseBody)
      return nullptr;
  } else {
    if (Parser().CurTok == TOK_IDENTIFIER) {
      int thresh = std::max(1, (int)Lex().IdentifierStr.length() / 3);
      if (getDamerauLevenshteinDistance(Lex().IdentifierStr, "else") <= thresh ||
          getDamerauLevenshteinDistance(Lex().IdentifierStr, "elseif") <= thresh) {
        KeywordError(Lex().CurLoc, Lex().IdentifierStr).raise();
        return nullptr;
      }
    }
  }

  return std::make_unique<IfExprAST>(std::move(Branches), std::move(ElseBody),
                                     ElseLoc);
}





// ─── DX-7: declarations written another way ──────────────────────────────────
//
// The commonest ways a declaration goes wrong at the start of a statement,
// each recognized before the parser would report "I expected a `;`" or an
// unexpected token: no `mut`/`immut` (`x: int = 5;`), another language's word
// (`let`, `var`, `const`, `val`, `auto`, `let mut`, `x := 5`), and the type
// before the name (`int x = 5;`). Which mistakes are here, and why, is in
// docs/development/changes/DX-7.md (chosen from the SL-3 corpus and
// turf-fuzz's mutation kinds).
//
// Whether a variable is `mut` or `immut` is a reading of what the writer
// meant, so where the mistake does not say, the fix is offered as two
// alternatives. The compiler re-checks each (CompilerFix.h) and shows a fix
// only when exactly one compiles: a variable assigned again later gets `mut`;
// one never assigned again compiles either way, and gets the hint alone.

namespace {

bool IsSimpleTypeToken(int Tok) {
  return Tok == TOK_TYPE_INT || Tok == TOK_TYPE_INT32 || Tok == TOK_TYPE_DOUBLE ||
         Tok == TOK_TYPE_BOOL || Tok == TOK_TYPE_CHAR || Tok == TOK_TYPE_STRING ||
         Tok == TOK_PTR;
}

// The current token's spelling, for a token that is a word.
std::string CurrentWord() {
  if (Parser().CurTok == TOK_IDENTIFIER)
    return Lex().IdentifierStr;
  if (const std::string *Line = FixItSourceLine(Lex().CurLoc)) {
    size_t B = static_cast<size_t>(std::max(Lex().CurLoc.Col, 1) - 1), E = B;
    while (E < Line->size() && (std::isalnum(static_cast<unsigned char>((*Line)[E])) ||
                                (*Line)[E] == '_'))
      ++E;
    return Line->substr(B, E - B);
  }
  return "";
}

// Both readings of a declaration whose `mut`/`immut` the source does not say:
// [From, To) on one line becomes `mut <Rest>` or `immut <Rest>` (the word
// alone for an empty Rest).
void OfferBothModifiers(TurfError &E, int Line, int From, int To, const std::string &Rest) {
  for (const char *Kw : {"mut", "immut"}) {
    SLM::DiagnosticHints::Alternative A;
    A.FixIts.push_back({Line, From, To, Rest.empty() ? std::string(Kw) : std::string(Kw) + " " + Rest});
    A.FixReason = std::string("`") + Kw + "` declares a variable " +
                  (std::string(Kw) == "mut" ? "that is assigned again later."
                                            : "that is never assigned again.");
    E.withFixAlternative(A);
  }
}

} // namespace

// DX-8: a declaration recognized for what it means (`x: int = 5;`,
// `let y = 3;`, `int x = 5;`) declares its name like a written `mut` would,
// so ParseBlock() leaves a parse-failed declaration and a later use of the
// name is not reported as unknown.
static void NoteRecoveredDeclaration(const std::string &Name, const SourceLocation &NameLoc,
                                     const SourceLocation &StmtLoc) {
  Parser().LetNameSet = true;
  Parser().LetName = Name;
  Parser().LetNameLoc = NameLoc;
  Parser().LetLoc = StmtLoc;
  Parser().LetImmutable = false;
}

// `TypeTok Name` where Turf writes `Name: Type`, with CurTok the type. Called
// at a statement's start (`int x = 5;`, no `mut`/`immut` written), after
// `mut`/`immut` (`mut int x = 5;`), and where a parameter or a field begins.
// `What` names the place for the message ("variable", "parameter",
// "field"). Returns true when it reported.
bool ReportTypeBeforeName(const char *What, bool ModifierWritten) { // ParserInternal.h
  const std::string Kind = What;
  // A named type is a word too. Two words in a row are never a parameter
  // (`T x`), so there any word is the type; at a statement's start, only a
  // capitalized one (`Point p`), because Turf's types are and its keywords
  // are not, and `retrun x;` is a misspelled keyword, not a type.
  const bool NamedType =
      Parser().CurTok == TOK_IDENTIFIER && !Lex().IdentifierStr.empty() &&
      (Kind == "parameter" || std::isupper(static_cast<unsigned char>(Lex().IdentifierStr[0])));
  if ((!IsSimpleTypeToken(Parser().CurTok) && !NamedType) || peekToken(0) != TOK_IDENTIFIER)
    return false;
  const int After = peekToken(1);
  // A statement goes on with `=` or `;`; a parameter with `,` or `)`; a field
  // with `,`, `;` or `}`. Anything else is some other mistake.
  const bool Fits = Kind == "parameter" ? (After == ',' || After == ')')
                    : Kind == "field"   ? (After == ',' || After == ';' || After == '}')
                                        : (After == TOK_ASSIGN || After == ';');
  if (!Fits)
    return false;
  const SourceLocation TypeLoc = Lex().CurLoc;
  const std::string Type = CurrentWord();
  const LexedToken &NameTok = Lex().Lookahead[0];
  const std::string Name = NameTok.IdentifierStr;
  if (Type.empty() || NameTok.Loc.Line != TypeLoc.Line)
    return false;
  const int NameEnd = NameTok.Loc.Col + static_cast<int>(Name.size());
  const std::string Written = Name + ": " + Type;
  if (Kind == "variable")
    NoteRecoveredDeclaration(Name, NameTok.Loc, TypeLoc);

  SyntaxError E(TypeLoc, ErrCode::TypeBeforeName,
                "I found the type `" + Type + "` before the " + Kind + " name `" + Name +
                    "`; Turf writes the name first.",
                Kind == "variable" && !ModifierWritten
                    ? "Write `mut " + Written + "` if `" + Name + "` is assigned again later, or `immut " +
                          Written + "` if it never is."
                    : Kind == "variable"
                          ? "Write `" + Written + "`."
                          : "Write each " + Kind + "'s name first, then `:` and its type: `" +
                                Written + "`.");
  E.withLabel("the type goes after the name");
  const std::string Reason = "Turf writes a " + Kind + "'s name, then `:`, then its type.";
  if (Kind == "variable" && !ModifierWritten) {
    OfferBothModifiers(E, TypeLoc.Line, TypeLoc.Col, NameEnd, Written);
  } else if (Kind == "variable") {
    E.withFixIt(TypeLoc.Line, TypeLoc.Col, NameEnd, Written).withFixReason(Reason);
  } else {
    // A parameter list or a struct written this way is usually written this
    // way throughout, and the parser stops at the first: a fix for that one
    // alone would meet the next as a new error on its re-check and never be
    // shown. So the fix rewrites every one in the list (the rest of the
    // parameter list on this line) or in the run of field lines from here.
    static const std::string TypeWord = "(int|int32|double|float|bool|char|string|ptr)";
    if (Kind == "parameter") {
      const std::string *Line = FixItSourceLine(TypeLoc);
      if (!Line)
        return E.raise(), true;
      const size_t From = static_cast<size_t>(TypeLoc.Col - 1);
      const size_t Close = Line->find(')', From);
      if (Close == std::string::npos)
        return E.raise(), true;
      // Any word then a name, up to `,` or `)`: never a Turf parameter.
      static const std::regex Param(
          "\\b([A-Za-z_][A-Za-z0-9_]*)\\s+([A-Za-z_][A-Za-z0-9_]*)(\\s*[,)])");
      const std::string Old = Line->substr(From, Close + 1 - From);
      const std::string New = std::regex_replace(Old, Param, "$2: $1$3");
      E.withFixIt(TypeLoc.Line, TypeLoc.Col, static_cast<int>(Close) + 2, New)
          .withFixReason(Reason);
    } else {
      static const std::regex Field("^(\\s*)((?:pub|public)\\s+)?" + TypeWord +
                                    "\\s+([A-Za-z_][A-Za-z0-9_]*)\\s*([,;]?)\\s*$");
      for (int L = TypeLoc.Line;; ++L) {
        SourceLocation At = TypeLoc;
        At.Line = L;
        const std::string *Line = FixItSourceLine(At);
        std::smatch M;
        if (!Line || !std::regex_match(*Line, M, Field))
          break;
        const std::string Sep = M[5].length() ? "," : "";
        E.withFixIt(L, 1, static_cast<int>(Line->size()) + 1,
                    M[1].str() + M[2].str() + M[4].str() + ": " + M[3].str() + Sep);
      }
      E.withFixReason(Reason + " Fields are separated by `,`.");
    }
  }
  E.raise();
  return true;
}

// A statement that begins like a declaration Turf does not write. Called with
// CurTok at the statement's first token; returns true when it reported.
static bool ReportDeclarationMistake() {
  if (ReportTypeBeforeName("variable", false))
    return true;
  if (Parser().CurTok != TOK_IDENTIFIER)
    return false;
  const SourceLocation At = Lex().CurLoc;
  const std::string Word = Lex().IdentifierStr;

  // `x: int = 5;`: a name and a type, with no `mut`/`immut`. A name followed
  // by `:` begins no Turf statement (Turf has no labels).
  if (peekToken(0) == TOK_COLON && peekToken(1) != TOK_ASSIGN) {
    SyntaxError E(At, ErrCode::MissingDeclarationKeyword,
                  "I found a declaration of `" + Word + "` without `mut` or `immut`.",
                  "Write `mut " + Word + "` if `" + Word + "` is assigned again later, or `immut " +
                      Word + "` if it never is.");
    E.withLabel("`mut` or `immut` goes before this");
    OfferBothModifiers(E, At.Line, At.Col, At.Col + static_cast<int>(Word.size()), Word);
    NoteRecoveredDeclaration(Word, At, At);
    E.raise();
    return true;
  }

  // `x := 5;` (Go): a declaration that does not say which it is.
  if (peekToken(0) == TOK_COLON && peekToken(1) == TOK_ASSIGN) {
    const LexedToken &Colon = Lex().Lookahead[0];
    const LexedToken &Eq = Lex().Lookahead[1];
    SyntaxError E(At, ErrCode::ForeignDeclaration,
                  "Turf does not declare variables with `:=`.",
                  "Write `mut " + Word + " = ...` if `" + Word +
                      "` is assigned again later, or `immut " + Word + " = ...` if it never is.");
    E.withLabel("write `mut` or `immut` here instead");
    if (Colon.Loc.Line == At.Line && Eq.Loc.Line == At.Line && Eq.Loc.Col == Colon.Loc.Col + 1)
      OfferBothModifiers(E, At.Line, At.Col, Eq.Loc.Col + 1, Word + " =");
    NoteRecoveredDeclaration(Word, At, At);
    E.raise();
    return true;
  }

  // `let y: int = 3;`, `var y = 3;`, `let mut y = 3;`: another language's
  // declaration word. Two names in a row begin no Turf statement. Where the
  // word says which one it is, the fix is that one: `var` and `let mut`
  // declare a variable assigned again, `const` and `val` one that never is.
  // `let` and `auto` mean either, depending on the language.
  static const std::map<std::string, std::string> Says = {
      {"var", "mut"}, {"const", "immut"}, {"val", "immut"}, {"let", ""}, {"auto", ""}};
  auto It = Says.find(Word);
  if (It == Says.end())
    return false;
  const int Next = peekToken(0);
  const bool LetMut = Word == "let" && Next == TOK_MUTABLE;
  if (Next != TOK_IDENTIFIER && !LetMut && !IsSimpleTypeToken(Next))
    return false;
  // `const int x = 5;` is two mistakes; the type after the name is the next
  // one reported, once this word is gone.
  const std::string Spelled = LetMut ? "let mut" : Word;
  // `const int x = 5;` is this mistake and the type before the name: one
  // edit mends both, `immut x: int`.
  std::string Rest;
  int RestEnd = 0;
  if (IsSimpleTypeToken(Next) && peekToken(1) == TOK_IDENTIFIER) {
    const LexedToken &TypeTok = Lex().Lookahead[0], &NameTok = Lex().Lookahead[1];
    const std::string *Line = FixItSourceLine(At);
    if (Line && TypeTok.Loc.Line == At.Line && NameTok.Loc.Line == At.Line) {
      size_t B = static_cast<size_t>(TypeTok.Loc.Col - 1), End = B;
      while (End < Line->size() && (std::isalnum(static_cast<unsigned char>((*Line)[End])) ||
                                    (*Line)[End] == '_'))
        ++End;
      Rest = NameTok.IdentifierStr + ": " + Line->substr(B, End - B);
      RestEnd = NameTok.Loc.Col + static_cast<int>(NameTok.IdentifierStr.size());
    }
  }
  SyntaxError E(At, ErrCode::ForeignDeclaration,
                "Turf does not declare variables with `" + Spelled + "`.",
                "Write `mut` for a variable that is assigned again later, or `immut` for one "
                "that never is, as in `mut count = 0;` or `immut limit: int = 3;`.");
  E.withLabel("write `mut` or `immut` here instead");
  if (LetMut) {
    const LexedToken &Mut = Lex().Lookahead[0];
    if (Mut.Loc.Line == At.Line)
      E.withFixIt(At.Line, At.Col, Mut.Loc.Col, "")
          .withFixReason("`mut` alone declares a variable that is assigned again.");
  } else if (!Rest.empty()) {
    if (It->second.empty())
      OfferBothModifiers(E, At.Line, At.Col, RestEnd, Rest);
    else
      E.withFixIt(At.Line, At.Col, RestEnd, It->second + " " + Rest)
          .withFixReason("Turf declares a variable with `" + It->second +
                         "`, then its name, `:` and its type.");
  } else if (!It->second.empty()) {
    E.withTokenFixIt(At, Word, It->second)
        .withFixReason("Turf declares a variable that is " +
                       std::string(It->second == "mut" ? "assigned again" : "never assigned again") +
                       " with `" + It->second + "`.");
  } else {
    OfferBothModifiers(E, At.Line, At.Col, At.Col + static_cast<int>(Word.size()), "");
  }
  // The declared name: right after the word, or after `mut` / a type.
  if (Next == TOK_IDENTIFIER)
    NoteRecoveredDeclaration(Lex().Lookahead[0].IdentifierStr, Lex().Lookahead[0].Loc, At);
  else if (peekToken(1) == TOK_IDENTIFIER)
    NoteRecoveredDeclaration(Lex().Lookahead[1].IdentifierStr, Lex().Lookahead[1].Loc, At);
  E.raise();
  return true;
}

// DX-7: the block whose `}` is missing. The parser only notices at the end
// of the file, against the outermost block still open (usually the
// function's), because an inner block took the `}` meant for an outer one.
// The source's indentation says which: going down from the outer block's
// line, every `{` that ends a line opens a block and every line that starts
// with `}` closes the innermost one, and the first `}` indented differently
// from the line that opened what it closes most likely belongs further out,
// so the block it closed is the one left open. With no such `}`, the outer
// block is the one reported.
static void ReportUnclosedBlock(const SourceLocation &OuterBrace) {
  SourceLocation Open = OuterBrace;
  SourceLocation Stray{}; // Line 0: no stray `}` found
  auto IndentOf = [](const std::string &L) {
    size_t I = 0;
    while (I < L.size() && (L[I] == ' ' || L[I] == '\t'))
      ++I;
    return I;
  };
  struct Opener {
    size_t Indent;
    SourceLocation Brace;
  };
  std::vector<Opener> Stack;
  for (int N = OuterBrace.Line;; ++N) {
    SourceLocation At = OuterBrace;
    At.Line = N;
    At.Col = 1;
    const std::string *Line = FixItSourceLine(At);
    if (!Line)
      break;
    const size_t Indent = IndentOf(*Line);
    std::string Text = *Line;
    if (const size_t C = Text.find("//"); C != std::string::npos)
      Text.erase(C);
    while (!Text.empty() && (Text.back() == ' ' || Text.back() == '\t' || Text.back() == '\r'))
      Text.pop_back();
    const bool Closes = Indent < Text.size() && Text[Indent] == '}';
    if (Closes && !Stack.empty()) {
      const Opener Top = Stack.back();
      Stack.pop_back();
      if (Top.Indent != Indent) {
        Open = Top.Brace;
        Stray = At;
        Stray.Col = static_cast<int>(Indent) + 1;
        break;
      }
    }
    if (!Text.empty() && Text.back() == '{') {
      SourceLocation Brace = At;
      Brace.Col = static_cast<int>(Text.size());
      Stack.push_back({Indent, Brace});
    }
  }
  SyntaxError E(Open, ErrCode::UnclosedDelimiter, "I did not find the `}` that closes this block.",
                "Add a `}` where this block ends.");
  E.withLabel("this `{` is never closed");
  if (Stray.Line > 0)
    E.withRelated(Stray, "this `}` is indented like an outer block");
  E.raise();
}

// DX-7: `fn f() -> int`, CurTok at the `->` where the return type's `:`
// goes. True when it reported.
bool ReportArrowReturnType() { // ParserInternal.h
  if (Parser().CurTok != TOK_ARROW)
    return false;
  const SourceLocation At = Lex().CurLoc;
  SyntaxError E(At, ErrCode::ArrowReturnType,
                "Turf writes a function's return type after `:`, not `->`.",
                "Write `): int` instead of `) -> int`.");
  E.withLabel("write `:` here");
  if (const std::string *Line = FixItSourceLine(At);
      Line && At.Col >= 1 && Line->compare(At.Col - 1, 2, "->") == 0) {
    // `) -> int` becomes `): int`: the blanks before the arrow go with it.
    size_t From = static_cast<size_t>(At.Col - 1);
    while (From > 0 && ((*Line)[From - 1] == ' ' || (*Line)[From - 1] == '\t'))
      --From;
    E.withFixIt(At.Line, static_cast<int>(From) + 1, At.Col + 2, ":")
        .withFixReason("A return type follows the parameter list after `:`.");
  }
  E.raise();
  return true;
}

std::unique_ptr<ExprAST> ParseBlock() {
  ParseRecursionGuard RecursionGuard;
  if (RecursionGuard.tooDeep()) {
    LogErrorAt(Lex().CurLoc, ErrCode::NestingTooDeep,
               "I cannot parse this block because it is nested too deeply."
               "\n  Hint: Check for an unclosed `{`.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  }

  if (Parser().CurTok != '{') {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter, "I expected a `{` to open a block.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  }

  SourceLocation OpenBraceLoc = Lex().CurLoc;
  getNextToken();
  std::vector<std::unique_ptr<ExprAST>> Exprs;
  bool LostStatement = false; // DX-8: a statement failed to parse
  bool ClosedByLostStatement = false;
  // The block's own `{` depth: SkipToNextStatement() stays at it.
  const int BlockDepth = Parser().CurlyDepth;

  // One statement; false when it failed to parse (the error is reported).
  auto ParseStatement = [&]() -> bool {
    if (Parser().CurTok == TOK_MUTABLE || Parser().CurTok == TOK_IMMUTABLE) {
      auto Expr = ParseLetStatement(Parser().CurTok == TOK_IMMUTABLE);
      if (!Expr) return false;
      Exprs.push_back(std::move(Expr));
      return true;
    }
    if (Parser().CurTok == TOK_EXPORT) {
      // `export` grammatically parses in any statement position (the
      // top-level-only rule is enforced semantically by the Resolver, via
      // FunctionNestingDepth_ -- see ExportOutsideTopLevelError), so a block
      // must still be able to parse one syntactically, even though it will
      // always be rejected downstream here. Needs its own branch (not the
      // generic ParseExpression() fallback below) for the same reason
      // TOK_MUTABLE/TOK_IMMUTABLE do: ParseExportDecl() -> ParseLetStatement()
      // already consumes the statement's trailing ';' itself, so the
      // fallback's OWN `if (CurTok != ';') error` check would immediately
      // misfire against the token that follows (already past the ';').
      auto Expr = ParseExportDecl();
      if (!Expr) return false;
      Exprs.push_back(std::move(Expr));
      return true;
    }
    if (Parser().CurTok == TOK_EXTERN) {
      // LANG-004 item 3: `extern fn` may now appear inside a function body,
      // not just at file scope. Needs its own branch for the same reason
      // TOK_EXPORT does just above -- ParseExternDecl() already consumes
      // the declaration's trailing ';' itself, so falling through to the
      // generic ParseExpression() path below would hit its `if (CurTok !=
      // ';') error` check against whatever token comes AFTER the one
      // ParseExternDecl() already consumed, misreporting the failure at
      // the following statement instead of anywhere near the real
      // `extern fn` line.
      auto Expr = ParseExternDecl();
      if (!Expr) return false;
      Exprs.push_back(std::move(Expr));
      return true;
    }
    if (Parser().CurTok == TOK_IF || Parser().CurTok == TOK_WHILE || Parser().CurTok == TOK_DO || Parser().CurTok == TOK_FOR ||
        Parser().CurTok == TOK_FN || Parser().CurTok == TOK_STATIC || Parser().CurTok == TOK_STRUCT || Parser().CurTok == TOK_ENUM || Parser().CurTok == TOK_MACHINE ||
        Parser().CurTok == TOK_COMPARE || Parser().CurTok == TOK_ERROR || Parser().CurTok == TOK_UNSAFE ||
        Parser().CurTok == TOK_PUB || Parser().CurTok == TOK_AT) {
      // TOK_AT: `@name(args)` before a nested `extern fn` (or `fn`). Like
      // `pub`, it ends in a declaration that has already consumed its own
      // ';' (an extern) or needs none (a fn), so no ';' is expected here.
      auto Expr = ParseExpression();
      if (!Expr) return false;
      if (Parser().CurTok == ';') {
        LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken, "I did not expect a `;` here.", SLM::ErrorCategory::SYNTAX_ERROR);
        return false;
      }
      Exprs.push_back(std::move(Expr));
      return true;
    }

    if (ReportDeclarationMistake())
      return false;

    std::string PossibleKeyword = "";
    // A name followed by `::`, `.`, `[` or `=` is used as one
    // (`io::printline(...)`), so it is no misspelled keyword. A `(` is not
    // a sign either way: `iff (x > 5)` is a misspelled `if`.
    bool UsedAsName = false;
    if (Parser().CurTok == TOK_IDENTIFIER) {
      PossibleKeyword = Lex().IdentifierStr;
      const int Next = peekToken(0);
      UsedAsName = Next == TOK_SCOPE || Next == '.' || Next == '[' || Next == TOK_ASSIGN;
    }

    auto Expr = ParseExpression();
    if (!Expr) return false;
    if (Parser().CurTok != ';') {
      std::string Hint = "";
      if (!PossibleKeyword.empty() && !UsedAsName) {
        static const std::vector<std::string> Keywords = {
            "if", "while", "for", "mutable", "immutable", "mut", "immut", 
            "return", "compare", "do", "fn", "struct", "enum"};
        for (const auto &KW : Keywords) {
          int MaxDist = KW.length() <= 3 ? 1 : 2;
          if (getDamerauLevenshteinDistance(PossibleKeyword, KW) <= MaxDist) {
            Hint = "\n  Hint: Replace `" + PossibleKeyword + "` with `" +
                   KW + "` if you meant the keyword.";
            break;
          }
        }
      }
      // The keyword hint above looks at the statement's first word, which is
      // any identifier within a typo's distance of a keyword (`io::printline(..)`
      // trips it for `if`/`do`), so it does not make "the ';' is missing" a
      // guess: a statement that really starts with a misspelled keyword is an
      // unresolved name once the ';' is in, and the sandbox rejects that.
      LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this statement." + Hint, SLM::ErrorCategory::SYNTAX_ERROR,
                 MissingSemicolonHints());
      return false;
    }
    getNextToken(); // eat ';'
    Exprs.push_back(std::move(Expr));
    return true;
  };

  while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
    if (Parser().CurTok == ';') {
      getNextToken();
      continue;
    }
    if (!Parser().RecoverStatements) {
      if (!ParseStatement())
        return nullptr;
      continue;
    }
    // DX-8: a statement that fails to parse is reported and skipped, and the
    // block goes on at the next one.
    const SourceLocation StmtStart = Lex().CurLoc;
    Parser().LetNameSet = false;
    bool Ok = false;
    const bool SavedRecoverActive = g_recoverActive;
    g_recoverActive = true;
    try {
      Ok = ParseStatement();
    } catch (const RecoverUnwind &) {
      Ok = false;
    }
    g_recoverActive = SavedRecoverActive;
    if (Ok)
      continue;
    LostStatement = true;
    // A `mut`/`immut` that failed after its name still declares it.
    if (Parser().LetNameSet) {
      auto Placeholder = std::make_unique<VarDeclExprAST>(
          Parser().LetLoc, Parser().LetName, Parser().LetNameLoc,
          std::make_shared<BuiltinTypeRepr>(BuiltinTypeRepr::Which::Guess, SourceLocation{0, 0}),
          nullptr,
          Parser().LetImmutable, /*HasExplicitInit=*/false);
      Placeholder->setParseFailed();
      Exprs.push_back(std::move(Placeholder));
    }
    Parser().LetNameSet = false;
    SkipToNextStatement(BlockDepth, StmtStart);
    // The failed statement took the block's own `}` with it: the block is
    // over, and there is no token of it left to skip to.
    if (Parser().CurlyDepth < BlockDepth) {
      ClosedByLostStatement = true;
      break;
    }
  }

  if (!ClosedByLostStatement) {
    if (Parser().CurTok != '}') {
      ReportUnclosedBlock(OpenBraceLoc);
      return nullptr;
    }
    getNextToken();
  }

  // From `{` to `}`: the empty-body warnings (E195-E197) read the source
  // between them for a comment.
  auto Block = std::make_unique<BlockExprAST>(std::move(Exprs));
  if (LostStatement)
    Block->setLostStatement();
  Block->setSpan(SourceLocation{OpenBraceLoc.Line, OpenBraceLoc.Col, OpenBraceLoc.Filename,
                                Lex().PrevTokEndLine, Lex().PrevTokEndCol});
  return Block;
}

std::unique_ptr<ExprAST> ParseWhileExpr() {
  SourceLocation KeywordLoc = Lex().CurLoc;
  getNextToken();

  std::unique_ptr<ExprAST> Cond = ParseExpression();
  if (!Cond) {
    return nullptr;
  }

  if (Parser().CurTok != '{') {
    LogErrorAt(
        KeywordLoc, ErrCode::MissingOpeningDelimiter,
        "I expected a `{` to open the body of this `while` loop."
        "\n  Hint: Wrap the body of a `while` loop in braces: `while condition { ... }`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }

  auto Body = ParseBlock();
  if (!Body)
    return nullptr;

  return std::make_unique<WhileExprAST>(KeywordLoc, std::move(Cond),
                                        std::move(Body));
}

// `unsafe { }` (issue #238) -- a thin wrapper exactly like ParseWhileExpr()
// above, minus the condition: consume the keyword, parse the body with the
// ordinary ParseBlock() (which already supports nested struct/fn/enum/
// machine declarations, not just statements -- see the block-decl branch
// further down in this function), wrap the result. Reachable from three
// call sites: ParsePrimary()'s generic dispatch (ParserCore.cpp), this
// file's own ParseBlock() statement-keyword list (nested/statement-level
// unsafe), and ParseFile()'s top-level loop (ParserModule.cpp), which
// calls this directly and then FLATTENS the result -- see that call site's
// own comment for why a top-level unsafe-wrapped struct/fn decl can't stay
// wrapped in a real nested AST node.
// The part of ParseUnsafeExpr() that runs AFTER 'unsafe' has already been
// consumed -- split out so ParseLeadingUnsafeModuleDecl() (ParserModule.cpp,
// LANG-002) can share it. That function has to consume 'unsafe' itself (this
// parser only ever has one token of lookahead, so telling `unsafe module;`
// apart from `unsafe { ... }` requires looking PAST 'unsafe' first) and,
// once it determines this ISN'T the `unsafe module;` capability pragma,
// needs to finish parsing an ordinary block from exactly this point without
// re-consuming 'unsafe' a second time.
std::unique_ptr<ExprAST> ParseUnsafeBlockBody(SourceLocation KeywordLoc) {
  if (Parser().CurTok != '{') {
    LogErrorAt(KeywordLoc, ErrCode::MissingOpeningDelimiter,
               "I expected a `{` to open this `unsafe` block."
               "\n  Hint: Wrap the body of an `unsafe` block in braces: `unsafe { ... }`.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  }

  auto Body = ParseBlock();
  if (!Body)
    return nullptr;

  return std::make_unique<UnsafeBlockExprAST>(KeywordLoc, std::move(Body));
}

std::unique_ptr<ExprAST> ParseUnsafeExpr() {
  SourceLocation KeywordLoc = Lex().CurLoc;
  getNextToken(); // consume 'unsafe'
  return ParseUnsafeBlockBody(KeywordLoc);
}

// ParseDoWhileExpr - parses:
//   do { body } while cond;
// Parens around `cond` are optional, same as if/while/elseif -- only needed
// for grouping in complex conditions.
// Unlike while/if/for, the body always runs at least once: the condition is
// only checked after the first pass through the body.
std::unique_ptr<ExprAST> ParseDoWhileExpr() {
  SourceLocation KeywordLoc = Lex().CurLoc;
  getNextToken(); // eat 'do'

  if (Parser().CurTok != '{') {
    LogErrorAt(
        Lex().CurLoc, ErrCode::MissingOpeningDelimiter,
        "I expected a `{` to open the body of this `do` loop."
        "\n  Hint: Wrap the body of a `do` loop in braces: `do { ... } while cond;`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }

  auto Body = ParseBlock();
  if (!Body)
    return nullptr;

  if (Parser().CurTok != TOK_WHILE) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword, "I expected `while` after the body of this `do` loop.\n  Hint: End the loop with its condition: `do { ... } while cond;`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }
  getNextToken(); // eat 'while'

  // Parens around the condition are optional, same as if/while/elseif:
  // ParseExpression() already handles a leading '(' as grouping via
  // ParseParenExpr(), so no explicit '(' / ')' handling is needed here.
  std::unique_ptr<ExprAST> Cond = ParseExpression();
  if (!Cond)
    return nullptr;

  if (Parser().CurTok != ';') {
    LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this `do ... while` loop.", SLM::ErrorCategory::CONTROL_FLOW, MissingSemicolonHints());
    return nullptr;
  }
  getNextToken(); // eat ';'

  return std::make_unique<DoWhileExprAST>(KeywordLoc, std::move(Body),
                                          std::move(Cond));
}

void ForEachExprAST::makeCollectionCalls(SourceLocation At) {
  // `@` cannot be in an identifier; the position keeps nested loops apart.
  const std::string Id = std::to_string(Loc.Line) + ":" + std::to_string(Loc.Col);
  SeqName = "for@" + Id;
  CounterName = "for@" + Id + "@i";
  auto Call = [&](const char *Method, bool WithIndex) {
    std::vector<std::unique_ptr<ExprAST>> Args;
    if (WithIndex)
      Args.push_back(std::make_unique<VariableExprAST>(At, CounterName));
    return std::make_unique<MethodCallExprAST>(
        At, std::make_unique<VariableExprAST>(At, SeqName), Method, At, std::move(Args));
  };
  KeysCall = Call("keys", false);
  LengthCall = Call("length", false);
  GetCall = Call("get", true);
}

// ParseForExpr - parses three forms sharing a "for ... in <expr>" prefix:
//   for <ident> in <start>..<end> step <step_expr> { body }   (range-based for)
//   for <ident> in <iterable> { body }                        (for-each, single-var)
//   for (<index>, <value>) in <iterable> { body }              (for-each, paired)
// The prefix (loop variable(s) + 'in' + the first expression) is genuinely
// shared -- which continuation follows (TOK_RANGE vs '{') is only knowable
// after parsing that first expression, so all three forms live in one
// function rather than being split at TOK_FOR dispatch time.
std::unique_ptr<ExprAST> ParseForExpr() {
  SourceLocation ForLoc = Lex().CurLoc;
  getNextToken();

  std::string VarName;      // range-for's induction var, or for-each's value var
  std::string IndexVarName; // for-each paired form only; empty otherwise
  SourceLocation VarLoc, IndexVarLoc;
  bool IsPairForm = false;

  SourceLocation PairLoc = Lex().CurLoc; // `(index, value)`, when written
  if (Parser().CurTok == '(') {
    IsPairForm = true;
    getNextToken(); // eat '('

    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
                 "I expected an index variable name after `(` in this `for` loop."
                         "\n  Hint: Write the loop as `for (index, value) in numbers { }`.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    IndexVarName = Lex().IdentifierStr;
    IndexVarLoc = Lex().CurLoc;
    getNextToken();

    if (Parser().CurTok != ',') {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingComma,
                 "I expected a `,` between the index and value variable names."
                         "\n  Hint: Write the loop as `for (index, value) in numbers { }`.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    getNextToken(); // eat ','

    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
                 "I expected a value variable name after `,` in this `for` loop."
                         "\n  Hint: Write the loop as `for (index, value) in numbers { }`.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    VarName = Lex().IdentifierStr;
    VarLoc = Lex().CurLoc;
    getNextToken();

    if (Parser().CurTok != ')') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter,
                 "I expected a `)` to close the `(index, value)` pair."
                         "\n  Hint: Write the loop as `for (index, value) in numbers { }`.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    getNextToken(); // eat ')'
  } else if (Parser().CurTok == TOK_IDENTIFIER) {
    VarName = Lex().IdentifierStr;
    VarLoc = Lex().CurLoc;
    getNextToken();
  } else {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
               "I expected a loop variable name or `(index, value)` after `for`."
                       "\n  Hint: Write `for i in 0..10 step i += 1 { }`,"
                       "\n    `for value in numbers { }`,"
                       "\n    or `for (index, value) in numbers { }`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }

  if (Parser().CurTok != TOK_IN) {
    LogErrorAt(ForLoc, ErrCode::ExpectedKeyword,
               "I expected `in` after the loop variable of this `for` loop."
                       "\n  Hint: Write the loop as `for " +
                           VarName + " in 0..10 step " + VarName + "++ { }`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }
  getNextToken();

  const SourceLocation IterableLoc = Lex().CurLoc;
  std::unique_ptr<ExprAST> Start = ParseExpression();
  if (!Start)
    return nullptr;

  // Range-based for: `for i in 0..10 step i += 1 { }`
  if (Parser().CurTok == TOK_RANGE) {
    if (IsPairForm) {
      LogErrorAt(PairLoc, ErrCode::InvalidLoopForm,
                 "I cannot use the `(index, value)` form in a range-based `for` loop."
                 "\n  Hint: Bind a single variable in a range-based `for` loop: "
                 "`for i in 0..10 step i += 1 { }`.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }

    getNextToken(); // eat '..'

    std::unique_ptr<ExprAST> End = ParseExpression();
    if (!End)
      return nullptr;

    // `step` is optional (LANG-004 item 1): omitting it means `step <var>++`,
    // synthesized here rather than left as a Codegen-level special case, so
    // every later pass (Resolver/TypeChecker/Codegen) sees the exact same
    // AST shape an explicit `step i++` would have produced.
    std::unique_ptr<ExprAST> Step;
    if (Parser().CurTok == TOK_STEP) {
      getNextToken();

      Step = ParseExpression();
      if (!Step)
        return nullptr;
    } else {
      Step = std::make_unique<PostfixExprAST>(
          ForLoc, '+', std::make_unique<VariableExprAST>(ForLoc, VarName));
    }

    if (Parser().CurTok != '{') {
      LogErrorAt(ForLoc, ErrCode::MissingOpeningDelimiter,
                 "I expected a `{` to open the body of this `for` loop."
                         "\n  Hint: Write the loop as `for " +
                             VarName + " in 0..10 step " + VarName + "++ { }`.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }

    auto Body = ParseBlock();
    if (!Body)
      return nullptr;

    return std::make_unique<ForExprAST>(ForLoc, VarName, std::move(Start),
                                        std::move(End), std::move(Step),
                                        std::move(Body));
  }

  // For-each: `for value in numbers { }`  /  `for (index, value) in numbers { }`
  if (Parser().CurTok != '{') {
    LogErrorAt(ForLoc, ErrCode::ExpectedKeyword,
               "I expected `..` for a range-based `for` loop or `{` for a `for ... in` loop here."
                       "\n  Hint: Write `for i in 0..10 step i += 1 { }`,"
                       "\n    `for value in numbers { }`,"
                       "\n    or `for (index, value) in numbers { }`.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }

  auto Body = ParseBlock();
  if (!Body)
    return nullptr;

  auto Loop = std::make_unique<ForEachExprAST>(ForLoc, VarName, IndexVarName,
                                               std::move(Start), std::move(Body));
  Loop->ValueVarLoc = VarLoc;
  Loop->IndexVarLoc = IndexVarLoc;
  Loop->makeCollectionCalls(IterableLoc);
  return Loop;
}

// ─── Patterns (LEC-003, FREEZE.md §6.17) ─────────────────────────────────────
//
//   pattern := '_'                                   wildcard
//            | Name [ '::' Name ] '{' fields '}'     struct pattern
//            | Name '::' Name '(' subs ')'           error-variant pattern (LEC-004)
//            | [ literal ] '..' [ literal ]          range pattern (F-14)
//            | <any expression>                      value pattern
//   (nested only: a bare identifier is a BINDING, and alternatives are joined
//    by '|'. At the top of a `matches` header '|' is still bitwise or, which
//    it was before or-patterns; headers are stacked there instead.)
//   fields  := [ field { ',' field } [ ',' ] ] [ '..' ]
//   field   := name                                  binds the field as `name`
//            | name ':' pattern
//   subs    := [ pattern { ',' pattern } [ ',' ] ] [ '..' ]   positional fields
//
// Nothing here needs lookahead beyond the current token, because a header's
// pattern is read by the ordinary expression parser first and only
// reinterpreted afterwards: `Point` parses as a variable and `geometry::Point`
// as a scope access, and it is the '{' that follows which says "this was a
// struct name". That is unambiguous -- struct brace-literal EXPRESSIONS were
// removed (C-3), so an expression is never followed by '{' in this position.
// ParserState::InPatternHeader keeps ParsePrimary() from mistaking that '{'
// for the removed literal.

namespace {

struct PatternHeaderScope {
  bool Saved;
  PatternHeaderScope() : Saved(Parser().InPatternHeader) { Parser().InPatternHeader = true; }
  ~PatternHeaderScope() { Parser().InPatternHeader = Saved; }
};

std::unique_ptr<ExprAST> ParsePattern(bool Nested);

// A pattern that no expression is spelled like.
bool isPatternOnly(const ExprAST *E) {
  return dynamic_cast<const WildcardPatternExprAST *>(E) ||
         dynamic_cast<const StructPatternExprAST *>(E) ||
         dynamic_cast<const RangePatternExprAST *>(E) ||
         dynamic_cast<const ErrorVariantPatternExprAST *>(E);
}

// How many tokens after CurTok the `,` or `)` that ends this argument is, when
// a `|` stands in it outside any bracket; 0 when none does.
size_t ArgumentWithBar() {
  int Depth = Parser().CurTok == '(' || Parser().CurTok == '[' || Parser().CurTok == '{';
  bool Bar = false;
  for (size_t N = 0;; ++N) {
    const int T = peekToken(N);
    if (T == TOK_EOF || T == ';')
      return 0;
    if (Depth == 0 && (T == ',' || T == ')'))
      return Bar ? N + 1 : 0;
    if (T == '(' || T == '[' || T == '{')
      ++Depth;
    else if (T == ')' || T == ']' || T == '}')
      --Depth;
    else if (T == '|' && Depth == 0)
      Bar = true;
  }
}

// Parses `( sub, sub, .. )` after an error variant's name was read -- the
// `Type::Variant` in `matches IOError::Denied(path, _, ..):` (LEC-004,
// FREEZE.md §6.18). Sub-patterns are exactly what a struct pattern's fields
// take, and read positionally. CurTok is the '('.
std::unique_ptr<ExprAST> ParseErrorVariantPatternBody(std::unique_ptr<ExprAST> Head) {
  const SourceLocation Loc = static_cast<ScopeAccessExprAST *>(Head.get())->getLoc();
  getNextToken(); // eat '('

  std::vector<std::unique_ptr<ExprAST>> Subs;
  bool HasRest = false;
  SourceLocation RestLoc{0, 0};

  while (Parser().CurTok != ')') {
    if (Parser().CurTok == TOK_EOF) {
      LogErrorAt(Loc, ErrCode::UnclosedDelimiter, "I did not find the `)` that closes this error pattern.",
                 SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }

    // `..` alone is the rest; `..5` is a range with no low bound.
    if (Parser().CurTok == TOK_RANGE &&
        (peekToken(0) == ')' || peekToken(0) == ',' || peekToken(0) == TOK_EOF)) {
      HasRest = true;
      RestLoc = Lex().CurLoc;
      getNextToken(); // eat '..'
      if (Parser().CurTok == ',')
        getNextToken(); // a trailing comma after '..' is harmless
      if (Parser().CurTok != ')') {
        InvalidPatternError(Lex().CurLoc,
                            "I expected `..` to be the last item in this error pattern.",
                            "Move `..` to the end: `IOError::Denied(path, ..)`. "
                            "It stands for every field you did not list.")
            .raise();
        return nullptr;
      }
      break;
    }

    const size_t Length = Parser().CurTok == '|' ? 0 : ArgumentWithBar();
    const auto Tokens = Length ? copyTokens(Parser().CurTok, Length) : std::vector<LexedToken>{};
    const int FirstTok = Parser().CurTok;
    auto Sub = ParsePattern(/*Nested=*/true);
    if (!Sub)
      return nullptr;
    if (auto *Or = dynamic_cast<OrPatternExprAST *>(Sub.get());
        Or && Length && (Parser().CurTok == ',' || Parser().CurTok == ')') &&
        std::all_of(Or->getAlternatives().begin(), Or->getAlternatives().end(),
                    [](const auto &A) { return !isPatternOnly(A.get()); })) {
      rewindTokens(Tokens);
      Parser().CurTok = FirstTok;
      auto Value = ParseExpression();
      if (!Value)
        return nullptr;
      Or->setAsArgument(std::move(Value));
    }
    Subs.push_back(std::move(Sub));

    if (Parser().CurTok == ',') {
      getNextToken();
      continue;
    }
    if (Parser().CurTok != ')') {
      InvalidPatternError(Lex().CurLoc, "I expected a `,` or a `)` after a field pattern.",
                          "Separate the fields of a variant with commas: "
                          "`IOError::Denied(path, mode)`.")
          .raise();
      return nullptr;
    }
  }
  getNextToken(); // eat ')'

  return std::make_unique<ErrorVariantPatternExprAST>(
      Loc, std::move(Head), std::move(Subs), /*HasParens=*/true, HasRest, RestLoc);
}

// Parses `{ field, field: pattern, .. }` after the struct's name was read.
// CurTok is the '{'.
std::unique_ptr<ExprAST> ParseStructPatternBody(SourceLocation Loc,
                                                TypeReprPtr TypeSpelling) {
  getNextToken(); // eat '{'

  std::vector<FieldPattern> Fields;
  bool HasRest = false;
  SourceLocation RestLoc{0, 0};

  while (Parser().CurTok != '}') {
    if (Parser().CurTok == TOK_EOF) {
      LogErrorAt(Loc, ErrCode::UnclosedDelimiter, "I did not find the `}` that closes this struct pattern.",
                 SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }

    if (Parser().CurTok == TOK_RANGE) {
      HasRest = true;
      RestLoc = Lex().CurLoc;
      getNextToken(); // eat '..'
      if (Parser().CurTok == ',')
        getNextToken(); // a trailing comma after '..' is harmless
      if (Parser().CurTok != '}') {
        InvalidPatternError(Lex().CurLoc,
                            "I expected `..` to be the last item in this struct pattern.",
                            "Move `..` to the end: `Point { x, .. }`. It "
                            "stands for every field you did not list.")
            .raise();
        return nullptr;
      }
      break;
    }

    if (Parser().CurTok != TOK_IDENTIFIER) {
      InvalidPatternError(
          Lex().CurLoc, "I expected a field name in this struct pattern.",
          "List the fields of the struct by name: `Point { x, y }` binds both, "
          "`Point { x: 0, y }` tests `x` and binds `y`, and `..` ignores the rest.")
          .raise();
      return nullptr;
    }

    FieldPattern F;
    F.Name = Lex().IdentifierStr;
    F.Loc = Lex().CurLoc;
    getNextToken(); // eat the field name

    if (Parser().CurTok == TOK_COLON) {
      getNextToken(); // eat ':'
      F.Sub = ParsePattern(/*Nested=*/true);
      if (!F.Sub)
        return nullptr;
    } else {
      F.IsShorthand = true;
      F.Sub = std::make_unique<BindingPatternExprAST>(F.Loc, F.Name);
    }
    Fields.push_back(std::move(F));

    if (Parser().CurTok == ',') {
      getNextToken();
      continue;
    }
    if (Parser().CurTok != '}') {
      InvalidPatternError(Lex().CurLoc,
                          "I expected a `,` or a `}` after a field pattern.",
                          "Separate the fields with commas: `Point { x, y }`.")
          .raise();
      return nullptr;
    }
  }
  getNextToken(); // eat '}'

  return std::make_unique<StructPatternExprAST>(Loc, std::move(TypeSpelling),
                                                std::move(Fields), HasRest,
                                                RestLoc);
}

// Whether CurTok can begin the high bound of a range pattern, rather than
// follow one that has none (`10..:`, `E::V(10.., x)`).
bool StartsRangeBound() {
  switch (Parser().CurTok) {
  case ')': case ',': case '|': case '}': case TOK_COLON: case TOK_IF: case TOK_FAT_ARROW:
  case TOK_EOF:
    return false;
  default:
    return true;
  }
}

// `Low..High` with CurTok on the `..`; Low is null for `..High`.
std::unique_ptr<ExprAST> ParseRangePatternAfter(std::unique_ptr<ExprAST> Low) {
  const SourceLocation From = Low ? Low->getSpan() : Lex().CurLoc;
  const SourceLocation Loc = Lex().CurLoc;
  getNextToken(); // eat '..'
  std::unique_ptr<ExprAST> High;
  if (StartsRangeBound()) {
    PatternHeaderScope Guard;
    Parser().PatternBarPending = true;
    High = ParseExpression();
    Parser().PatternBarPending = false;
    if (!High)
      return nullptr;
  } else if (!Low) {
    InvalidPatternError(Loc, "I found a `..` with no bound on either side.",
                        "Write `_` to match any value, or give the range a bound: "
                        "`1..10`, `10..` or `..10`.")
        .raise();
    return nullptr;
  }
  auto R = std::make_unique<RangePatternExprAST>(From.Line > 0 ? From : Loc, std::move(Low),
                                                 std::move(High));
  if (From.Line > 0)
    R->setSpan(spanFrom(From));
  return R;
}

// @p StopAtBar: a `|` after it separates it from the next alternative.
std::unique_ptr<ExprAST> ParseOnePattern(bool Nested, bool StopAtBar);

// One pattern, or inside another pattern several joined by `|`.
std::unique_ptr<ExprAST> ParsePattern(bool Nested) {
  auto First = ParseOnePattern(Nested, Nested);
  if (!First || Parser().CurTok != '|')
    return First;
  if (!Nested) {
    InvalidPatternError(Lex().CurLoc,
                        "I cannot join patterns with `|` at the top of a `matches` header.",
                        "Stack one header per pattern: `matches 1..5:` and then "
                        "`matches 8..10:` share the body that follows.")
        .raise();
    return nullptr;
  }
  const SourceLocation Loc = First->hasSpan() ? First->getSpan() : Lex().CurLoc;
  std::vector<std::unique_ptr<ExprAST>> Alternatives;
  Alternatives.push_back(std::move(First));
  while (Parser().CurTok == '|') {
    getNextToken(); // eat '|'
    auto Next = ParseOnePattern(Nested, Nested);
    if (!Next)
      return nullptr;
    Alternatives.push_back(std::move(Next));
  }
  auto Or = std::make_unique<OrPatternExprAST>(Loc, std::move(Alternatives));
  Or->setSpan(spanFrom(Loc));
  return Or;
}

// Nested == true inside a struct pattern's field list, where a bare
// identifier BINDS. At the top of a `matches` header it stays an ordinary
// value expression (equality against a variable), which is what keeps every
// pre-LEC-003 program meaning what it meant.
std::unique_ptr<ExprAST> ParseOnePattern(bool Nested, bool StopAtBar) {
  if (Parser().CurTok == TOK_RANGE)
    return ParseRangePatternAfter(nullptr);

  if (Parser().CurTok == TOK_WILDCARD) {
    SourceLocation Loc = Lex().CurLoc;
    getNextToken(); // eat '_'
    return std::make_unique<WildcardPatternExprAST>(Loc);
  }

  std::unique_ptr<ExprAST> E;
  {
    PatternHeaderScope Guard;
    // Arms ParsePostfixExpression() to stop at the '(' of `Type::Variant(`.
    // Cleared again here, not only by the callee: a parse that fails before
    // reaching a primary must not leave it armed for the next expression.
    Parser().PatternHeadCallPending = true;
    Parser().PatternBarPending = StopAtBar;
    E = ParseExpression();
    Parser().PatternHeadCallPending = false;
    Parser().PatternBarPending = false;
  }
  if (!E)
    return nullptr;

  if (Parser().CurTok == TOK_RANGE)
    return ParseRangePatternAfter(std::move(E));

  // `Type::Variant(...)`: an error-variant pattern. Whether `Type` really is
  // an error type is the Resolver's to say (the parser never knows); when it
  // is not, the Resolver turns this back into the call it always was.
  if (Parser().CurTok == '(' && dynamic_cast<ScopeAccessExprAST *>(E.get()))
    return ParseErrorVariantPatternBody(std::move(E));

  if (Parser().CurTok == '{') {
    // `Name {` or `module::Name {`: a struct pattern. Recover the spelling
    // from the node ParseExpression() built for it.
    std::string Module, Name;
    SourceLocation Loc{0, 0};
    if (auto *V = dynamic_cast<VariableExprAST *>(E.get())) {
      Name = V->getName();
      Loc = V->getLoc();
    } else if (auto *S = dynamic_cast<ScopeAccessExprAST *>(E.get());
               S && S->getModuleQualifier().empty()) {
      Module = S->getLeftName();
      Name = S->getRightName();
      Loc = S->getLoc();
    } else {
      InvalidPatternError(
          Lex().CurLoc, "I cannot read a `{` after an expression as a pattern.",
          "Name the struct first in a struct pattern: `Point { x, y }` or "
          "`geometry::Point { x, y }`.")
          .raise();
      return nullptr;
    }
    return ParseStructPatternBody(
        Loc, std::make_shared<NamedTypeRepr>(std::move(Module), std::move(Name),
                                             std::vector<TypeReprPtr>{}, Loc, Loc));
  }

  if (Nested) {
    if (auto *V = dynamic_cast<VariableExprAST *>(E.get()))
      return std::make_unique<BindingPatternExprAST>(V->getLoc(), V->getName());
  }
  return E;
}

} // namespace

// ParseCompareExpr — parses:
//   compare [( ] subject [ )] {
//       matches [( ] val [ )] :
//       matches [( ] val [ )] :     ← stacking (all share one body + done)
//           body statements
//       done
//
//       otherwise:
//           body statements
//   }
//
// A header's `val` may also be a destructuring pattern (see "Patterns"
// above) and may end in `if <guard>` just before its ':'.
//
// Rules enforced here (parse-time errors):
//   • Missing 'done' after arm body → error
//   • Body statements between stacked matches headers → error
//   • 'otherwise' before any remaining matches arm → error
//   • Duplicate 'otherwise' → error
//   • Empty compare{} → CompareWarning (not an error)
//
// The expression form (F-14), after its '{':
//
//   compare subject {
//       pattern ['|' pattern]* [if guard] => value,
//       ...
//   }
//
// Its alternatives are headers sharing one arm, exactly what stacked `matches`
// headers are, so every later pass has one shape to know.
static std::unique_ptr<ExprAST> ParseCompareValueArms(SourceLocation CompareLoc,
                                                      std::unique_ptr<ExprAST> Subject) {
  std::vector<MatchesArm> Arms;
  while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
    if (Parser().CurTok == TOK_MATCHES || Parser().CurTok == TOK_OTHERWISE) {
      const bool Other = Parser().CurTok == TOK_OTHERWISE;
      CompareError(Lex().CurLoc,
                   std::string("I found `") + (Other ? "otherwise" : "matches") +
                       "` in a `compare` whose arms are written with `=>`."
                       "\n  Hint: " +
                       (Other ? "Write `_ => value` for every value the other arms leave."
                              : "Write each arm as `pattern => value,`, or every arm with "
                                "`matches`: one `compare` uses one of the two."))
          .raise();
      return nullptr;
    }
    MatchesArm Arm;
    Arm.Loc = Lex().CurLoc;
    while (true) {
      auto Val = ParseOnePattern(/*Nested=*/false, /*StopAtBar=*/true);
      if (!Val)
        return nullptr;
      Arm.Values.push_back(std::move(Val));
      if (Parser().CurTok != '|')
        break;
      getNextToken(); // eat '|'
    }
    std::unique_ptr<ExprAST> Guard;
    if (Parser().CurTok == TOK_IF) {
      getNextToken(); // eat 'if'
      Guard = ParseExpression();
      if (!Guard)
        return nullptr;
    }
    // The guard is for the whole arm: it is tested whichever alternative matched.
    for (size_t K = 0; K + 1 < Arm.Values.size(); ++K)
      Arm.Guards.push_back(CloneExprAST(Guard.get()));
    Arm.Guards.push_back(std::move(Guard));

    if (Parser().CurTok != TOK_FAT_ARROW) {
      LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
                 "I expected `=>` after this pattern."
                 "\n  Hint: An arm of a `compare` that gives a value is `pattern => value,`. "
                 "In one that runs statements it is `matches pattern: ... done`.",
                 SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    getNextToken(); // eat '=>'
    if (Parser().CurTok == '{') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
                 "I expected a value after `=>`, and I found a block."
                 "\n  Hint: Write one expression. For statements, use the other form of "
                 "`compare`: `matches pattern: ... done`.",
                 SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    Arm.Body = ParseExpression();
    if (!Arm.Body)
      return nullptr;
    Arms.push_back(std::move(Arm));

    if (Parser().CurTok == ',') {
      getNextToken();
    } else if (Parser().CurTok != '}') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
                 "I expected a `,` between the arms of this `compare`."
                 "\n  Hint: Write `pattern => value,` for each arm.",
                 SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
  }
  if (Parser().CurTok != '}') {
    LogErrorAt(CompareLoc, ErrCode::UnclosedDelimiter,
               "I did not find the `}` that closes this `compare` block.",
               SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }
  getNextToken(); // eat '}'
  auto Cmp = std::make_unique<CompareExprAST>(CompareLoc, std::move(Subject), std::move(Arms),
                                              nullptr, SourceLocation{0, 0});
  Cmp->setIsValue();
  return Cmp;
}

std::unique_ptr<ExprAST> ParseCompareExpr() {
  SourceLocation CompareLoc = Lex().CurLoc;
  getNextToken(); // eat 'compare'

  // ── Parse subject ────────────────────────────────────────────────────────
  // Optional parentheses around the subject (like if/while).
  bool HasParen = (Parser().CurTok == '(');
  if (HasParen)
    getNextToken(); // eat '('

  std::unique_ptr<ExprAST> Subject = ParseExpression();
  if (!Subject)
    return nullptr;

  if (HasParen) {
    if (Parser().CurTok != ')') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `)` to close the `compare` subject.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }
    getNextToken(); // eat ')'
  }

  // ── Opening brace ────────────────────────────────────────────────────────
  if (Parser().CurTok != '{') {
    LogErrorAt(CompareLoc, ErrCode::MissingOpeningDelimiter, "I expected a `{` to open the `compare` block.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }
  getNextToken(); // eat '{'

  // `compare x { 0 => "none", ... }`: a pattern where a header would be.
  if (Parser().CurTok != TOK_MATCHES && Parser().CurTok != TOK_OTHERWISE &&
      Parser().CurTok != ';' && Parser().CurTok != '}' && Parser().CurTok != TOK_EOF &&
      Parser().CurTok != TOK_DONE)
    return ParseCompareValueArms(CompareLoc, std::move(Subject));

  // ── Arm parsing loop ──────────────────────────────────────────────────────
  std::vector<MatchesArm> Arms;
  std::unique_ptr<ExprAST> OtherBody = nullptr;
  SourceLocation OtherLoc = {0, 0};
  bool HasOther = false;

  while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
    // Skip stray semicolons between arms
    if (Parser().CurTok == ';') {
      getNextToken();
      continue;
    }

    // ── 'otherwise' arm (optional, must be last) ─────────────────────────
    if (Parser().CurTok == TOK_OTHERWISE) {
      if (HasOther) {
        CompareError(Lex().CurLoc, "I found a second `otherwise` arm in this `compare`.")
            .withRelated(OtherLoc, "first `otherwise` arm here")
            .raise();
        return nullptr;
      }
      HasOther = true;
      OtherLoc = Lex().CurLoc;
      getNextToken(); // eat 'otherwise'

      if (Parser().CurTok != TOK_COLON) {
        LogErrorAt(Lex().CurLoc, ErrCode::MissingColon, "I expected a `:` after `otherwise`.", SLM::ErrorCategory::CONTROL_FLOW);
        return nullptr;
      }
      getNextToken(); // eat ':'

      // Parse the body of the otherwise arm as a sequence of statements
      // terminated by '}' (the closing brace of the compare block). Also
      // terminate on TOK_OTHERWISE/TOK_MATCHES: those tokens can only validly
      // appear here as the *next arm's* header (a duplicate 'otherwise', or a
      // 'matches' arm wrongly placed after 'otherwise'), never as the start of
      // a real statement. Without this check they used to fall through to
      // ParseExpression() -> ParsePrimaryBase()'s generic "Unexpected token"
      // fallback, masking the specific CompareError diagnostics below (which
      // were unreachable dead code for this exact input shape) behind a vague
      // message pointing at the wrong problem.
      std::vector<std::unique_ptr<ExprAST>> OtherStmts;
      while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF &&
             Parser().CurTok != TOK_OTHERWISE && Parser().CurTok != TOK_MATCHES) {
        if (Parser().CurTok == ';') { getNextToken(); continue; }
        if (Parser().CurTok == TOK_MUTABLE || Parser().CurTok == TOK_IMMUTABLE) {
          auto E = ParseLetStatement(Parser().CurTok == TOK_IMMUTABLE);
          if (!E) return nullptr;
          OtherStmts.push_back(std::move(E));
          continue;
        }
        if (Parser().CurTok == TOK_EXPORT) {
          // See ParseBlock()'s matching TOK_EXPORT branch for why this
          // needs its own case instead of falling through to the generic
          // ParseExpression() path below.
          auto E = ParseExportDecl();
          if (!E) return nullptr;
          OtherStmts.push_back(std::move(E));
          continue;
        }
        if (Parser().CurTok == TOK_IF || Parser().CurTok == TOK_WHILE || Parser().CurTok == TOK_DO || Parser().CurTok == TOK_FOR ||
            Parser().CurTok == TOK_FN || Parser().CurTok == TOK_STATIC || Parser().CurTok == TOK_STRUCT || Parser().CurTok == TOK_ENUM || Parser().CurTok == TOK_MACHINE ||
            Parser().CurTok == TOK_COMPARE || Parser().CurTok == TOK_ERROR || Parser().CurTok == TOK_PUB) {
          auto E = ParseExpression();
          if (!E) return nullptr;
          OtherStmts.push_back(std::move(E));
          continue;
        }
        auto E = ParseExpression();
        if (!E) return nullptr;
        if (Parser().CurTok != ';') {
          LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this statement in the `otherwise` arm.", SLM::ErrorCategory::CONTROL_FLOW, MissingSemicolonHints());
          return nullptr;
        }
        getNextToken(); // eat ';'
        OtherStmts.push_back(std::move(E));
      }
      OtherBody = std::make_unique<BlockExprAST>(std::move(OtherStmts));

      // After 'otherwise', only '}' is valid (it must be the last arm).
      // Distinguish a duplicate 'otherwise' from a 'matches'/other arm placed
      // after it -- both stop the body loop above on the same condition, but
      // deserve their own specific message rather than collapsing to one.
      if (Parser().CurTok == TOK_OTHERWISE) {
        CompareError(Lex().CurLoc, "I found a second `otherwise` arm in this `compare`.")
            .withRelated(OtherLoc, "first `otherwise` arm here")
            .raise();
        return nullptr;
      }
      if (Parser().CurTok != '}') {
        // There's something after otherwise — likely another matches arm
        CompareError(Lex().CurLoc,
                     "I expected the `otherwise` arm to be the last arm in this `compare`.")
            .raise();
        return nullptr;
      }
      break; // 'otherwise' consumed; exit arm loop
    }

    // ── 'matches' arm ────────────────────────────────────────────────────
    if (Parser().CurTok != TOK_MATCHES) {
      // Unexpected token inside compare block — could be a keyword typo
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
                 "I expected `matches` or `otherwise` inside this `compare` block.", SLM::ErrorCategory::CONTROL_FLOW);
      return nullptr;
    }

    if (HasOther) {
      CompareError(Lex().CurLoc,
                   "I expected the `otherwise` arm to be the last arm in this `compare`.")
          .raise();
      return nullptr;
    }

    SourceLocation ArmLoc = Lex().CurLoc;
    std::vector<std::unique_ptr<ExprAST>> Patterns;
    std::vector<std::unique_ptr<ExprAST>> Guards; // parallel to Patterns; nullptr = none

    // Collect all stacked 'matches val:' headers
    while (Parser().CurTok == TOK_MATCHES) {
      getNextToken(); // eat 'matches'

      // Optional parens around a plain value pattern. A destructuring
      // pattern is never parenthesised: its own '{' ... '}' already delimits.
      std::unique_ptr<ExprAST> Val;
      if (Parser().CurTok == '(') {
        getNextToken(); // eat '('
        Val = Parser().CurTok == TOK_RANGE ? nullptr : ParseExpression();
        if (Parser().CurTok == TOK_RANGE)
          Val = ParseRangePatternAfter(std::move(Val));
        if (!Val) return nullptr;
        if (Parser().CurTok != ')') {
          LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `)` to close this `matches` pattern.", SLM::ErrorCategory::CONTROL_FLOW);
          return nullptr;
        }
        getNextToken(); // eat ')'
      } else {
        Val = ParsePattern(/*Nested=*/false);
        if (!Val) return nullptr;
      }

      // Optional guard: `matches <pattern> if <condition>:`. It belongs to
      // THIS header (FREEZE.md §6.17), so `matches A if g: matches B:` runs
      // the shared body for (A and g) or B.
      std::unique_ptr<ExprAST> Guard;
      if (Parser().CurTok == TOK_IF) {
        getNextToken(); // eat 'if'
        Guard = ParseExpression();
        if (!Guard) return nullptr;
      }

      if (Parser().CurTok != TOK_COLON) {
        LogErrorAt(Lex().CurLoc, ErrCode::MissingColon, "I expected a `:` after this `matches` pattern.", SLM::ErrorCategory::CONTROL_FLOW);
        return nullptr;
      }
      getNextToken(); // eat ':'

      Patterns.push_back(std::move(Val));
      Guards.push_back(std::move(Guard));

      // If the very next non-semicolon token is not another 'matches' or 'done'
      // or 'otherwise' or '}', the user has put a body statement between
      // stacked headers — that is an error.
      while (Parser().CurTok == ';') getNextToken(); // skip stray semicolons

      if (Parser().CurTok != TOK_MATCHES && Parser().CurTok != TOK_DONE &&
          Parser().CurTok != TOK_OTHERWISE && Parser().CurTok != '}') {
        // Body appears before all matches headers are consumed — error only
        // when there are additional matches after the current one i.e. the
        // outer while would re-enter. We detect this by checking the next token.
        // Actually: if CurTok != TOK_MATCHES here, we're about to parse the
        // body, so this is fine (we just exit the inner while). No error.
        break; // exit inner while — next is body
      }

      if (Parser().CurTok == TOK_DONE || Parser().CurTok == TOK_OTHERWISE || Parser().CurTok == '}') {
        // Header has no body — error: missing body / done
        CompareError(ArmLoc,
                     "I expected `done` after the body of this `matches` arm, "
                     "but the arm has no body.")
            .raise();
        return nullptr;
      }
      // CurTok == TOK_MATCHES → continue stacking
    }

    // ── Parse arm body statements until 'done' ────────────────────────────
    std::vector<std::unique_ptr<ExprAST>> ArmStmts;
    bool GotDone = false;
    while (Parser().CurTok != TOK_DONE && Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
      if (Parser().CurTok == ';') { getNextToken(); continue; }
      // Detect premature start of next arm (missing done)
      if (Parser().CurTok == TOK_MATCHES || Parser().CurTok == TOK_OTHERWISE) {
        CompareError(Lex().CurLoc,
                     "I expected `done` after the body of this `matches` arm.")
            .raise();
        return nullptr;
      }
      if (Parser().CurTok == TOK_MUTABLE || Parser().CurTok == TOK_IMMUTABLE) {
        auto E = ParseLetStatement(Parser().CurTok == TOK_IMMUTABLE);
        if (!E) return nullptr;
        ArmStmts.push_back(std::move(E));
        continue;
      }
      if (Parser().CurTok == TOK_EXPORT) {
        // See ParseBlock()'s matching TOK_EXPORT branch for why this needs
        // its own case instead of falling through to the generic
        // ParseExpression() path below.
        auto E = ParseExportDecl();
        if (!E) return nullptr;
        ArmStmts.push_back(std::move(E));
        continue;
      }
      if (Parser().CurTok == TOK_IF || Parser().CurTok == TOK_WHILE || Parser().CurTok == TOK_DO || Parser().CurTok == TOK_FOR ||
          Parser().CurTok == TOK_FN || Parser().CurTok == TOK_STATIC || Parser().CurTok == TOK_STRUCT || Parser().CurTok == TOK_ENUM || Parser().CurTok == TOK_MACHINE ||
          Parser().CurTok == TOK_COMPARE || Parser().CurTok == TOK_ERROR || Parser().CurTok == TOK_PUB) {
        auto E = ParseExpression();
        if (!E) return nullptr;
        ArmStmts.push_back(std::move(E));
        continue;
      }
      auto E = ParseExpression();
      if (!E) return nullptr;
      if (Parser().CurTok != ';') {
        LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this statement in the `matches` arm.", SLM::ErrorCategory::CONTROL_FLOW, MissingSemicolonHints());
        return nullptr;
      }
      getNextToken(); // eat ';'
      ArmStmts.push_back(std::move(E));
    }

    if (Parser().CurTok == TOK_DONE) {
      GotDone = true;
      getNextToken(); // eat 'done'
    } else {
      // Reached '}' or EOF without 'done'
      CompareError(ArmLoc, "I expected `done` after the body of this `matches` arm.").raise();
      return nullptr;
    }
    (void)GotDone;

    MatchesArm Arm;
    Arm.Loc = ArmLoc;
    Arm.Values = std::move(Patterns);
    Arm.Guards = std::move(Guards);
    Arm.Body = std::make_unique<BlockExprAST>(std::move(ArmStmts));
    Arms.push_back(std::move(Arm));
  }

  // ── Closing brace ────────────────────────────────────────────────────────
  if (Parser().CurTok != '}') {
    LogErrorAt(CompareLoc, ErrCode::UnclosedDelimiter,
               "I did not find the `}` that closes this `compare` block.", SLM::ErrorCategory::CONTROL_FLOW);
    return nullptr;
  }
  getNextToken(); // eat '}'

  // Warn on empty compare{}
  if (Arms.empty() && !OtherBody) {
    CompareWarning(CompareLoc).emit();
  }

  return std::make_unique<CompareExprAST>(
      CompareLoc, std::move(Subject), std::move(Arms), std::move(OtherBody),
      OtherLoc);
}

// The value of a whole-number literal, `5` or `-5`; nothing for any other
// expression or for one that does not fit an `int`.
static std::optional<int64_t> literalInt(const ExprAST *E) {
  bool Negative = false;
  if (const auto *U = dynamic_cast<const UnaryExprAST *>(E); U && U->getOpcode() == '-') {
    Negative = true;
    E = U->getOperand();
  }
  const auto *N = dynamic_cast<const NumberExprAST *>(E);
  if (!N || !N->isInteger() || N->getIntValExact().getSignificantBits() > 63)
    return std::nullopt;
  const int64_t V = N->getIntValExact().getExtValue();
  return Negative ? -V : V;
}

// `mut a: int[] = 1..100;`: the range gives the array its size, as a literal
// `[1, 2, 3]` does, so its bounds must be literals: an array's size is part of
// its type. Sets @p Size and returns the first element, or reports and returns
// nothing.
static std::optional<int64_t> SizeArrayFromRange(const FuncCallExprAST &Range,
                                                 const std::string &Name,
                                                 SourceLocation At, int &Size) {
  const auto From = literalInt(Range.getArgs()[0].get());
  const auto To = literalInt(Range.getArgs()[1].get());
  if (!From || !To) {
    LogErrorAt(At, ErrCode::InvalidArraySize,
               "I cannot tell how many elements `" + Name +
                   "` has: the bounds of its range are not both written as whole numbers."
                   "\n  Hint: Write both as numbers, as in `mut " + Name +
                   ": int[] = 1..100;`. For a length known only when the program runs, "
                   "use a `List` and `push` in a loop.",
               SLM::ErrorCategory::ARRAY_ERROR);
    return std::nullopt;
  }
  const llvm::APInt Count = llvm::APInt(128, static_cast<uint64_t>(*To), true) -
                            llvm::APInt(128, static_cast<uint64_t>(*From), true);
  const std::string Text = std::to_string(*From) + ".." + std::to_string(*To);
  if (Count.sle(0) || Count.sgt(std::numeric_limits<int>::max())) {
    LogErrorAt(At, ErrCode::InvalidArraySize,
               (Count.sle(0) ? "The range `" + Text + "` is empty, and an array needs at least one element."
                             : "The range `" + Text + "` has too many elements for an array.") +
                   "\n  Hint: Put the smaller number first. The end is not included: "
                   "`1..4` is 1, 2, 3.",
               SLM::ErrorCategory::ARRAY_ERROR);
    return std::nullopt;
  }
  const int N = static_cast<int>(Count.getSExtValue());
  if (Size >= 0 && Size != N) {
    LogErrorAt(At, ErrCode::ArraySizeMismatch,
               "`" + Name + "` has " + std::to_string(Size) + " elements and the range `" + Text +
                   "` has " + std::to_string(N) +
                   "."
                   "\n  Hint: Leave the size out and the range sets it: `mut " + Name +
                   ": int[] = " + Text + ";`. The end is not included.",
               SLM::ErrorCategory::ARRAY_ERROR);
    return std::nullopt;
  }
  Size = N;
  return From;
}

std::unique_ptr<ExprAST> ParseLetStatement(bool IsImmutable) {
  SourceLocation Loc = Lex().CurLoc;
  getNextToken(); // eat mutable or immutable

  if (Parser().CurTok != TOK_IDENTIFIER) {
    if (ReportTypeBeforeName("variable", true))
      return nullptr;
    if (RejectReservedWordAsName())
      return nullptr;
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a variable name after `mutable` or `immutable`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  std::string Name = Lex().IdentifierStr;
  SourceLocation NameLoc = Lex().CurLoc;
  getNextToken();
  // DX-8: if the rest fails, ParseBlock() still declares the name.
  Parser().LetNameSet = true;
  Parser().LetName = Name;
  Parser().LetLoc = Loc;
  Parser().LetNameLoc = NameLoc;
  Parser().LetImmutable = IsImmutable;

  // SEM-003 (§11.2, FREEZE.md §6.3): omitting the ': Type' annotation
  // entirely is defined as EXACTLY 'mut x: guess = 5;', not a separate
  // grammar rule -- both spellings must produce the identical AST (a
  // TurfGuess()-typed VarDeclExprAST) so TypeChecker::visitVarDecl never
  // needs to know which spelling was used.
  SourceLocation TypeLoc = Lex().CurLoc; // points at the type token itself, for a precise caret below
  TypeReprPtr Type;
  if (Parser().CurTok == TOK_COLON) {
    getNextToken();
    TypeLoc = Lex().CurLoc;
    // `guess` is a terminal type token, so setting the flag only when the type
    // STARTS with it keeps it out of any generic argument or pointee.
    const bool SavedAllowGuess = Parser().AllowGuessType;
    Parser().AllowGuessType = (Parser().CurTok == TOK_GUESS);
    Type = ParseType();
    Parser().AllowGuessType = SavedAllowGuess;
    if (!Type) return nullptr;
    // DX-5: the whole annotation, for a span that points at it. Only an
    // annotation has an end; an omitted type leaves TypeLoc without one.
    TypeLoc.EndLine = Lex().PrevTokEndLine;
    TypeLoc.EndCol = Lex().PrevTokEndCol;
  } else {
    Type = std::make_shared<BuiltinTypeRepr>(BuiltinTypeRepr::Which::Guess, SourceLocation{0, 0});
  }

  // 'void' has no meaning as a variable's type (see isDisallowedVoidType's
  // doc comment for why this must be caught here rather than left to a
  // later pass -- it isn't a style nit, it's a compiler hang).
  if (isDisallowedVoidType(Type.get())) {
    LogErrorAt(TypeLoc, ErrCode::VoidTypeNotAllowed,
               "I cannot give a variable the type `void`."
               "\n  Hint: Use `void` only as a function's return "
               "type, as in `fn f(): void { ... }`. Give `" +
                   Name + "` a real type instead, such as `int`, `string` or a "
                   "struct name.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  if (Parser().CurTok != TOK_ASSIGN) {
    if (const auto *AT = reprAs<ArrayTypeRepr>(Type.get())) {
      int ArraySize = AT->sizeParam().empty() ? AT->size() : ArrayType::kSymbolicSize;
      TypeReprPtr ElemType = AT->element();

      if (Parser().CurTok != ';') {
        LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this array declaration.", SLM::ErrorCategory::DECLARATION, MissingSemicolonHints());
        return nullptr;
      }
      getNextToken(); // eat ';'
      auto Decl = std::make_unique<ArrayDeclExprAST>(NameLoc, Name, ElemType, ArraySize, std::vector<std::unique_ptr<ExprAST>>(), nullptr, IsImmutable);
      Decl->TypeLoc = TypeLoc;
      Decl->SizeParam = AT->sizeParam();
      return Decl;
    }

    // SEM-004 (F-INIT-1, FREEZE.md §6.4): no synthesized default for ANY
    // type, uniformly. A declaration without an initializer leaves the
    // variable statically unassigned; DefiniteAssignmentPass (Analysis.cpp)
    // is what catches a read before it's assigned, for every type, not just
    // the primitives Mechanism A already covered. `guess` still has nothing
    // to infer from here regardless -- TypeChecker::visitVarDecl raises that
    // diagnostic ("'guess' needs an initializer to infer from.", SEM-003
    // §11.6) against this same null-Init declaration.
    std::unique_ptr<ExprAST> Init = nullptr;
    if (Parser().CurTok != ';') {
      LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this variable declaration.", SLM::ErrorCategory::DECLARATION, MissingSemicolonHints());
      return nullptr;
    }
    getNextToken(); // eat ';'
    return std::make_unique<VarDeclExprAST>(Loc, Name, NameLoc, Type, std::move(Init), IsImmutable, false, TypeLoc);
  }
  getNextToken(); // eat '='

  if (const auto *AT = reprAs<ArrayTypeRepr>(Type.get())) {
    int ArraySize = AT->sizeParam().empty() ? AT->size() : ArrayType::kSymbolicSize;
    TypeReprPtr ElemType = AT->element();

    std::vector<std::unique_ptr<ExprAST>> InitList;
    std::optional<int64_t> RangeStart;
    std::unique_ptr<ExprAST> InitExpr = nullptr;
    if (Parser().CurTok == '[') {
      getNextToken(); // eat '['

      if (Parser().CurTok != ']') {
        while (true) {
          auto Expr = ParseExpression();
          if (!Expr)
            return nullptr;
          InitList.push_back(std::move(Expr));

          if (Parser().CurTok == ']')
            break;
          if (Parser().CurTok != ',') {
            LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `,` or a `]` in this array initializer list.", SLM::ErrorCategory::ARRAY_ERROR);
            return nullptr;
          }
          getNextToken(); // eat ','
        }
      }
      getNextToken(); // eat ']'

      // `mut nums: int[] = [10, 20, 30];` -- the literal gives the array its
      // size: this IS `int[3]`, an owned array with value semantics, exactly
      // as if the 3 had been written (and the type `guess` infers from the
      // same literal). `int[]` stays a view only when initialized from an
      // existing array (`= a`, `= a[1..]`), which has storage to share; a
      // literal has none until this declaration gives it some. Only the
      // outermost size is inferred -- an inner `[]` is still E140.
      if (ArraySize == -1) {
        if (InitList.empty()) {
          LogErrorAt(NameLoc, ErrCode::InvalidArraySize,
                     "An empty literal gives `" + Name +
                         "` no size, and an array needs at least one element.\n  Hint: Give `" + Name + "` a size or a first element: `mut " + Name + ": int[3] = [0, 0, 0];` or `[1]`.",
                     SLM::ErrorCategory::ARRAY_ERROR);
          return nullptr;
        }
        ArraySize = static_cast<int>(InitList.size());
      }
    } else {
      InitExpr = ParseValue();
      if (!InitExpr)
        return nullptr;
      const auto *Range = dynamic_cast<const FuncCallExprAST *>(InitExpr.get());
      if (Range && Range->IsRange && AT->sizeParam().empty()) {
        RangeStart = SizeArrayFromRange(*Range, Name, NameLoc, ArraySize);
        if (!RangeStart)
          return nullptr;
      }
    }
    if (Parser().CurTok != ';') {
      LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this statement.", SLM::ErrorCategory::SYNTAX_ERROR, MissingSemicolonHints());
      return nullptr;
    }
    getNextToken(); // eat ';'
    auto Decl = std::make_unique<ArrayDeclExprAST>(NameLoc, Name, ElemType, ArraySize, std::move(InitList), std::move(InitExpr), IsImmutable);
    Decl->TypeLoc = TypeLoc;
    Decl->SizeParam = AT->sizeParam();
    Decl->RangeStart = RangeStart;
    return Decl;
  }

  auto Init = ParseValue();
  if (!Init) return nullptr;

  if (Parser().CurTok != ';') {
    LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon, "I expected a `;` after this statement.", SLM::ErrorCategory::SYNTAX_ERROR, MissingSemicolonHints());
    return nullptr;
  }
  getNextToken(); // eat ';'
  return std::make_unique<VarDeclExprAST>(Loc, Name, NameLoc, Type, std::move(Init), IsImmutable, true, TypeLoc);
}



// ParseReturnExpr - called when CurTok == TOK_RETURN.
// Parses: return;   or   return <expr>;
std::unique_ptr<ExprAST> ParseReturnExpr() {
  SourceLocation RetLoc = Lex().CurLoc;
  getNextToken();

  if (Parser().CurTok == ';' || Parser().CurTok == '}' || Parser().CurTok == TOK_EOF) {
    return std::make_unique<ReturnExprAST>(RetLoc, nullptr);
  }
  auto Val = ParseValue();
  if (!Val)
    return nullptr;
  return std::make_unique<ReturnExprAST>(RetLoc, std::move(Val));
}

// ParseDeferStmt - called when CurTok == TOK_DEFER.
// Parses: defer <statement>
// Dispatched from ParsePrimaryBase() at the same level as
// TOK_RETURN/TOK_BREAK/TOK_CONTINUE (LANG-003, ARCHITECTURE_OVERHAUL.md §8)
// -- deliberately NOT its own statement-loop special case in ParseBlock(),
// unlike TOK_MUTABLE/TOK_EXPORT/TOK_EXTERN just above. Those need their own
// branch because they consume their own trailing ';' internally; `defer`
// doesn't need to (its wrapped statement is a single ParseExpression() call,
// same shape return/break/continue already have), so it can ride the SAME
// generic ParseExpression()-then-';' fallback every ordinary statement uses.
// That, in turn, is what makes a stray top-level `defer ...;` get rejected
// by main.cpp's existing "statements are not allowed outside of a function"
// check with zero extra plumbing -- the same protection return/break/
// continue already get there.
std::unique_ptr<ExprAST> ParseDeferStmt() {
  SourceLocation KeywordLoc = Lex().CurLoc;
  getNextToken(); // eat 'defer'

  // `defer defer s;` would register `s` while the block is already leaving,
  // at an exit that has passed: a deferred statement is never a `defer`.
  if (Parser().CurTok == TOK_DEFER) {
    SourceLocation InnerLoc = Lex().CurLoc;
    getNextToken();
    SyntaxError E(InnerLoc, ErrCode::UnexpectedToken,
                  "I cannot defer a `defer`: a deferred statement runs while its "
                  "block is leaving, too late to register another.",
                  "Remove one `defer`, so the statement after it runs once when "
                  "the block exits.");
    E.withLabel("a second `defer`");
    E.withTokenFixIt(InnerLoc, "defer", "", TurfError::EatBlanks::After)
        .withFixReason("One `defer` already runs the statement at the block's exit.");
    E.raise();
    return nullptr;
  }

  auto Stmt = ParseExpression();
  if (!Stmt)
    return nullptr;
  return std::make_unique<DeferExprAST>(KeywordLoc, std::move(Stmt));
}
