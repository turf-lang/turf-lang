/**
 * @file ParserLiteral.cpp
 * @brief Literal-expression parsers (number/bool/char/string/null) and postfix-expression parsing.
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
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Error.h"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>


/**
 * @brief Builds the literal's EXACT value from the lexer's own scan
 * (NumLitSpelling/NumLitClean/NumLitRadix, Lexer.h) -- SEM-001
 * (docs/archive/ARCHITECTURE_OVERHAUL.md §8). The lexer deliberately stays
 * LLVM-free (plain strings, no llvm::APSInt/APFloat -- see those globals'
 * own doc comment in Lexer.h), so this is the one place that actually
 * constructs the bignum value; lexical well-formedness (radix, separators,
 * exponent shape) was already fully validated in the lexer, so nothing
 * here needs to raise a diagnostic of its own.
 */
std::unique_ptr<ExprAST> ParseNumberExpr(bool IsInteger) {
  SourceLocation Loc = Lex().CurLoc;
  std::string Spelling = Lex().NumLitSpelling;
  std::unique_ptr<ExprAST> Result;

  if (IsInteger) {
    // NumLitClean holds just the radix digits (no prefix, no '_'). Bit
    // width: llvm::APInt::getBitsNeeded() plus a round-trip safety check --
    // construct at the reported width, and if the result's OWN sign bit
    // ends up set (meaning this plain, never-negative-in-source magnitude
    // would misread as negative), redo one bit wider. This is defensive
    // rather than trusting getBitsNeeded()'s exact signed-vs-unsigned
    // rounding convention, and cheap (runs once per literal token, not
    // once per digit). A literal is never negative here regardless -- `-5`
    // parses as UnaryExprAST('-', NumberExprAST(5)), unchanged by SEM-001
    // (see this function's own doc comment: folding a literal unary minus
    // into the literal itself, per §10.2's `-9223372036854775808` example,
    // is explicitly deferred to whichever group actually enforces
    // representability against a destination type).
    unsigned Bits =
        std::max(64u, llvm::APInt::getBitsNeeded(Lex().NumLitClean, Lex().NumLitRadix));
    llvm::APInt Magnitude(Bits, Lex().NumLitClean, Lex().NumLitRadix);
    if (Magnitude.isNegative()) {
      Bits += 1;
      Magnitude = llvm::APInt(Bits, Lex().NumLitClean, Lex().NumLitRadix);
    }
    llvm::APSInt Exact(std::move(Magnitude), /*isUnsigned=*/false);
    Result = std::make_unique<NumberExprAST>(std::move(Exact), Spelling, Loc);
  } else {
    llvm::APFloat Value(llvm::APFloat::IEEEdouble());
    bool Overflowed = false;
    auto StatusOrErr =
        Value.convertFromString(Lex().NumLitClean, llvm::APFloat::rmNearestTiesToEven);
    if (StatusOrErr) {
      Overflowed = (*StatusOrErr & llvm::APFloat::opOverflow) != 0;
    } else {
      // The lexer already validated this is a syntactically well-formed
      // decimal float (digits, at most one '.', a well-formed optional
      // exponent) -- convertFromString() failing here would mean the
      // lexer's own grammar and LLVM's disagree about what's parseable,
      // i.e. a compiler bug, not a user mistake. Consume the error (rather
      // than let it propagate as an unhandled llvm::Error, which aborts
      // the process) and fall back to +0.0 for this one literal instead of
      // crashing the compiler over source that followed this language's
      // own documented grammar.
      llvm::consumeError(StatusOrErr.takeError());
    }
    Result = std::make_unique<NumberExprAST>(std::move(Value), Overflowed,
                                             Spelling, Loc);
  }

  getNextToken(); // consume the number
  return Result;
}

std::unique_ptr<ExprAST> ParseBoolExpr() {
  bool SavedBoolVal = Lex().BoolVal;
  getNextToken();
  return std::make_unique<BoolExprAST>(SavedBoolVal);
}

std::unique_ptr<ExprAST> ParseCharExpr() {
  auto Result = std::make_unique<CharExprAST>(Lex().CharVal);
  getNextToken();
  return Result;
}

std::unique_ptr<ExprAST> ParseStringExpr() {
  auto Result = std::make_unique<StringExprAST>(Lex().StringVal);
  getNextToken();
  return Result;
}

std::unique_ptr<ExprAST> ParseNullExpr() {
  auto Result = std::make_unique<NullExprAST>(Lex().CurLoc);
  getNextToken();
  return Result;
}

