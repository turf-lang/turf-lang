#ifndef PARSER_INTERNAL_H
#define PARSER_INTERNAL_H

// Private, implementation-only forward declarations shared across the 5
// ParserCore/Literal/Stmt/Decl/Module.cpp files (the split of the original
// monolithic Parser.cpp -- see docs/architecture/compiler_pipeline.md).
// NOT part of the compiler's public interface (that's Parser.h) -- these
// exist only so the mutually-recursive descent parser can call across the
// 5 translation units it's now spread across. Mirrors the forward-decl
// block that used to sit at the top of the single Parser.cpp file, plus a
// few functions that were `static` there but need external linkage now
// that a caller lives in a different file.

#include "frontend/AST.h"
#include "frontend/Parser.h"

#include <memory>

// Defined in ParserCore.cpp
TypeReprPtr ParseType();
// A type-argument list `<T1, T2, ...>`, CurTok at its '<' (ParserCore.cpp).
bool ParseTypeArgList(std::vector<TypeReprPtr> &TypeArgs);
bool isDisallowedVoidType(const TypeRepr *T);

// DX-7 (ParserStmt.cpp): `int x` where Turf writes `x: int`, CurTok at the
// type. `What` is "variable", "parameter" or "field"; ModifierWritten says
// whether `mut`/`immut` is already there. True when it reported.
bool ReportTypeBeforeName(const char *What, bool ModifierWritten);
// DX-7 (ParserCore.cpp): an unclosed `(` at OpenLoc, CurTok where the
// parser gave up. Always raises.
void ReportUnclosedParen(const SourceLocation &OpenLoc, const std::string &Msg);
// DX-7 (ParserStmt.cpp): `) -> int` where `): int` goes. True when it reported.
bool ReportArrowReturnType();
// `func`, `def`, `fun`: another language's `fn` (ParserCore.cpp).
bool IsForeignFunctionWord(const std::string &Word);

// Defined in ParserLiteral.cpp
std::unique_ptr<ExprAST> ParseNumberExpr(bool IsInteger);
std::unique_ptr<ExprAST> ParseBoolExpr();
std::unique_ptr<ExprAST> ParseCharExpr();
std::unique_ptr<ExprAST> ParseStringExpr();
std::unique_ptr<ExprAST> ParseNullExpr();
std::unique_ptr<ExprAST> ParsePostfixExpression(std::unique_ptr<ExprAST> Base);

// Defined in ParserStmt.cpp
std::unique_ptr<ExprAST> ParseBlock();
std::unique_ptr<ExprAST> ParseIfExpr();
std::unique_ptr<ExprAST> ParseWhileExpr();
std::unique_ptr<ExprAST> ParseDoWhileExpr();
std::unique_ptr<ExprAST> ParseForExpr();
std::unique_ptr<ExprAST> ParseCompareExpr();
// The source from @p Start up to the last token read.
SourceLocation spanFrom(const SourceLocation &Start);
std::unique_ptr<ExprAST> ParseLetStatement(bool IsImmutable);
std::unique_ptr<ExprAST> ParseReturnExpr();
std::unique_ptr<ExprAST> ParseDeferStmt();
std::unique_ptr<ExprAST> ParseUnsafeExpr();
// The post-'unsafe' half of ParseUnsafeExpr() -- see its own doc comment
// (ParserStmt.cpp) for why this is split out (LANG-002's capability-pragma
// lookahead in ParserModule.cpp needs it too).
std::unique_ptr<ExprAST> ParseUnsafeBlockBody(SourceLocation KeywordLoc);

// Defined in ParserDecl.cpp
//
// Saves, clears and restores ParserState::FuncUsesTry (Parser.h) around one
// function body.
struct FuncBodyTryScope {
  bool Saved;
  FuncBodyTryScope() : Saved(Parser().FuncUsesTry) { Parser().FuncUsesTry = false; }
  bool used() const { return Parser().FuncUsesTry; }
  ~FuncBodyTryScope() { Parser().FuncUsesTry = Saved; }
};
std::unique_ptr<ExprAST> ParseStructDecl();
std::unique_ptr<ExprAST> ParseEnumDecl();
std::unique_ptr<ExprAST> ParseMachineDecl();
std::unique_ptr<ExprAST> ParseErrorDecl();
std::unique_ptr<ExprAST> ParseExternDecl();
std::unique_ptr<ExprAST> ParseExportDecl();
// SY-5: a module constant after `pub`/`public`/`export` (IsPublic) or with
// none (private); CurTok is the `immut`/`mut`.
std::unique_ptr<ExprAST> ParseModuleConstant(SourceLocation StartLoc, bool IsPublic,
                                             const std::string &Spelling);
// `StaticLoc` is where a `static` written in front was (`static fn T.m()`,
// SY-4); Line 0 when there was none.
// `AsLambda` (F-1 phase 1): CurTok is the `fn` of `fn(params): R { ... }` in
// an expression. The function gets LambdaName()'s name, is queued for
// hoisting (ReserveHoistedLambda()), and what is returned is a reference to it.
// ForeignKeywordLoc: the function was written with another language's word
// (`func`, `def`, `fun`), already reported and consumed; CurTok is its name.
std::unique_ptr<ExprAST> ParseFuncDef(bool HasCallerLocation = false,
                                      SourceLocation StaticLoc = {},
                                      bool AsLambda = false,
                                      SourceLocation ForeignKeywordLoc = {});
// SY-4: `static` at the start of a declaration, before `fn` (CurTok ==
// TOK_STATIC). `static pub fn` is E087 with a Fix that reorders the words.
std::unique_ptr<ExprAST> ParseStaticPrefixed();
std::unique_ptr<ExprAST> ParseOperatorDecl(bool HasCallerLocation = false);
std::unique_ptr<ExprAST> ParseVisibilityPrefixed();
// Called when CurTok == TOK_AT: one or more `@name(args)` annotations (plus the
// `@caller_location` decorator), then an optional `pub`, then the `fn` or
// `extern fn` they describe.
std::unique_ptr<ExprAST> ParseAnnotatedDecl();
// LEC-002/LEC-003: true (after reporting) if CurTok is `pub`/`public` or a lone
// `_` where a name is expected -- a reserved word, not a missing identifier.
bool RejectReservedWordAsName();

// Defined in ParserModule.cpp
std::unique_ptr<ExprAST> ParseImport();

#endif