std::unique_ptr<ExprAST> ParsePostfixExpression(std::unique_ptr<ExprAST> Base) {
  // LEC-004: ParsePattern() arms this for the ONE primary that starts a
  // `matches` header. `E::V(` there is an error-variant pattern whose argument
  // list holds patterns (`_`, `..`, `Name { .. }`), not expressions, so this
  // stops at the '(' and leaves it for ParsePattern() to read. Taken at entry
  // so it covers exactly the first primary whatever follows it.
  const bool StopAtPatternCall = Parser().PatternHeadCallPending;
  Parser().PatternHeadCallPending = false;

  // A postfix chain is parsed by this LOOP, not by recursion, so
  // ParseRecursionGuard never saw it -- yet each link wraps the previous one,
  // so `0` followed by 100000 `--` is an AST 100000 deep and the first
  // recursive visitor (the type checker, found by the REL-004 fuzzer) overflows
  // the C++ stack: a segfault where a clean E111 belongs. Every link therefore
  // counts against the same depth budget as nesting does, and gives it back
  // when the chain ends.
  struct ChainDepth {
    int Links = 0;
    ~ChainDepth() { Parser().RecursionDepth -= Links; }
  } Chain;

  while (true) {
    ++Parser().RecursionDepth;
    ++Chain.Links;
    if (Parser().RecursionDepth > MaxParseRecursionDepth) {
      LogErrorAt(Lex().CurLoc, ErrCode::NestingTooDeep,
                 "I cannot parse this expression because it is nested too deeply."
                 "\n  Hint: Shorten the long chain of `.`, `[]`, `()` or `++`/`--`.",
                 SLM::ErrorCategory::SYNTAX_ERROR);
      return nullptr;
    }
    if (StopAtPatternCall && Parser().CurTok == '(' &&
        dynamic_cast<ScopeAccessExprAST *>(Base.get()))
      return Base;

    if (Parser().CurTok == '[') {
      SourceLocation Loc = Lex().CurLoc;
      getNextToken();
      // `[start..end]` (either bound optional) is a slice. A `..` right
      // after '[' or after the first expression is what tells it apart from
      // an index -- `..` is never an operator inside an expression, so
      // ParseExpression() always stops in front of it.
      std::unique_ptr<ExprAST> Index;
      SourceLocation IndexLoc = Lex().CurLoc;
      if (Parser().CurTok != TOK_RANGE) {
        Index = ParseExpression();
        if (!Index)
          return nullptr;
        IndexLoc.EndLine = Lex().PrevTokEndLine;
        IndexLoc.EndCol = Lex().PrevTokEndCol;
      }
      if (Parser().CurTok == TOK_RANGE) {
        getNextToken(); // eat '..'
        std::unique_ptr<ExprAST> End;
        if (Parser().CurTok != ']') {
          End = ParseExpression();
          if (!End)
            return nullptr;
        }
        if (Parser().CurTok != ']') {
          LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter,
                     "I expected a `]` to close the slice, as in `arr[1..3]`.",
                     SLM::ErrorCategory::SYNTAX_ERROR);
          return nullptr;
        }
        getNextToken();
        Base = std::make_unique<SliceExprAST>(Loc, std::move(Base),
                                              std::move(Index), std::move(End));
        continue;
      }
      if (Parser().CurTok != ']') {
        LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `]` to close the array index.", SLM::ErrorCategory::SYNTAX_ERROR);
        return nullptr;
      }
      getNextToken();
      // A diagnostic about an index points at the index, `-4` in `a[-4]`.
      Base = std::make_unique<ArrayAccessExprAST>(IndexLoc, std::move(Base),
                                                  std::move(Index));
    } else if (Parser().CurTok == '(') {
      SourceLocation Loc = Lex().CurLoc;
      getNextToken();
      std::vector<std::unique_ptr<ExprAST>> Args;
      CallArgSpans Spans;
      while (Parser().CurTok != ')' && Parser().CurTok != TOK_EOF) {
        const SourceLocation ArgStart = Lex().CurLoc;
        auto Arg = ParseExpression();
        if (!Arg)
          return nullptr;
        Spans.Args.push_back({ArgStart.Line, ArgStart.Col, Lex().PrevTokEndLine,
                              Lex().PrevTokEndCol});
        Args.push_back(std::move(Arg));
        if (Parser().CurTok == ',')
          getNextToken();
        else if (Parser().CurTok != ')')
          break;
      }
      if (Parser().CurTok != ')') {
        LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `)` to close the function call.", SLM::ErrorCategory::SYNTAX_ERROR);
        return nullptr;
      }
      Spans.CloseLine = Lex().CurLoc.Line;
      Spans.CloseCol = Lex().CurLoc.Col;
      Spans.File = Lex().CurLoc.Filename;
      getNextToken();
      // Struct initialization now uses brace syntax: Point { x: 10, y: 20 }
      // Positional Point(10, 20) is no longer valid; treat as a regular call.
      // A diagnostic about a call points at what is called: `add` in
      // `add(1, 2)`, `print` in `io::print(...)`; the `(` only when the
      // callee is an expression with no name of its own.
      if (const auto *V = dynamic_cast<const VariableExprAST *>(Base.get()))
        Loc = V->getLoc();
      else if (const auto *S = dynamic_cast<const ScopeAccessExprAST *>(Base.get()))
        Loc = S->getRightLoc();
      auto Call = std::make_unique<FuncCallExprAST>(Loc, std::move(Base),
                                                    std::move(Args));
      Call->ArgSpans = std::move(Spans);
      Base = std::move(Call);
    } else if (Parser().CurTok == '.') {
      getNextToken();
      if (Parser().CurTok != TOK_IDENTIFIER) {
        LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a method name after `.`.", SLM::ErrorCategory::SYNTAX_ERROR);
        return nullptr;
      }
      std::string MethodName = Lex().IdentifierStr;
      SourceLocation MethodLoc = Lex().CurLoc;
      getNextToken();
      // LG-2: `obj.method::<T>(...)`, type arguments for a generic function
      // called through UFCS. `::` then `<` begins nothing else.
      std::vector<TurfTypePtr> MethodTypeArgs;
      if (Parser().CurTok == TOK_SCOPE && peekToken(0) == '<') {
        getNextToken(); // eat '::'
        if (!ParseTypeArgList(MethodTypeArgs))
          return nullptr;
        if (Parser().CurTok != '(') {
          LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter,
                     "I expected a `(` after the type arguments of `" + MethodName + "`."
                     "\n  Hint: Write type arguments on a method only in a "
                     "call, as in `x." + MethodName + "::<int>(...)`.",
                     SLM::ErrorCategory::SYNTAX_ERROR);
          return nullptr;
        }
      }
      if (Parser().CurTok == '(') {
        getNextToken(); // eat '('
        std::vector<std::unique_ptr<ExprAST>> Args;
        CallArgSpans Spans;
        if (Parser().CurTok != ')') {
          while (true) {
            const SourceLocation ArgStart = Lex().CurLoc;
            if (auto Arg = ParseExpression()) {
              Spans.Args.push_back({ArgStart.Line, ArgStart.Col,
                                    Lex().PrevTokEndLine, Lex().PrevTokEndCol});
              Args.push_back(std::move(Arg));
            } else {
              return nullptr;
            }
            if (Parser().CurTok == ')')
              break;
            if (Parser().CurTok != ',') {
              LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `)` or a `,` in this argument list.", SLM::ErrorCategory::SYNTAX_ERROR);
              return nullptr;
            }
            getNextToken();
          }
        }
        Spans.CloseLine = Lex().CurLoc.Line;
        Spans.CloseCol = Lex().CurLoc.Col;
        Spans.File = Lex().CurLoc.Filename;
        getNextToken(); // eat ')'
        // A diagnostic about a member points at its name, not the `.`.
        auto Call = std::make_unique<MethodCallExprAST>(
            MethodLoc, std::move(Base), MethodName, MethodLoc, std::move(Args));
        Call->TypeArgs = std::move(MethodTypeArgs);
        Call->ArgSpans = std::move(Spans);
        Base = std::move(Call);
      } else {
        if (MethodName == "length") {
          Base = std::make_unique<MethodCallExprAST>(
              MethodLoc, std::move(Base), "length", MethodLoc,
              std::vector<std::unique_ptr<ExprAST>>{});
        } else {
          Base = std::make_unique<FieldAccessExprAST>(MethodLoc, std::move(Base),
                                                      MethodName, MethodLoc);
        }
      }
    } else if (Parser().CurTok == TOK_PLUS_PLUS || Parser().CurTok == TOK_MINUS_MINUS) {
      int OpType = Parser().CurTok;
      SourceLocation OpLoc = Lex().CurLoc;
      getNextToken();
      char Op = (OpType == TOK_PLUS_PLUS) ? '+' : '-';
      Base = std::make_unique<PostfixExprAST>(OpLoc, Op, std::move(Base));
    } else {
      break;
    }
  }
  return Base;
}
