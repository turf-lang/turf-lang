/**
 * @file ParserDecl.cpp
 * @brief Top-level declaration parsers: struct, enum, error, extern, export, fn, operator.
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
#include "frontend/TestRegistry.h"
#include "frontend/AST.h"
#include "analysis/Algorithms.h"
#include "sema/Builtins.h"
#include "codegen/Codegen.h"
#include "diagnostics/CompilerFix.h"
#include "diagnostics/Errors.h"
#include "frontend/Lexer.h"
#include "diagnostics/SuggestionIndex.h"
#include "resolve/SymbolTable.h"
#include "frontend/ParserInternal.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include <cassert>
#include <cstdlib>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct SymbolScopeGuard {
  bool Active;
  SymbolScopeGuard(bool ShouldEnter) : Active(ShouldEnter) {
    if (Active && Symbols()) Symbols()->EnterScope();
  }
  ~SymbolScopeGuard() {
    if (Active && Symbols()) Symbols()->ExitScope();
  }
};


// NOTE: ParseVarDecl()/ParseVarDeclBody() (a "bare `int x = 5;` with no
// mutable/immutable keyword" declaration path) used to live here and have
// since been removed: they had zero callers anywhere in the codebase --
// ParsePrimaryBase()'s TOK_TYPE_INT/TOK_TYPE_DOUBLE/TOK_TYPE_STRING/
// TOK_TYPE_BOOL cases (see above) already redirect that exact syntax to a
// "Expected 'mutable' or 'immutable' to begin a declaration." error instead
// of ever reaching these functions. ParseLetStatement() is the only variable-
// declaration entry point actually reachable from the grammar.

// ParseStructDecl - called when CurTok == TOK_STRUCT.
std::unique_ptr<ExprAST> ParseStructDecl() {
  SourceLocation Loc = Lex().CurLoc;
  getNextToken(); // eat 'struct'
  if (RejectReservedWordAsName())
    return nullptr;
  if (Parser().CurTok != TOK_IDENTIFIER) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a struct name after `struct`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  std::string Name = Lex().IdentifierStr;
  SourceLocation NameLoc = Lex().CurLoc;
  getNextToken();

  std::vector<std::string> TypeParams;
  if (Parser().CurTok == '<') {
    getNextToken(); // eat '<'
    while (Parser().CurTok == TOK_IDENTIFIER) {
      TypeParams.push_back(Lex().IdentifierStr);
      getNextToken();
      if (Parser().CurTok == TOK_COLON) {
        LogErrorAt(Lex().CurLoc, ErrCode::SizeParameter,
                   "The type parameters of a struct are types, and `" + TypeParams.back() +
                       ":` declares a size parameter, which only a function can have."
                       "\n  Hint: Give the struct a fixed-size array field "
                       "such as `items: T[8]`, or a `List<T>`.",
                   SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
      if (Parser().CurTok == ',') {
        getNextToken();
      } else {
        break;
      }
    }
    if (Parser().CurTok != '>') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `>` after the generic type parameters.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat '>'
  }

  // Push scope to allow ParseType to resolve generic parameters WHILE
  // parsing the struct's own field list -- but only for that; the struct's
  // own final registration below must happen in the OUTER (persistent)
  // scope, once Guard has already popped this temporary one. See the
  // comment at the registration call below for why.
  std::vector<WrittenField> Fields;
  {
    SymbolScopeGuard Guard(!TypeParams.empty());
    if (Symbols() && !TypeParams.empty()) {
      for (const auto &TP : TypeParams) {
        Symbols()->RegisterType(TP, TypeTable::param(TP));
      }
    }

    if (Parser().CurTok != '{') {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter, "I expected a `{` after the struct name.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat '{'

    while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
    // LEC-002: `pub x: int` / `public x: int`. A field is private unless it
    // says so, even inside a `pub struct` (FREEZE.md §6.15) -- that is what
    // lets `List<T>.data` be hidden while the struct itself is public.
    VisibilityMark FieldVis;
    if (Parser().CurTok == TOK_PUB) {
      FieldVis = {true, Lex().CurLoc};
      getNextToken(); // eat 'pub'/'public'
    }
    // New syntax: name: type
    if (Parser().CurTok != TOK_IDENTIFIER) {
      if (ReportTypeBeforeName("field", false))
        return nullptr;
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a field name in this struct definition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    std::string FieldName = Lex().IdentifierStr;
    SourceLocation FieldNameLoc = Lex().CurLoc;
    getNextToken(); // eat field name

    // Reject a field name reused from earlier in this same struct. Without
    // this, TurfStructType::getFieldIndex()'s linear search silently binds
    // every access to the FIRST match, so the later duplicate's type is
    // permanently unreachable -- a typo like accidentally repeating a field
    // name previously compiled with zero diagnostics.
    for (const auto &Existing : Fields) {
      if (Existing.Name == FieldName) {
        LogErrorAt(FieldNameLoc, ErrCode::DuplicateMember,
                   "Struct `" + Name + "` already has a field named `" +
                       FieldName + "`."
                       "\n  Hint: Rename one of the two fields, because field names must be unique within a "
                       "struct.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
    }

    if (Parser().CurTok != TOK_COLON) {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingColon,
                 "I expected a `:` after the field name `" + FieldName +
                     "` in this struct definition, as in `name: type`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat ':'

    SourceLocation FieldTypeLoc = Lex().CurLoc;
    TypeReprPtr FieldType = ParseType();
    if (!FieldType)
      return nullptr;

    // See isDisallowedVoidType()'s doc comment: 'void' as a field's type is
    // not caught by anything downstream and silently produces a struct LLVM
    // can't actually lay out correctly.
    if (isDisallowedVoidType(FieldType.get())) {
      LogErrorAt(FieldTypeLoc, ErrCode::VoidTypeNotAllowed,
                 "I cannot give a struct field the type `void`."
                 "\n  Hint: Use `void` only as a function's return "
                 "type. Give the field `" +
                     FieldName + "` a real type instead.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }

    Fields.push_back({FieldName, std::move(FieldType), FieldNameLoc, FieldTypeLoc, FieldVis});

    if (Parser().CurTok == ',') {
      getNextToken();
    } else if (Parser().CurTok != '}') {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `,` or a `}` after this field definition.\n  Hint: Separate struct fields with `,`, as in `x: int, y: int`, and put a `,` after the field on the line above this one.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
  }

  if (Parser().CurTok != '}') {
    LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `}` to close this struct definition.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '}'
  } // end of Guard's scope -- see the comment above its declaration.

  // Register the struct type in the OUTER (persistent) scope, now that
  // Guard has already popped the temporary generic-type-parameter scope.
  // For generics, fields use TurfGenericParamType which compiles to void*.
  //
  // This registration used to happen INSIDE Guard's scope (before it was
  // moved out into its own block above) -- meaning it got POPPED along with
  // the temporary generic-params scope the instant this function returned,
  // so ANY generic struct's own name became permanently unlookupable via
  // Symbols()->LookupType() immediately after being parsed.
  // Confirmed via `struct Box<T> { val: T* }` followed later by
  // `Box { val: null }` in the same file: Codegen's
  // StructInitExprAST::codegen() failed with "Unknown struct type 'Box'"
  // even though the struct had just been declared. Non-generic structs
  // (empty TypeParams, Guard's SymbolScopeGuard is a no-op) were never
  // affected by this.
  //
  // FDN-003: registered (and the node named) under the TYPE IDENTITY, not
  // the spelling -- `json`'s `Parser` is `json::Parser`, a main-file
  // `Parser` stays `Parser`, and the two no longer overwrite each other
  // here. See TypeIdentity (Types.h).
  std::string Identity = TypeIdentity::make(CurrentParseModule(), Name);
  // Provisional: the fields as the parser alone can read them. The Resolver
  // registers the resolved ones in their place (registerResolvedFields()).
  auto SType = std::make_shared<TurfStructType>(Identity, lowerSyntax(Fields), TypeParams);
  // A second declaration of the same identity is E034 (the Resolver's
  // visitStructDecl()); it does not replace the first one's fields, which
  // the rest of the program goes on being checked against (DX-8).
  auto [First, IsNew] = Parser().StructDeclaredAt.emplace(Identity, Loc);
  const bool SameDeclaration = First->second.Line == Loc.Line && First->second.Col == Loc.Col;
  if (Symbols() && (IsNew || SameDeclaration)) {
    Symbols()->RegisterGlobalType(Identity, SType);
  }

  return std::make_unique<StructDeclExprAST>(Loc, Identity, NameLoc, Fields, TypeParams);
}

// The fields a variant carries, `(name: Type, ...)`, after its name: an error
// type's (LEC-004) or an enum's (F-14b). None is no error; false is one, reported.
static bool ParseVariantFields(const std::string &Name, WrittenErrorVariant &Info) {
  if (Parser().CurTok == '(') {
    getNextToken(); // eat '('
    if (Parser().CurTok == ')') {
      ErrorPayloadError(
          Info.Loc,
          "`" + Name + "::" + Info.Name + "` has empty parentheses.",
          "Write a variant with no fields without parentheses: `" +
              Info.Name + "`. List each field as `name: Type`: `" +
              Info.Name + "(path: string)`.")
          .raise();
      return false;
    }
    while (Parser().CurTok != ')') {
      if (Parser().CurTok != TOK_IDENTIFIER) {
        ErrorPayloadError(
            Lex().CurLoc,
            "I expected a field name in `" + Name + "::" + Info.Name + "`.",
            "Write each payload field as `name: Type`, separated by commas: `" +
                Info.Name + "(path: string, mode: int)`.")
            .raise();
        return false;
      }
      WrittenPayloadField Field;
      Field.Name = Lex().IdentifierStr;
      Field.Loc = Lex().CurLoc;
      for (const auto &Prev : Info.Fields) {
        if (Prev.Name == Field.Name) {
          ErrorPayloadError(
              Field.Loc,
              "`" + Name + "::" + Info.Name + "` already has a field named `" +
                  Field.Name + "`.",
              "Rename one of the two fields, because field names must be unique within a variant.")
              .raise();
          return false;
        }
      }
      getNextToken(); // eat the field name
      if (Parser().CurTok != TOK_COLON) {
        ErrorPayloadError(
            Field.Loc,
            "I found no type for the field `" + Field.Name + "` of `" + Name + "::" + Info.Name +
                "`.",
            "Write the type after a colon: `" + Field.Name + ": string`.")
            .raise();
        return false;
      }
      getNextToken(); // eat ':'
      Field.TypeLoc = Lex().CurLoc;
      Field.Type = ParseType();
      if (!Field.Type)
        return false;
      Info.Fields.push_back(std::move(Field));

      if (Parser().CurTok == ',') {
        getNextToken();
      } else if (Parser().CurTok != ')') {
        LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `,` or a `)` after a payload field of `" +
                               Name + "::" + Info.Name + "`.",
                   SLM::ErrorCategory::DECLARATION);
        return false;
      }
    }
    getNextToken(); // eat ')'
  }
  return true;
}

// ParseEnumDecl - called when CurTok == TOK_ENUM.
std::unique_ptr<ExprAST> ParseEnumDecl() {
  SourceLocation Loc = Lex().CurLoc;
  getNextToken(); // eat 'enum'
  
  if (RejectReservedWordAsName())
    return nullptr;
  if (Parser().CurTok != TOK_IDENTIFIER) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected an enum name after `enum`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  std::string Name = Lex().IdentifierStr;
  const SourceLocation NameLoc = Lex().CurLoc;
  getNextToken();

  if (Parser().CurTok != '{') {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter, "I expected a `{` after the enum name.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '{'

  std::vector<std::string> Variants;
  std::vector<WrittenErrorVariant> Payloads;
  bool HasPayloads = false;
  while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
    if (Parser().CurTok == TOK_PUB) {
      // A variant is public exactly when its enum is (FREEZE.md §6.15).
      MisplacedVisibilityError(Lex().CurLoc, MisplacedVisibilityError::Where::OnEnumVariant).raise();
      return nullptr;
    }
    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a variant name in this enum definition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }

    // Reject a variant name reused from earlier in this same enum. Mirrors
    // the identical check ParseStructDecl already does for field names
    // (see its own doc comment just above the equivalent loop there).
    // Without this, a duplicate variant silently compiled: the underlying
    // integer values are still assigned positionally (first "Red" = 0,
    // second "Red" = 2 in `enum Color { Red, Green, Red }`), but every
    // NAMED reference to "Red" (`Color::Red`, a `matches Color::Red:` arm,
    // ...) always resolves to the LAST match, permanently orphaning the
    // first one -- it becomes a real, distinct enum value with no name that
    // can ever construct or match it again. Confirmed via
    // `enum Color { Red, Green, Red }`: `Color::Red to int` returns 2, not
    // 0, with zero diagnostic anywhere.
    std::string VariantName = Lex().IdentifierStr;
    SourceLocation VariantLoc = Lex().CurLoc;
    for (const auto &Existing : Variants) {
      if (Existing == VariantName) {
        LogErrorAt(VariantLoc, ErrCode::DuplicateMember,
                   "Enum `" + Name + "` already has a variant named `" +
                       VariantName + "`."
                       "\n  Hint: Rename one of the two variants, because variant names must be unique within an "
                       "enum.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
    }

    Variants.push_back(Lex().IdentifierStr);
    getNextToken(); // eat variant name
    WrittenErrorVariant Info;
    Info.Name = VariantName;
    Info.Loc = VariantLoc;
    if (!ParseVariantFields(Name, Info))
      return nullptr;
    HasPayloads |= !Info.Fields.empty();
    Payloads.push_back(std::move(Info));

    if (Parser().CurTok == ',') {
      getNextToken();
    } else if (Parser().CurTok != '}') {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `,` or a `}` after the variant name.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
  }

  if (Parser().CurTok != '}') {
    LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `}` to close this enum definition.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '}'

  // Register the enum type in Symbols() so that codegen can look it up
  // via Symbols()->LookupType(Name), mirroring how struct types are
  // registered during ParseStructDecl.
  // FDN-003: under the type identity -- see ParseStructDecl().
  std::string Identity = TypeIdentity::make(CurrentParseModule(), Name);
  TurfTypePtr EType;
  if (HasPayloads)
    EType = std::make_shared<TurfPayloadEnumType>(Identity, lowerSyntax(Payloads));
  else
    EType = std::make_shared<TurfEnumType>(Identity, Variants, TurfInt());
  if (Symbols()) {
    Symbols()->RegisterGlobalType(Identity, EType);
  }

  auto Decl = std::make_unique<EnumDeclExprAST>(Loc, Identity, Variants);
  Decl->NameLoc = NameLoc;
  if (HasPayloads)
    Decl->Payloads = std::move(Payloads);
  return Decl;
}

// ParseMachineDecl - called when CurTok == TOK_MACHINE.
// `machine Name { State -> State, ... }` -- see MachineDeclExprAST's doc
// comment (src/frontend/ASTDecl.h) for the overall design. States are declared
// implicitly by appearing on either side of an edge (no separate
// `{ State, State }` list) -- ordinal = first-appearance order, mirroring
// how enum variant order = ordinal today in ParseEnumDecl() above.
std::unique_ptr<ExprAST> ParseMachineDecl() {
  SourceLocation Loc = Lex().CurLoc;
  getNextToken(); // eat 'machine'

  if (RejectReservedWordAsName())
    return nullptr;
  if (Parser().CurTok != TOK_IDENTIFIER) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a machine name after `machine`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  std::string Name = Lex().IdentifierStr;
  const SourceLocation NameLoc = Lex().CurLoc;
  getNextToken();

  if (Parser().CurTok != '{') {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter, "I expected a `{` after the machine name.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '{'

  std::vector<std::string> States;
  std::vector<MachineEdge> Edges;
  std::map<std::string, std::set<std::string>> EdgeSet; // adjacency, also used for duplicate-edge detection

  while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
    if (Parser().CurTok == TOK_PUB) {
      MisplacedVisibilityError(Lex().CurLoc, MisplacedVisibilityError::Where::OnMachineState).raise();
      return nullptr;
    }
    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a state name in this machine definition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    std::string From = Lex().IdentifierStr;
    SourceLocation EdgeLoc = Lex().CurLoc;
    getNextToken(); // eat From

    if (Parser().CurTok != TOK_ARROW) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword, "I expected `->` after the state name in this machine definition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat '->'

    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a target state name after `->` in this machine definition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    std::string To = Lex().IdentifierStr;
    getNextToken(); // eat To

    // Reject the same edge declared twice in one machine block. Mirrors
    // ParseEnumDecl()'s duplicate-variant check just above -- same
    // reasoning: harmless to the adjacency set either way (it just absorbs
    // the repeat), but almost certainly a copy-paste mistake worth flagging
    // at parse time rather than silently accepting it.
    if (EdgeSet[From].count(To)) {
      LogErrorAt(EdgeLoc, ErrCode::DuplicateMember,
                 "Machine `" + Name + "` already declares a transition from `" +
                     From + "` to `" + To + "`."
                     "\n  Hint: Remove the duplicate transition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    EdgeSet[From].insert(To);
    Edges.push_back({From, To, EdgeLoc});

    // States are ordered by first appearance on either side of an edge --
    // linear scan, not std::find, to match this file's existing style for
    // small "have I seen this name yet" checks (see the duplicate-variant
    // loop in ParseEnumDecl() just above).
    for (const std::string &S : {From, To}) {
      bool Seen = false;
      for (const auto &Existing : States) {
        if (Existing == S) { Seen = true; break; }
      }
      if (!Seen) States.push_back(S);
    }

    if (Parser().CurTok == ',') {
      getNextToken();
    } else if (Parser().CurTok != '}') {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `,` or a `}` after the transition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
  }

  if (Parser().CurTok != '}') {
    LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `}` to close this machine definition.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '}'

  // Warn on any declared state with zero INCOMING edges -- see
  // UnreachableStateWarning's doc comment (src/diagnostics/ErrorsScope.h) for why
  // this is a warning, not an error, and its known false-positive on a
  // machine's legitimate start state. Computed here (not per-edge above)
  // since it needs the full edge set to know which states were ever a
  // target.
  {
    std::set<std::string> HasIncoming;
    for (const auto &[From, Tos] : EdgeSet)
      for (const auto &To : Tos)
        HasIncoming.insert(To);
    for (const std::string &S : States)
      if (!HasIncoming.count(S))
        UnreachableStateWarning(Loc, Name, S).warn();
  }

  // Register the machine type in Symbols() so that a parse-time
  // lookup elsewhere in the same file already sees it -- mirrors
  // ParseEnumDecl()'s identical registration just above.
  // FDN-003: under the type identity -- see ParseStructDecl().
  std::string Identity = TypeIdentity::make(CurrentParseModule(), Name);
  auto MType = std::make_shared<TurfMachineType>(Identity, States, EdgeSet);
  if (Symbols()) {
    Symbols()->RegisterGlobalType(Identity, MType);
  }

  auto Decl = std::make_unique<MachineDeclExprAST>(Loc, Identity, States, Edges);
  Decl->NameLoc = NameLoc;
  return Decl;
}

// ParseErrorDecl - called when CurTok == TOK_ERROR
// (docs/architecture/errors_and_recover.md). Parses either:
//   error Name;                                          -- bare form, sugar
//                                                            for a single
//                                                            implicit
//                                                            DEFAULT variant
//   error Name { Variant(f: type, ...), Variant2, ... }   -- braced form
// A variant's parenthesised field list is its typed payload (LEC-004,
// FREEZE.md §6.18): each entry is `name: Type`. Whether a field's TYPE is
// allowed (not an error type, not `!T`) is the Resolver's check -- only the
// Resolver can tell a type name from an error type name.
std::unique_ptr<ExprAST> ParseErrorDecl() {
  SourceLocation Loc = Lex().CurLoc;
  getNextToken(); // eat 'error'

  if (RejectReservedWordAsName())
    return nullptr;
  if (Parser().CurTok != TOK_IDENTIFIER) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected an error type name after `error`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  const SourceLocation ErrNameLoc = Lex().CurLoc;
  std::string Name = Lex().IdentifierStr;
  getNextToken();

  std::vector<WrittenErrorVariant> Variants;
  bool IsBareForm = false;

  if (Parser().CurTok == ';') {
    // Bare form: `error GeneralError;` -- sugar for a single implicit
    // DEFAULT variant (docs/architecture/errors_and_recover.md). Unlike the
    // braced form (which ends in '}', same as struct/enum), this form's own
    // trailing ';' is consumed HERE, not by the caller -- every top-level/block
    // statement loop in this file treats TOK_ERROR like TOK_STRUCT/
    // TOK_ENUM (a construct that must NOT be followed by a ';'), so if this
    // branch left the ';' unconsumed those loops would reject it as
    // "Unexpected ';'". Same self-terminating convention as TOK_EXPORT's
    // branch in ParseBlock().
    IsBareForm = true;
    Variants.push_back({"DEFAULT", {}, Loc});
    getNextToken(); // eat ';'

    // `error Name;` already fully declares the type (an implicit DEFAULT
    // variant) -- a braced variant list can't also follow right after it.
    // Reject this explicitly rather than returning a valid bare decl and
    // leaving the stray '{ ... }' block for the top-level dispatch loop to
    // misread as unrelated statement garbage (it used to surface as a
    // cascade of unrelated "expected a value"/"expected ';'" errors instead
    // of naming the actual rule that was broken).
    if (Parser().CurTok == '{') {
      LogErrorAt(Loc, ErrCode::InvalidErrorDeclaration,
                 "I cannot mix the bare `;` form of an `error` declaration with a "
                 "braced variant list."
                 "\n  Hint: Write either `error " + Name + ";` (bare, with a single "
                 "implicit `DEFAULT` variant) or `error " + Name +
                 " { Variant1, Variant2, ... }` (braced), not both.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
  } else if (Parser().CurTok == '{') {
    getNextToken(); // eat '{'

    // Variants follow ParseEnumDecl's loop, plus an optional payload field
    // list after the name (LEC-004).
    while (Parser().CurTok != '}' && Parser().CurTok != TOK_EOF) {
      if (Parser().CurTok == TOK_PUB) {
        MisplacedVisibilityError(Lex().CurLoc, MisplacedVisibilityError::Where::OnErrorVariant).raise();
        return nullptr;
      }
      if (Parser().CurTok != TOK_IDENTIFIER) {
        LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a variant name in this error type definition.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }

      // Reject a variant name reused from earlier in this same error type --
      // mirrors ParseEnumDecl's identical duplicate-variant check (see its
      // own doc comment for the exact bug this prevents: a later duplicate
      // silently orphaning the earlier one with no diagnostic anywhere).
      std::string VariantName = Lex().IdentifierStr;
      SourceLocation VariantLoc = Lex().CurLoc;
      for (const auto &Existing : Variants) {
        if (Existing.Name == VariantName) {
          LogErrorAt(VariantLoc, ErrCode::DuplicateMember,
                     "Error type `" + Name + "` already has a variant named `" +
                         VariantName + "`."
                         "\n  Hint: Rename one of the two variants, because variant names must be unique within an "
                         "error type.", SLM::ErrorCategory::DECLARATION);
          return nullptr;
        }
      }

      WrittenErrorVariant Info;
      Info.Name = VariantName;
      Info.Loc = VariantLoc;
      getNextToken(); // eat variant name

      if (!ParseVariantFields(Name, Info))
        return nullptr;
      Variants.push_back(std::move(Info));

      if (Parser().CurTok == ',') {
        getNextToken();
      } else if (Parser().CurTok != '}') {
        LogErrorAt(Lex().CurLoc, ErrCode::MissingComma, "I expected a `,` or a `}` after the error variant.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
    }

    if (Parser().CurTok != '}') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `}` to close this error type definition.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat '}'
  } else {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter,
               "I expected a `{` or a `;` after the error type name `" + Name + "`."
               "\n  Hint: Write `error Name;` (bare, with no variants) or "
               "`error Name { Variant1, Variant2, ... }`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // Register the error type in Symbols(), mirroring how struct/enum
  // types are registered during ParseStructDecl/ParseEnumDecl.
  // FDN-003: under the type identity -- see ParseStructDecl().
  std::string Identity = TypeIdentity::make(CurrentParseModule(), Name);
  // Provisional, like a struct's (ParseStructDecl()): the Resolver registers
  // the resolved payloads in its place (registerResolvedPayloads()).
  auto ErrType = std::make_shared<TurfUserErrorType>(Identity, lowerSyntax(Variants), IsBareForm);
  if (Symbols()) {
    Symbols()->RegisterGlobalType(Identity, ErrType);
  }

  auto Decl = std::make_unique<ErrorDeclExprAST>(Loc, Identity, std::move(Variants), IsBareForm);
  Decl->NameLoc = ErrNameLoc;
  return Decl;
}

// ParseErrorSet - called when CurTok == TOK_ERROR, after a function's return
// type (F-15b, #406). Parses `error { Path, Path, ... }`, a path being `E`,
// `E::V`, `m::E` or `m::E::V`. What a path names is the Resolver's question
// (Resolver::resolveErrorSet()).
static bool ParseErrorSet(std::optional<WrittenErrorSet> &Out) {
  WrittenErrorSet Set;
  Set.Loc = Lex().CurLoc;
  getNextToken(); // eat 'error'
  if (Parser().CurTok != '{') {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter,
               "I expected a `{` after `error`, to list the errors this function can return.\n"
               "  Hint: Write the set as in `: !int error { ConfigError, NetError::Timeout } { ... }`.",
               SLM::ErrorCategory::DECLARATION);
    return false;
  }
  getNextToken(); // eat '{'
  while (Parser().CurTok != '}') {
    WrittenErrorSet::Entry Entry;
    Entry.Loc = Lex().CurLoc;
    do {
      if (!Entry.Path.empty())
        getNextToken(); // eat '::'
      if (Parser().CurTok != TOK_IDENTIFIER || Entry.Path.size() == 3) {
        LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
                   "I expected the name of an error type or of one of its variants in this error set.\n"
                   "  Hint: Write names as in `error { ConfigError, NetError::Timeout }`.",
                   SLM::ErrorCategory::DECLARATION);
        return false;
      }
      Entry.Path.push_back(Lex().IdentifierStr);
      getNextToken();
    } while (Parser().CurTok == TOK_SCOPE);
    Entry.ModuleKey = ModuleKeyFor(Entry.Path.front());
    Entry.Loc.EndLine = Lex().PrevTokEndLine;
    Entry.Loc.EndCol = Lex().PrevTokEndCol;
    Set.Entries.push_back(std::move(Entry));
    if (Parser().CurTok == ',') {
      getNextToken();
    } else if (Parser().CurTok != '}') {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingComma,
                 "I expected a `,` or a `}` after this name in the error set.",
                 SLM::ErrorCategory::DECLARATION);
      return false;
    }
  }
  getNextToken(); // eat '}'
  Set.Loc.EndLine = Lex().PrevTokEndLine;
  Set.Loc.EndCol = Lex().PrevTokEndCol;
  Out = std::move(Set);
  return true;
}

// ParseExternDecl - called when CurTok == TOK_EXTERN.
// Parses: extern fn Name(paramName: paramType, ...): ReturnType;
std::unique_ptr<ExprAST> ParseExternDecl() {
  SourceLocation ExternLoc = Lex().CurLoc;
  getNextToken(); // eat 'extern'

  // Optional: 'from "libname"' annotation — specifies which library to link.
  // Syntax: extern from "ssl" fn SSL_new(ctx: ptr): ptr;
  // The library name is passed to the linker as -lssl.
  std::string LibName;
  if (Parser().CurTok == TOK_IDENTIFIER && Lex().IdentifierStr == "from") {
    getNextToken(); // eat 'from'
    if (Parser().CurTok != TOK_STRING_LITERAL) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
                 "I expected a library name string after `from`, as in "
                 "`extern from \"ssl\" fn SSL_new(ctx: ptr): ptr;`.", SLM::ErrorCategory::DECLARATION);
      // Panic-mode recovery: skip to ';' or EOF so the next statement parses.
      while (Parser().CurTok != ';' && Parser().CurTok != TOK_EOF) getNextToken();
      return nullptr;
    }
    LibName = Lex().StringVal;
    getNextToken(); // eat the library name string
  }

  // Expect 'fn'
  if (Parser().CurTok != TOK_FN) {
    LogErrorAt(ExternLoc, ErrCode::ExpectedKeyword,
               "I expected `fn` after `extern`, as in `extern fn malloc(size: int): ptr;`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat 'fn'

  // Expect function name
  if (Parser().CurTok != TOK_IDENTIFIER) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a function name after `extern fn`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  std::string Name = Lex().IdentifierStr;
  SourceLocation NameLoc = Lex().CurLoc;
  getNextToken(); // eat name

  // Expect '('
  if (Parser().CurTok != '(') {
    LogErrorAt(NameLoc, ErrCode::MissingOpeningDelimiter,
               "I expected a `(` after the extern function name `" + Name + "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '('

  // Parse parameter list: each param is: Identifier TOK_COLON ParseType()
  // Optionally terminated by '...' (variadic marker) as the final item.
  std::vector<std::pair<std::string, TypeReprPtr>> Params;
  std::vector<SourceLocation> ParamTypeLocs;
  bool IsVarArg = false;

  while (Parser().CurTok != ')' && Parser().CurTok != TOK_EOF) {
    // Check for '...' variadic marker — must be last in the list
    if (Parser().CurTok == TOK_ELLIPSIS) {
      IsVarArg = true;
      getNextToken(); // eat '...'
      break;          // nothing after '...' except ')'
    }

    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
                 "I expected a parameter name in the extern function `" + Name + "`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    std::string ParamName = Lex().IdentifierStr;
    getNextToken(); // eat param name

    if (Parser().CurTok != TOK_COLON) {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingColon,
                 "I expected a `:` after the parameter name `" + ParamName +
                     "` in the extern function `" + Name + "`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat ':'

    SourceLocation ParamTypeLoc = Lex().CurLoc;
    TypeReprPtr ParamType = ParseType();
    if (!ParamType)
      return nullptr;

    // See isDisallowedVoidType()'s doc comment above ParseType(). Note this
    // does NOT reject 'void*' (TurfPointerType wrapping VoidType) -- that's
    // the legitimate opaque-pointer idiom extern fns use constantly, e.g.
    // lib/std/mem.tr's `extern fn free(ptr: void*): void;`.
    if (isDisallowedVoidType(ParamType.get())) {
      LogErrorAt(ParamTypeLoc, ErrCode::VoidTypeNotAllowed,
                 "I cannot give a parameter the type `void`."
                 "\n  Hint: Use `void` only as a function's return "
                 "type. Give the parameter `" +
                     ParamName + "` a real type instead, or use `void*` for an "
                     "opaque pointer.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }

    ParamTypeLoc.EndLine = Lex().PrevTokEndLine;
    ParamTypeLoc.EndCol = Lex().PrevTokEndCol;
    ParamTypeLocs.push_back(ParamTypeLoc);
    Params.emplace_back(ParamName, std::move(ParamType));

    if (Parser().CurTok == ',') {
      getNextToken(); // eat ','
      // Allow '...' immediately after comma: printf(fmt: string, ...)
      if (Parser().CurTok == TOK_ELLIPSIS) {
        IsVarArg = true;
        getNextToken(); // eat '...'
        break;
      }
    } else if (Parser().CurTok != ')') {
      break;
    }
  }

  if (Parser().CurTok != ')') {
    LogErrorAt(ExternLoc, ErrCode::UnclosedDelimiter,
               "I expected a `)` to close the parameter list of the extern function `" +
                   Name + "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat ')'

  // Expect ':'
  if (ReportArrowReturnType())
    return nullptr;
  if (Parser().CurTok != TOK_COLON) {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingColon,
               "I expected a `:` followed by a return type after the parameter list of "
               "the extern function `" + Name + "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat ':'

  SourceLocation RetTypeLoc = Lex().CurLoc;
  TypeReprPtr RetType = ParseType();
  RetTypeLoc.EndLine = Lex().PrevTokEndLine;
  RetTypeLoc.EndCol = Lex().PrevTokEndCol;
  if (!RetType) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedType,
               "I expected a return type after `:` in the extern function `" + Name +
                   "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // extern functions must NOT have a body
  if (Parser().CurTok == '{') {
    // At the body, which is what is not allowed.
    LogErrorAt(Lex().CurLoc, ErrCode::ExternFunctionBody,
               "I cannot accept a body on an `extern` function declaration.\n  Hint: End the declaration of `" + Name + "` with `;` and no body: `extern fn " + Name + "(...): " + RetType->spelling() + ";`. To write the body in Turf, remove `extern`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // Expect ';'
  if (Parser().CurTok != ';') {
    LogErrorAt(MissingSemicolonLoc(), ErrCode::MissingSemicolon,
               "I expected a `;` after the extern function declaration `" + Name + "`.", SLM::ErrorCategory::DECLARATION,
               MissingSemicolonHints());
    return nullptr;
  }
  getNextToken(); // eat ';'

  auto Decl = std::make_unique<ExternFuncDeclExprAST>(ExternLoc, Name, NameLoc,
                                                      std::move(Params),
                                                      std::move(RetType),
                                                      IsVarArg,
                                                      std::move(LibName));
  Decl->ParamTypeLocs = std::move(ParamTypeLocs);
  Decl->RetTypeLoc = RetTypeLoc;
  return Decl;
}

// ParseExportDecl - called when CurTok == TOK_EXPORT.
// Parses: export immut <name>: <type> = <literal>;
//
// Grammar-wise this accepts `export` anywhere ParsePrimaryBase() is reached
// (the same shared dispatch point `fn`/`struct`/`import`/etc. all go
// through) -- it does NOT check whether it's actually at true top level.
// That's deliberate: enforcing "top level only" here would mean duplicating
// whatever notion of "am I inside a function" the parser has at every call
// site, when the Resolver already tracks that precisely (FunctionNestingDepth_)
// and can raise a far more specific error (ExportOutsideTopLevelError)
// pointing at the actual problem, matching how other semantic-only
// constraints in this language are enforced post-parse rather than baked
// into the grammar.
//
// `export mut` (a genuinely mutable, shared global) is deliberately
// rejected right here at parse time rather than deferred -- true mutable
// global state (initialization ordering, real LLVM global-variable
// codegen) is a meaningfully bigger feature than a named constant and is
// not implemented at all yet; the rule is stated for users in
// docs/reference/functions_and_modules.md's `export` section.
std::unique_ptr<ExprAST> ParseExportDecl() {
  SourceLocation ExportLoc = Lex().CurLoc;
  // SY-5 (TDP-2-025): `export immut` is the old spelling of `pub immut`. It
  // still works, and warns (E176) with a Fix writing `pub`.
  ExportImmutWarning(ExportLoc)
      .withTokenFixIt(ExportLoc, "export", "pub")
      .withFixDescription("replace 'export' with 'pub'")
      .emit();
  getNextToken(); // eat 'export'
  return ParseModuleConstant(ExportLoc, /*IsPublic=*/true, "export");
}

// A module constant, `[pub] immut NAME: T = literal;` (SY-5): CurTok is the
// `immut`/`mut` after `pub`/`export`, or the `immut` that starts a private
// one. `Spelling` is the word before it, for the messages ("" for none).
std::unique_ptr<ExprAST> ParseModuleConstant(SourceLocation ExportLoc, bool IsPublic,
                                             const std::string &Spelling) {

  // Both error paths below fire BEFORE any '{' could possibly be open (right
  // after the 'export' keyword), so the CALLER's SkipToNextTopLevelBoundary()
  // (main.cpp) -- which only makes ONE token of forward progress when
  // g_braceDepth is already 0 -- doesn't skip far enough past a whole broken
  // declaration like `export mut X: int = 5;` on its own. Left entirely to
  // that, recovery lands mid-statement (e.g. on the `X` identifier), which
  // the top-level dispatch then misreads as a bare expression statement,
  // producing a confusing SECOND "Statements are not allowed outside of a
  // function" error stacked on top of the real one.
  //
  // Skip up TO (but deliberately not PAST) the next statement boundary
  // ourselves -- stopping one token short of what the caller's own
  // always-advances-at-least-once SkipToNextTopLevelBoundary() will do right
  // after we return nullptr. Consuming the boundary token here too would
  // double-skip (the caller's forced extra step would then land one token
  // PAST the real boundary, e.g. eating the next `fn` and desyncing the
  // parse of the statement that follows).
  auto SkipRestOfBrokenStatement = [&]() {
    while (Parser().CurTok != ';' && Parser().CurTok != TOK_EOF && Parser().CurTok != TOK_FN &&
          Parser().CurTok != TOK_STRUCT && Parser().CurTok != TOK_ENUM && Parser().CurTok != TOK_MACHINE &&
          Parser().CurTok != TOK_AT &&
          Parser().CurTok != TOK_EXTERN && Parser().CurTok != TOK_EXPORT && Parser().CurTok != TOK_IMPORT &&
          Parser().CurTok != TOK_ERROR)
      getNextToken();
  };

  const std::string Word = Spelling.empty() ? "" : Spelling + " ";
  if (Parser().CurTok == TOK_MUTABLE) {
    LogErrorAt(ExportLoc, ErrCode::ExportMutNotSupported,
               "I do not support `" + Word + "mut` yet, because a module-level "
               "variable is a constant declared with `immut`."
               "\n  Hint: Write `" + (IsPublic ? std::string("pub ") : std::string()) +
                   "immut LIMIT: int = 3;` for a constant, or keep the variable in "
                   "a function or a struct if it has to change.",
               SLM::ErrorCategory::DECLARATION);
    SkipRestOfBrokenStatement();
    return nullptr;
  }

  if (Parser().CurTok != TOK_IMMUTABLE) {
    LogErrorAt(ExportLoc, ErrCode::ExpectedKeyword,
               "I expected `immut` or `immutable` after `" + Spelling + "`."
               "\n  Hint: Write `" + Spelling + "` before `immut` to declare a module "
               "constant, as in `pub immut PI: double = 3.14159;`.",
               SLM::ErrorCategory::DECLARATION);
    SkipRestOfBrokenStatement();
    return nullptr;
  }

  auto Decl = ParseLetStatement(/*IsImmutable=*/true);
  if (!Decl)
    return nullptr;

  auto *VarDecl = dynamic_cast<VarDeclExprAST *>(Decl.get());
  if (!VarDecl) {
    // ParseLetStatement() can also return an ArrayDeclExprAST for an array
    // type with no initializer (`export immut arr: int[5];`) -- exported
    // constants must have a real initializer value to export in the first
    // place, so that shape is rejected here rather than silently accepted
    // and then failing some other way downstream.
    const auto *ArrDecl = dynamic_cast<const ArrayDeclExprAST *>(Decl.get());
    LogErrorAt(ArrDecl ? ArrDecl->getLoc() : ExportLoc, ErrCode::ExportNonConstantInitializer,
               "I need an initializer for this module constant."
               "\n  Hint: Give it one, as in `pub immut MAX_RETRIES: int = 3;`.",
               SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  VarDecl->setExported(true);
  VarDecl->setPublicConstant(IsPublic);
  return Decl;
}

// ParseFuncDef - called when CurTok == TOK_FN.
// Parses: fn <rettype> <name>(<type> <param>, ...) { body }
// HasCallerLocation (STD-002): true when the '@caller_location' decorator
// (ParserCore.cpp's TOK_AT case) immediately preceded this 'fn' -- threaded
// through as a plain parameter rather than a global/thread-local flag so
// this function stays reentrant-safe the same way every other parameter
// here already is (matters for Sandbox.cpp's incremental reparse passes).
// SL-7: the fix for a function with no return type (E106, "Expected ':'
// followed by return type"), raised with the token after the ')' current.
// The parser has not read the body, so it cannot know the type: each likely
// one -- `void`, the basic types, the parameters' own types -- is an
// alternative, inserted right after the ')', and the re-check keeps the one
// the body compiles with (DiagnosticHints::FixAlternatives). Two that compile
// (`return 0;` fits `int` and `double`) give no fix. Only when a body follows.
static SLM::DiagnosticHints MissingReturnTypeHints(const std::vector<WrittenParam> &Params) {
  SLM::DiagnosticHints Hints;
  if (Parser().CurTok != '{' || Lex().PrevTokEndLine < 1 || Lex().PrevTokEndCol < 2)
    return Hints;
  const std::string *Line = FixItSourceLine(
      SourceLocation{Lex().PrevTokEndLine, Lex().PrevTokEndCol, Lex().CurLoc.Filename});
  if (!Line || Lex().PrevTokEndCol > static_cast<int>(Line->size()) + 1 ||
      (*Line)[Lex().PrevTokEndCol - 2] != ')')
    return Hints;
  std::vector<std::string> Types = {"void", "int", "double", "bool", "string"};
  for (const auto &P : Params)
    if (P.Type && P.Name != "self" &&
        std::find(Types.begin(), Types.end(), P.Type->spelling()) == Types.end())
      Types.push_back(P.Type->spelling());
  if (Types.size() > static_cast<size_t>(CompilerFixes::MaxArityAlternatives))
    Types.resize(CompilerFixes::MaxArityAlternatives);
  for (const auto &T : Types)
    Hints.FixAlternatives.push_back(
        {{{Lex().PrevTokEndLine, Lex().PrevTokEndCol, Lex().PrevTokEndCol, ": " + T}},
         "Every function declares what it returns, after its parameters; of "
         "the types tried, '" + T + "' is the one its body compiles with.",
         "declare the return type ': " + T + "'"});
  return Hints;
}

std::unique_ptr<ExprAST> ParseFuncDef(bool HasCallerLocation, SourceLocation StaticLoc,
                                      bool AsLambda, SourceLocation ForeignKeywordLoc) {
  const bool ForeignKeyword = ForeignKeywordLoc.Line > 0;
  SourceLocation FnLoc = ForeignKeyword ? ForeignKeywordLoc : Lex().CurLoc;
  const bool StaticInFront = StaticLoc.Line > 0;
  if (!ForeignKeyword)
    getNextToken(); // consume TOK_FN
  // Taken before the body is parsed, so a lambda inside this one comes after
  // it (Parser.h).
  const size_t LambdaSlot = AsLambda ? ReserveHoistedLambda() : 0;

  std::vector<std::string> TypeParams;
  std::vector<SourceLocation> TypeParamLocs;
  // `N: size` declares a size parameter: an array length, not a type.
  std::vector<std::string> SizeParams;
  SourceLocation SizeParamLoc;
  if (Parser().CurTok == '<') {
    getNextToken(); // eat '<'
    while (Parser().CurTok == TOK_IDENTIFIER) {
      TypeParams.push_back(Lex().IdentifierStr);
      SourceLocation ParamLoc = Lex().CurLoc;
      TypeParamLocs.push_back(ParamLoc);
      getNextToken();
      if (Parser().CurTok == TOK_COLON) {
        getNextToken(); // eat ':'
        if (Parser().CurTok != TOK_IDENTIFIER || Lex().IdentifierStr != "size") {
          LogErrorAt(Lex().CurLoc, ErrCode::SizeParameter,
                     "I expected `size` after `" + TypeParams.back() +
                         ":`, because the only generic parameter written with "
                         "`:` is a size parameter."
                         "\n  Hint: Write `fn<T, " + TypeParams.back() +
                         ": size>` for an array length, or just `" +
                         TypeParams.back() + "` for a type.",
                     SLM::ErrorCategory::DECLARATION);
          return nullptr;
        }
        getNextToken(); // eat 'size'
        if (SizeParams.empty())
          SizeParamLoc = ParamLoc;
        SizeParams.push_back(TypeParams.back());
      }
      if (Parser().CurTok == ',') {
        getNextToken();
      } else {
        break;
      }
    }
    if (Parser().CurTok != '>') {
      LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `>` after the generic type parameters.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat '>'
  }

  // A lambda has the enclosing function's type parameters (Parser.h,
  // TypeParamsInScope); it cannot write its own (`fn<T>(` is rejected below).
  if (AsLambda) {
    TypeParams = Parser().TypeParamsInScope;
    TypeParamLocs.clear();
  }

  // Push scope to allow ParseType to resolve generic parameters. A size
  // parameter is not a type: ParseType() reads it only inside `[ ]`.
  SymbolScopeGuard Guard(!TypeParams.empty());
  if (Symbols() && !TypeParams.empty()) {
    for (const auto &TP : TypeParams) {
      if (std::find(SizeParams.begin(), SizeParams.end(), TP) != SizeParams.end())
        continue;
      Symbols()->RegisterType(TP, TypeTable::param(TP));
    }
  }
  struct SizeParamScope {
    std::vector<std::string> Saved;
    explicit SizeParamScope(const std::vector<std::string> &Mine)
        : Saved(Parser().SizeParamsInScope) {
      Parser().SizeParamsInScope = Mine;
    }
    ~SizeParamScope() { Parser().SizeParamsInScope = Saved; }
  } SizeScope(SizeParams);
  struct TypeParamScope {
    std::vector<std::string> Saved;
    explicit TypeParamScope(const std::vector<std::string> &Mine)
        : Saved(Parser().TypeParamsInScope) {
      Parser().TypeParamsInScope = Mine;
    }
    ~TypeParamScope() { Parser().TypeParamsInScope = Saved; }
  } TypeScope(TypeParams);

  // `fn<T>(` is neither a lambda (they are never generic, FUTURE.md F-1)
  // nor a declaration.
  if (!AsLambda && !TypeParams.empty() && Parser().CurTok == '(') {
    LogErrorAt(FnLoc, ErrCode::ExpectedName,
               "I cannot give a lambda type parameters, so `fn<" + TypeParams[0] +
                   ">(...)` needs a name."
                   "\n  Hint: Declare a named generic function, as in `fn<" +
                   TypeParams[0] + "> name(...): T { ... }`, and use `name` as the value.",
               SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // Expect TOK_IDENTIFIER → save as FuncName. A lambda has no name of its
  // own; it gets one no program can write (LambdaName()).
  std::string FuncName;
  SourceLocation NameLoc = FnLoc;
  if (AsLambda) {
    FuncName = LambdaName(FnLoc);
  } else {
    if (RejectReservedWordAsName())
      return nullptr;
    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(FnLoc, ErrCode::ExpectedName, "I expected a function name after `fn`.\n  Hint: Name the function, as in `fn name(...): T { ... }`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    FuncName = Lex().IdentifierStr;
    NameLoc = Lex().CurLoc;
    getNextToken();
  }
  std::string StructName = "";
  SourceLocation StructNameLoc;
  bool IsStaticMethodDecl = false;

  if (Parser().CurTok == '.') {
    StructName = FuncName;
    StructNameLoc = NameLoc;
    if (!SizeParams.empty()) {
      LogErrorAt(SizeParamLoc, ErrCode::SizeParameter,
                 "I cannot accept the size parameter `" + SizeParams[0] +
                     ": size` on a method, because only a free function can declare one."
                     "\n  Hint: Write a free function instead, as in "
                     "`fn<T, " + SizeParams[0] + ": size> f(a: T[" +
                     SizeParams[0] + "])`.",
                 SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat '.'
    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName, "I expected a method name after `.`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    // Repoint NameLoc at the METHOD name specifically -- the more useful
    // hover/rename target than the struct name captured above. See #230.
    NameLoc = Lex().CurLoc;
    FuncName = StructName + "." + Lex().IdentifierStr;
    getNextToken();
  } else if (Parser().CurTok == TOK_SCOPE) {
    // `fn StructName::method(...)` used to declare a static method (no
    // implicit `self`). That form is gone -- ALL method declarations use
    // '.' now, static or not, distinguished by a trailing 'static' keyword
    // instead: `fn StructName.method(...) static: RetType { ... }`. '::' is
    // reserved for call/reference syntax only (StructName::method(...),
    // StructName::new(...), StructName::default()), never a declaration.
    LogErrorAt(Lex().CurLoc, ErrCode::RemovedSyntax,
               "`fn " + FuncName + "::method(...)` is not valid syntax "
               "for declaring a static method."
               "\n  Hint: Declare it as `static fn " + FuncName +
               ".method(...): ReturnType { ... }`, because `.` is "
               "used for every method declaration and `static` marks a method "
               "without `self`. Use `::` only to call it, as in "
               "`StructName::method(...)`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // From here on every failure has reported its own error, so the name stays
  // noted (forgotten again only at the successful return below) and a call
  // to it is not reported as an unknown function as well.
  NoteFunctionParseStarted(FuncName);
  // How the messages below name this function, and how their examples start:
  // `f` and `f(a: int)` for a declaration, "the lambda" and `fn(a: int)` for
  // a lambda, whose generated name is not one to show.
  const std::string Named = AsLambda ? "the lambda" : "`" + FuncName + "`";
  const std::string Head = AsLambda ? "fn" : FuncName;
  const std::string FnHead = AsLambda ? "fn" : "fn " + FuncName;

  // Expect '('
  if (Parser().CurTok != '(' && Parser().CurTok == '<' && !AsLambda) {
    // `fn twice<T>(...)`: type parameters written after the name, the way
    // Rust, C# and TypeScript write them. Turf writes them after `fn`.
    SyntaxError(Lex().CurLoc, ErrCode::ExpectedKeyword,
                "I expected a `(` after the function name `" + FuncName +
                    "`. Type parameters come right after `fn`, before the name.",
                "Write `fn<T> " + FuncName + "(x: T): T { ... }`.")
        .raise();
    return nullptr;
  }
  if (Parser().CurTok != '(') {
    LogErrorAt(FnLoc, ErrCode::MissingOpeningDelimiter, "I expected a `(` after the function name `" + FuncName + "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '('

  std::vector<WrittenParam> Params;

  // Parse parameter list: each param is: Identifier TOK_COLON ParseType()
  // Params separated by ','
  while (Parser().CurTok != ')' && Parser().CurTok != TOK_EOF) {
    if (Parser().CurTok == TOK_PUB) {
      MisplacedVisibilityError(Lex().CurLoc, MisplacedVisibilityError::Where::OnParameter).raise();
      return nullptr;
    }
    if (ReportTypeBeforeName("parameter", false))
      return nullptr;
    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
                 "I expected a parameter name in the parameter list of " +
                     Named + ".\n  Hint: Give each parameter of " + Named + " a name and a type: `" + Head + "(a: int, b: int)`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    std::string ParamName = Lex().IdentifierStr;
    SourceLocation ParamNameLoc = Lex().CurLoc;
    getNextToken(); // consume parameter name

    // LG-5: a lambda's parameter may leave its type out. It is `guess` until
    // the TypeChecker reads it from the function type the lambda goes into
    // (TypeChecker::inferLambdaSignature()).
    if (AsLambda && (Parser().CurTok == ',' || Parser().CurTok == ')')) {
      Params.push_back({std::make_shared<BuiltinTypeRepr>(BuiltinTypeRepr::Which::Guess, ParamNameLoc),
                        ParamName, ParamNameLoc, SourceLocation{0, 0, ""}});
      if (Parser().CurTok == ',')
        getNextToken();
      continue;
    }

    if (Parser().CurTok != TOK_COLON) {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingColon,
                 "I expected a `:` after the parameter name `" + ParamName + "` in " +
                     Named + ".\n  Hint: Give each parameter of " + Named + " a name and a type: `" + Head + "(a: int, b: int)`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // consume ':'

    SourceLocation ParamTypeLoc = Lex().CurLoc;
    TypeReprPtr ParamType = ParseType();
    if (!ParamType) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedType,
                 "I expected a parameter type after `:` in the parameter list of " +
                     Named + ".\n  Hint: Give each parameter of " + Named + " a name and a type: `" + Head + "(a: int, b: int)`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    ParamTypeLoc.EndLine = Lex().PrevTokEndLine; // DX-5: the whole type
    ParamTypeLoc.EndCol = Lex().PrevTokEndCol;

    // See isDisallowedVoidType()'s doc comment above ParseType(): a
    // void-typed parameter was observed to hang the compiler indefinitely
    // rather than fail cleanly.
    if (isDisallowedVoidType(ParamType.get())) {
      LogErrorAt(ParamTypeLoc, ErrCode::VoidTypeNotAllowed,
                 "I cannot give a parameter the type `void`."
                 "\n  Hint: Use `void` only as a function's return "
                 "type. Give the parameter `" +
                     ParamName + "` a real type instead.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }

    Params.push_back({ParamType, ParamName, ParamNameLoc, ParamTypeLoc});

    if (Parser().CurTok == ',')
      getNextToken();
    else if (Parser().CurTok != ')')
      break;
  }

  // Expect ')'
  if (Parser().CurTok != ')') {
    LogErrorAt(
        FnLoc, ErrCode::UnclosedDelimiter,
        "I expected a `)` to close the parameter list of " + Named + ".", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat ')'

  // Optional 'static' keyword: `fn StructName.method(...) static: RetType`.
  // Self-injection is decided HERE, after the parameter list is already
  // parsed (rather than before it, as this used to work when '::' picked
  // static-ness up front) -- 'static' is only known once we've read past
  // ')', so the self parameter (when applicable) is prepended to the
  // already-parsed Params vector instead of being pushed first.
  // Semantic legality (static only on a struct-bound method; 'new' can
  // never be static; 'default' can never be declared at all) is checked by
  // the Resolver (visitFuncDef), not here -- see ExportMutNotSupportedError
  // for the precedent this project already follows: a syntactically valid
  // but semantically-restricted combination is rejected downstream, with a
  // real diagnostic class, rather than in the parser.
  // SY-4 (TDP-2-024): `static` goes in front, `static fn T.m()`. The old
  // place, after the parameter list, still works and warns (E175) with a
  // Fix that moves the word; written in both places it is an error.
  if (Parser().CurTok == TOK_STATIC) {
    const SourceLocation OldLoc = Lex().CurLoc;
    if (StaticInFront) {
      LogErrorAt(OldLoc, ErrCode::UnexpectedToken,
                 "I found `static` written twice for `" + FuncName +
                     "`, once before `fn` and once after the parameters."
                     "\n  Hint: Keep the one before `fn` and remove this one.",
                 SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat 'static'
    IsStaticMethodDecl = true;
    StaticAfterParametersWarning W(OldLoc, FuncName);
    // Delete ` static` (the blank before it with it) and write `static `
    // before `fn`: one edit each, checked against the source text.
    if (const std::string *Line = FixItSourceLine(OldLoc);
        OldLoc.Col >= 2 && LineReadsAt(Line, OldLoc.Col, "static") &&
        (*Line)[OldLoc.Col - 2] == ' ')
      W.withFixIt(OldLoc.Line, OldLoc.Col - 1, OldLoc.Col + 6, "");
    W.withTokenFixIt(FnLoc, "fn", "static fn")
        .withFixDescription("move 'static' before 'fn'")
        .emit();
  }
  if (StaticInFront)
    IsStaticMethodDecl = true;

  if (!StructName.empty() && !IsStaticMethodDecl) {
    // Build 'self' as a pointer to a lazy NamedType(StructName) placeholder
    // rather than eagerly resolving StructName via Symbols() here.
    //
    // This intentionally mirrors how every OTHER struct-type reference in
    // this parser works (see ParseType()'s `Base = TypeTable::named(BaseName);`
    // fallback for any non-primitive name) instead of special-casing this
    // one spot to require the struct to already be registered.
    //
    // Why this matters: Symbols() is populated by ParseStructDecl()
    // as it is encountered during this single top-to-bottom parse -- there is
    // no separate pre-pass that hoists struct names ahead of the parser the
    // way the Resolver later hoists them ahead of name resolution. An eager
    // lookup here previously meant `fn User.grow(): void { ... }` failed to
    // even PARSE ("Unknown struct type 'User' in method declaration") if it
    // appeared textually before `struct User { ... }` in the same file --
    // contradicting the language's forward-declaration story (plain function
    // calls, and struct fields referencing later-declared structs, both work
    // fine) for no reason other than this one spot being stricter than it
    // needs to be.
    //
    // This is safe: TypeChecker::visitFieldAccess/visitMethodCall and
    // Codegen's FieldAccessExprAST/MethodCallExprAST already unwrap a
    // TurfPointerType's pointee and, if it's a NamedType, resolve it via
    // Symbols()->LookupType() at every `self.field` / `self.method()`
    // use site inside the method body -- that resolve-on-use path is exactly
    // what runs for every other NamedType field/parameter already, so 'self'
    // is not gaining or losing any capability here, just becoming consistent.
    //
    // Note this does mean a genuinely misspelled struct name in a method
    // declaration (`fn Usre.grow()`) is no longer caught here either -- but
    // that validation was never systematic to begin with (an ordinary
    // function parameter of an unknown struct type, e.g. `fn f(x: NoSuch)`,
    // already silently compiles with zero diagnostics today). Catching
    // unknown NamedType names belongs in the Resolver, which already has the
    // registered-struct-name machinery (isKnownStruct()) for exactly this,
    // currently applied only to struct fields.
    auto SelfPointee = std::make_shared<NamedTypeRepr>("", StructName, std::vector<TypeReprPtr>{},
                                                       StructNameLoc, StructNameLoc);
    Params.insert(Params.begin(),
                  {std::make_shared<PointerTypeRepr>(PointerTypeRepr::Which::Raw, SelfPointee,
                                                     StructNameLoc),
                   "self"});
    // An unknown receiver type is reported where `Usre` in `fn Usre.grow()` is.
    Params.front().TypeLoc = StructNameLoc;
  }

  // Expect TOK_COLON
  if (ReportArrowReturnType())
    return nullptr;
  // LG-5: `fn(x) { ... }`, a lambda whose return type is left out.
  // `fn(x) => x + 1` leaves it out too; its arrow is reported below.
  const bool OmitsReturnType =
      AsLambda && (Parser().CurTok == '{' ||
                   Parser().CurTok == TOK_FAT_ARROW);
  if (!OmitsReturnType && Parser().CurTok != TOK_COLON) {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingColon, "I expected a `:` followed by a return type after the parameter list.\n  Hint: Write the return type after a `:`, as in `" + FnHead + "(...): int {`, or write `: void` if it returns nothing.", SLM::ErrorCategory::DECLARATION,
               MissingReturnTypeHints(Params));
    return nullptr;
  }
  if (!OmitsReturnType)
    getNextToken(); // eat ':'

  // Call ParseType() → save as ReturnType
  const SourceLocation RetTypeStart = Lex().CurLoc;
  TypeReprPtr RetType =
      OmitsReturnType
          ? std::make_shared<BuiltinTypeRepr>(BuiltinTypeRepr::Which::Guess, FnLoc)
          : ParseType();
  if (!RetType) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedType, "I expected a return type.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  // DX-5: the declared return type, for the span a wrong `return` points back at.
  const SourceLocation RetTypeLoc =
      OmitsReturnType ? SourceLocation{0, 0, ""}
                      : SourceLocation{RetTypeStart.Line, RetTypeStart.Col, RetTypeStart.Filename,
                                       Lex().PrevTokEndLine, Lex().PrevTokEndCol};

  std::optional<WrittenErrorSet> ErrorSet;
  if (Parser().CurTok == TOK_ERROR && !ParseErrorSet(ErrorSet))
    return nullptr;
  if (ErrorSet && AsLambda) {
    LogErrorAt(ErrorSet->Loc, ErrCode::InvalidErrorSet,
               "I cannot give a lambda an error set, because the set belongs to a named function, and "
               "the lambda is a value of type `" + FnHead + "(...): " + RetType->spelling() + "`.\n"
               "  Hint: Delete the set, or declare a named function with it and use its name here.",
               SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // `fn f(): int;` used to build a FuncDefExprAST with a null Body as a
  // "forward declaration". Turf has none (the program is one pass over all
  // declarations, and a C function is declared with `extern fn`), and nothing
  // downstream accepts a null Body: CodegenFunc dereferenced it, so a stray `;`
  // after a signature -- found by the REL-004 fuzzer, e.g. `operator [](b: Box,
  // i: int): int ;` -- crashed the compiler instead of being diagnosed.
  if (Parser().CurTok == ';') {
    // At the `;` that stands where the body belongs.
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter,
               (AsLambda ? std::string("The lambda") : Named) + " has no body, and a function needs a `{ ... }` body.\n  Hint: Replace the `;` with a body, as in `" + FnHead + "(...): " + RetType->spelling() + " { ... }`, or declare it with `extern fn` to call a C function.",
               SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // Expect '{' to open function body
  if (Parser().CurTok != '{') {
    // `fn(x: int): int => x + 1`: an arrow body, from another language.
    const bool ArrowBody = Parser().CurTok == TOK_FAT_ARROW;
    LogErrorAt(ArrowBody ? Lex().CurLoc : FnLoc, ErrCode::MissingOpeningDelimiter,
               "I expected a `{` to begin the body of " + Named + "." +
                   (ArrowBody ? "\n  Hint: A Turf function has a block body, not `=>`: write " +
                                    std::string(TurfLambdaExample) + "."
                              : std::string()),
               SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  FuncBodyTryScope TryScope;
  auto Body = ParseBlock();
  if (!Body)
    return nullptr;

  auto Def = std::make_unique<FuncDefExprAST>(FnLoc, FuncName, NameLoc, RetType, Params,
                                              std::move(Body), TypeParams,
                                              IsStaticMethodDecl, HasCallerLocation);
  Def->BodyEnd = Lex().CurLoc;
  Def->RetTypeLoc = RetTypeLoc;
  Def->ErrorSet = std::move(ErrorSet);
  Def->TypeParamLocs = std::move(TypeParamLocs);
  Def->UsesTry = TryScope.used();
  Def->SizeParams = SizeParams;
  NoteFunctionParsed(FuncName);
  if (AsLambda) {
    Def->IsLambda = true;
    FillHoistedLambda(LambdaSlot, std::move(Def));
    auto Ref = std::make_unique<VariableExprAST>(FnLoc, FuncName);
    for (const auto &TP : TypeParams)
      Ref->TypeArgs.push_back(std::make_shared<ParamTypeRepr>(TP, FnLoc));
    return Ref;
  }
  return Def;
}

// ParseOperatorDecl -- called when CurTok == TOK_OPERATOR.
//
// `operator +(a: string, b: string): string { ... }`. Deliberately does NOT
// share a body with ParseFuncDef(): operators are top-level-only (no '.'/'::'
// method-name handling), take their '<T>' block after the keyword rather
// than before a name (LEC-006, below), and have no 'static'
// keyword -- so reusing ParseFuncDef() directly would mean threading a bunch
// of "but not for operators" conditionals through an already-long function.
// Instead this reuses ParseFuncDef()'s PARAM-LIST/RETURN-TYPE/BODY parsing
// shape verbatim (same three blocks, same error messages) and produces an
// ordinary FuncDefExprAST with a synthesized name (operatorFunctionName()) --
// every downstream pass (hoisting, Resolver, TypeChecker, Codegen mangling)
// therefore needs zero changes to handle the DECLARATION side of an operator
// at all; it's just a function with a funny name. See
// STRING_UFCS_OPERATOR_CHAR_RFC.md §4 and §7 step 3, and LANG-001
// (docs/development/changes/LANG-001.md) for the binary-set extension,
// unary support, and `[]`/`[]=` addition below.
//
// LEC-006: `operator<T> [](l: List<T>, i: int): T` -- an optional `<...>`
// type-parameter list straight after the keyword, exactly where `fn<T>`
// puts it. The declaration is still an ordinary FuncDefExprAST (now with a
// non-empty TypeParams), which is all the monomorphizer needs to treat it
// as a template like any `fn<T>`.
std::unique_ptr<ExprAST> ParseOperatorDecl(bool HasCallerLocation) {
  SourceLocation OpLoc = Lex().CurLoc;
  getNextToken(); // consume 'operator'

  // `operator<` is ambiguous on its face: the less-than operator
  // (`operator <(a: V, b: V): bool`) or the start of a type-parameter list
  // (`operator<T> ...`). One token settles it -- a type-parameter list is
  // `<` IDENT, and a `<` operator is always followed by its '(' parameter
  // list. No lookahead buffer is needed: the `<` is consumed either way, and
  // a '(' after it just means it was the operator.
  std::vector<std::string> TypeParams;
  std::vector<SourceLocation> TypeParamLocs;
  bool LessIsOperator = false;
  if (Parser().CurTok == '<') {
    getNextToken(); // eat '<'
    if (Parser().CurTok == TOK_IDENTIFIER) {
      while (Parser().CurTok == TOK_IDENTIFIER) {
        TypeParams.push_back(Lex().IdentifierStr);
        TypeParamLocs.push_back(Lex().CurLoc);
        getNextToken();
        if (Parser().CurTok == TOK_COLON) {
          LogErrorAt(Lex().CurLoc, ErrCode::SizeParameter,
                     "I cannot accept the size parameter `" +
                         TypeParams.back() + ":` on an operator, because only a free function can declare one.",
                     SLM::ErrorCategory::DECLARATION);
          return nullptr;
        }
        if (Parser().CurTok == ',')
          getNextToken();
        else
          break;
      }
      if (Parser().CurTok != '>') {
        LogErrorAt(Lex().CurLoc, ErrCode::UnclosedDelimiter, "I expected a `>` after the generic type parameters.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
      getNextToken(); // eat '>'
    } else {
      LessIsOperator = true;
    }
  }

  // Same scoped registration ParseFuncDef() does, so ParseType() turns `T`
  // in the operand and return types into a TurfGenericParamType. Lives until
  // the function returns, covering the body too.
  SymbolScopeGuard Guard(!TypeParams.empty());
  if (Symbols() && !TypeParams.empty()) {
    for (const auto &TP : TypeParams)
      Symbols()->RegisterType(TP, TypeTable::param(TP));
  }

  // `operator[]` / `operator[]=` -- no single Lexer token to switch on (`[`
  // is also array-literal/array-access syntax elsewhere), so this is a
  // dedicated branch ahead of the ordinary spelling-token dispatch below.
  // Arity (2 for read, 3 for write) is validated after the parameter list,
  // same as every other operator -- see OperatorIndexGetName()'s doc
  // comment (ResolverSymbolBase.h) for why these two names aren't produced
  // by operatorFunctionName().
  bool IsIndexGet = false, IsIndexSet = false;
  int OpTok = 0;
  std::string FuncName;
  // The operator symbol itself, for a diagnostic about which operator it is.
  SourceLocation OpSymLoc = OpLoc;
  if (Parser().CurTok == '[' || isOverloadableBinaryOp(Parser().CurTok) ||
      isOverloadableUnaryOp(Parser().CurTok))
    OpSymLoc = Lex().CurLoc;
  if (LessIsOperator) {
    OpTok = '<';
    FuncName = operatorFunctionName(OpTok);
  } else if (Parser().CurTok == '[') {
    getNextToken(); // eat '['
    if (Parser().CurTok != ']') {
      LogErrorAt(OpLoc, ErrCode::UnclosedDelimiter, "I expected a `]` to close `operator[`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // eat ']'
    if (Parser().CurTok == TOK_ASSIGN) {
      getNextToken(); // eat '='
      IsIndexSet = true;
      FuncName = OperatorIndexSetName();
    } else {
      IsIndexGet = true;
      FuncName = OperatorIndexGetName();
    }
  } else if (isOverloadableBinaryOp(Parser().CurTok) || isOverloadableUnaryOp(Parser().CurTok)) {
    OpTok = Parser().CurTok;
    FuncName = operatorFunctionName(OpTok);
    getNextToken(); // consume the operator token
  } else {
    // At the token that is not an overloadable operator.
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
               "I expected an operator that can be overloaded after `operator`."
               "\n  Hint: Use one of the binary operators `+ - * / % ** & | ^ << >> == != < > <= >=`, "
               "the unary operators `- ! ~`, or `[]` or `[]=`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  // Expect '('
  if (Parser().CurTok != '(') {
    LogErrorAt(OpLoc, ErrCode::MissingOpeningDelimiter, "I expected a `(` after `operator " + FuncName.substr(8) + "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat '('

  std::vector<WrittenParam> Params;

  // Parse parameter list -- identical shape to ParseFuncDef()'s.
  while (Parser().CurTok != ')' && Parser().CurTok != TOK_EOF) {
    if (ReportTypeBeforeName("parameter", false))
      return nullptr;
    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedName,
                 "I expected a parameter name in the parameter list of `" +
                     FuncName + "`.\n  Hint: Give each parameter of `" + FuncName + "` a name and a type: `" + FuncName + "(a: int, b: int)`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    std::string ParamName = Lex().IdentifierStr;
    SourceLocation ParamNameLoc = Lex().CurLoc;
    getNextToken(); // consume parameter name

    if (Parser().CurTok != TOK_COLON) {
      LogErrorAt(Lex().CurLoc, ErrCode::MissingColon,
                 "I expected a `:` after the parameter name `" + ParamName + "` in `" +
                     FuncName + "`.\n  Hint: Give each parameter of `" + FuncName + "` a name and a type: `" + FuncName + "(a: int, b: int)`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    getNextToken(); // consume ':'

    SourceLocation ParamTypeLoc = Lex().CurLoc;
    TypeReprPtr ParamType = ParseType();
    if (!ParamType) {
      LogErrorAt(Lex().CurLoc, ErrCode::ExpectedType,
                 "I expected a parameter type after `:` in the parameter list of `" +
                     FuncName + "`.\n  Hint: Give each parameter of `" + FuncName + "` a name and a type: `" + FuncName + "(a: int, b: int)`.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    ParamTypeLoc.EndLine = Lex().PrevTokEndLine; // DX-5: the whole type
    ParamTypeLoc.EndCol = Lex().PrevTokEndCol;

    if (isDisallowedVoidType(ParamType.get())) {
      LogErrorAt(ParamTypeLoc, ErrCode::VoidTypeNotAllowed,
                 "I cannot give a parameter the type `void`."
                 "\n  Hint: Give the parameter `" + ParamName + "` a real type.", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }

    Params.push_back({ParamType, ParamName, ParamNameLoc, ParamTypeLoc});

    if (Parser().CurTok == ',')
      getNextToken();
    else if (Parser().CurTok != ')')
      break;
  }

  if (Parser().CurTok != ')') {
    LogErrorAt(
        OpLoc, ErrCode::UnclosedDelimiter,
        "I expected a `)` to close the parameter list of `" + FuncName + "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  getNextToken(); // eat ')'

  // Arity check -- LANG-001 generalizes this from "always exactly 2" to
  // depend on which operator was named:
  //   operator[]   (read)  -- exactly 2 (self, index)
  //   operator[]=  (write) -- exactly 3 (self, index, value)
  //   spelling-based, unary-capable only (! ~)      -- exactly 1
  //   spelling-based, binary-capable only            -- exactly 2
  //   spelling-based, BOTH unary and binary capable (-) -- 1 or 2; arity
  //     alone (not a separate name) is what distinguishes negation from
  //     subtraction, per operatorFunctionName()'s doc comment.
  if (IsIndexGet) {
    if (Params.size() != 2) {
      LogErrorAt(OpSymLoc, ErrCode::InvalidOperatorDeclaration, "`operator[]` must take exactly 2 parameters "
                        "(`self` and `index`), but I found " + std::to_string(Params.size()) + ".\n  Hint: Declare it as `operator[](self: T, index: int): V { ... }`.",
                SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
  } else if (IsIndexSet) {
    if (Params.size() != 3) {
      LogErrorAt(OpSymLoc, ErrCode::InvalidOperatorDeclaration, "`operator[]=` must take exactly 3 parameters "
                        "(`self`, `index` and `value`), but I found " + std::to_string(Params.size()) + ".\n  Hint: Declare it as `operator[]=(self: T, index: int, value: V): void { ... }`.",
                SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
  } else {
    bool CanUnary = isOverloadableUnaryOp(OpTok);
    bool CanBinary = isOverloadableBinaryOp(OpTok);
    std::string OpSpelling = FuncName.substr(8);
    if (Params.size() == 1) {
      if (!CanUnary) {
        LogErrorAt(OpSymLoc, ErrCode::InvalidOperatorDeclaration,
                   "`operator " + OpSpelling +
                       "` has no unary form, so it must take exactly 2 "
                       "parameters (a binary overload).\n  Hint: Take two parameters: `operator " + OpSpelling + "(a: " + Params[0].Type->spelling() + ", b: " + Params[0].Type->spelling() + "): " + Params[0].Type->spelling() + " { ... }`.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
    } else if (Params.size() == 2) {
      if (!CanBinary) {
        LogErrorAt(OpSymLoc, ErrCode::InvalidOperatorDeclaration,
                   "`operator " + OpSpelling +
                       "` has no binary form, so it must take exactly 1 "
                       "parameter (a unary overload).\n  Hint: Remove the second parameter: `operator " + OpSpelling + "(a: " + Params[0].Type->spelling() + "): " + Params[0].Type->spelling() + " { ... }`.", SLM::ErrorCategory::DECLARATION);
        return nullptr;
      }
    } else {
      std::string Arities = CanUnary && CanBinary ? "1 or 2" : (CanUnary ? "1" : "2");
      LogErrorAt(OpSymLoc, ErrCode::InvalidOperatorDeclaration,
                 "`operator " + OpSpelling + "` must take " + Arities +
                     " parameter(s), but I found " + std::to_string(Params.size()) + ".\n  Hint: Give `operator " + OpSpelling + "` " + (CanUnary && CanBinary ? std::string("one parameter (unary) or two (binary)") : CanUnary ? std::string("exactly one parameter") : std::string("exactly two parameters")) + ".", SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
  }

  // Expect ':' then return type -- identical shape to ParseFuncDef()'s.
  if (ReportArrowReturnType())
    return nullptr;
  if (Parser().CurTok != TOK_COLON) {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingColon, "I expected a `:` followed by a return type after the parameter list.\n  Hint: Write the return type after a `:`, as in `fn " + FuncName + "(...): int {`, or write `: void` if it returns nothing.", SLM::ErrorCategory::DECLARATION,
               MissingReturnTypeHints(Params));
    return nullptr;
  }
  getNextToken(); // eat ':'

  TypeReprPtr RetType = ParseType();
  if (!RetType) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedType, "I expected a return type.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  std::optional<WrittenErrorSet> ErrorSet;
  if (Parser().CurTok == TOK_ERROR && !ParseErrorSet(ErrorSet))
    return nullptr;

  // Same null-Body hazard as ParseFunction's `;` case: no consumer accepts it.
  if (Parser().CurTok == ';') {
    LogErrorAt(Lex().CurLoc, ErrCode::MissingOpeningDelimiter,
               "`operator " + FuncName.substr(8) + "` has no body, and an operator needs a `{ ... }` body.\n  Hint: Replace the `;` with a body: `operator " + FuncName.substr(8) + "(...): " + RetType->spelling() + " { ... }`.",
               SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }

  if (Parser().CurTok != '{') {
    LogErrorAt(OpLoc, ErrCode::MissingOpeningDelimiter, "I expected a `{` to begin the body of `operator " +
                          FuncName.substr(8) + "`.", SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  FuncBodyTryScope TryScope;
  auto Body = ParseBlock();
  if (!Body)
    return nullptr;

  auto Def = std::make_unique<FuncDefExprAST>(OpLoc, FuncName, OpLoc, RetType, Params,
                                              std::move(Body), TypeParams,
                                              /*IsStaticMethodDecl=*/false,
                                              HasCallerLocation);
  Def->ErrorSet = std::move(ErrorSet);
  Def->TypeParamLocs = std::move(TypeParamLocs);
  Def->UsesTry = TryScope.used();
  return Def;
}

// ParseAnnotatedDecl - called when CurTok == TOK_AT.
//
// Parses one or more `@name`, `@name(arg, key: arg, ...)` annotations in front
// of a function or `extern fn`, plus the older `@caller_location` decorator
// (STD-002), in any order. An annotation's arguments are words (identifiers or
// keywords), paths (`ParseError::Empty`), whole numbers or string
// literals, nothing richer, so the grammar knows no annotation's meaning: the
// Resolver rejects a name no pass has claimed, and the one pass that consumes a
// name checks that name's arguments (src/frontend/Annotation.h).
//
// Order, as for `@caller_location` before it (LEC-002): annotations first,
// then `pub`, then `fn`/`extern`. `pub @name` is rejected in
// ParseVisibilityPrefixed() with a hint saying so.
std::unique_ptr<ExprAST> ParseAnnotatedDecl() {
  std::vector<Annotation> Annotations;
  bool HasCallerLocation = false;

  while (Parser().CurTok == TOK_AT) {
    SourceLocation AtLoc = Lex().CurLoc;
    getNextToken(); // eat '@'
    if (Parser().CurTok == TOK_CALLER_LOCATION) {
      HasCallerLocation = true;
      getNextToken(); // eat 'caller_location'
      continue;
    }
    if (Parser().CurTok != TOK_IDENTIFIER) {
      LogErrorAt(AtLoc, ErrCode::UnexpectedToken,
                 "I did not expect an `@` here.\n  Hint: Write `@` only to start an annotation "
                 "such as `@ownership(acquires)`, or the `@caller_location` "
                 "decorator, immediately before a function declaration.",
                 SLM::ErrorCategory::SYNTAX_ERROR);
      return nullptr;
    }

    Annotation Ann;
    Ann.Name = Lex().IdentifierStr;
    Ann.Loc = AtLoc;
    getNextToken(); // eat the annotation's name

    if (Parser().CurTok == '(') {
      getNextToken(); // eat '('
      // A "word" in an argument is an identifier OR a keyword, spelled as
      // written: `@diagnostics(error: ...)` must be able to say `error`. The
      // lexer leaves a keyword's spelling in IdentifierStr; checking that it
      // maps back to CurTok keeps a non-word token (a number, '_') out.
      auto IsWord = []() {
        if (Parser().CurTok == TOK_IDENTIFIER)
          return true;
        auto It = Keywords.find(Lex().IdentifierStr);
        return It != Keywords.end() && It->second == Parser().CurTok;
      };
      while (Parser().CurTok != ')') {
        AnnotationArg Arg;
        Arg.Loc = Lex().CurLoc;
        auto BadArgument = [&]() {
          LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
                     "I expected a word or a string in the arguments of `@" + Ann.Name +
                         "`.\n  Hint: Write an argument as a word, a path such as `ParseError::Empty`, a whole number, a string or a `[...]` list of those, never an expression: `@" +
                         Ann.Name + "(word)` or `@" + Ann.Name + "(\"text\")`.",
                     SLM::ErrorCategory::SYNTAX_ERROR);
        };
        // `::Word`s after a word already eaten: a path such as
        // `ParseError::Empty` or `fs::FsError::RemoveFileFailed`
        // (`@test(error, ...)` names an error variant).
        auto ReadPathTail = [&](std::string &Value) {
          while (Parser().CurTok == TOK_SCOPE) {
            getNextToken(); // eat '::'
            if (!IsWord()) {
              LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
                         "I expected a name after `" + Value + "::` in the arguments of `@" +
                             Ann.Name + "`.\n  Hint: Write a path that names one item inside another, as in `ParseError::Empty`.",
                         SLM::ErrorCategory::SYNTAX_ERROR);
              return false;
            }
            Value += "::" + Lex().IdentifierStr;
            getNextToken();
          }
          return true;
        };
        // A value is a word, a path, a whole number or a string; ReadValue
        // fills Arg from whichever it finds and reports if it finds none.
        // One item of a `[...]` list: a word, a path, a whole number or a
        // string, never another list.
        auto ReadItem = [&](AnnotationArg &Item) {
          Item.Loc = Lex().CurLoc;
          if (Parser().CurTok == TOK_STRING_LITERAL) {
            Item.Value = Lex().StringVal;
            Item.IsString = true;
          } else if (Parser().CurTok == TOK_INT_LITERAL) {
            Item.Value = Lex().NumLitSpelling;
            Item.IsNumber = true;
          } else if (IsWord()) {
            Item.Value = Lex().IdentifierStr;
            getNextToken();
            return ReadPathTail(Item.Value);
          } else {
            BadArgument();
            return false;
          }
          getNextToken();
          return true;
        };
        auto ReadValue = [&]() {
          if (Parser().CurTok == '[') {
            getNextToken(); // eat '['
            Arg.IsList = true;
            while (Parser().CurTok != ']') {
              AnnotationArg Item;
              if (!ReadItem(Item))
                return false;
              Arg.Items.push_back(std::move(Item));
              if (Parser().CurTok == ',') {
                getNextToken();
              } else if (Parser().CurTok != ']') {
                LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
                           "I expected a `,` or a `]` in a list in the arguments of `@" +
                               Ann.Name + "`.",
                           SLM::ErrorCategory::SYNTAX_ERROR);
                return false;
              }
            }
            getNextToken(); // eat ']'
            return true;
          }
          if (Parser().CurTok == TOK_STRING_LITERAL) {
            Arg.Value = Lex().StringVal;
            Arg.IsString = true;
          } else if (Parser().CurTok == TOK_INT_LITERAL) {
            Arg.Value = Lex().NumLitSpelling;
            Arg.IsNumber = true;
          } else if (IsWord()) {
            Arg.Value = Lex().IdentifierStr;
            getNextToken();
            return ReadPathTail(Arg.Value);
          } else {
            BadArgument();
            return false;
          }
          getNextToken();
          return true;
        };
        if (IsWord()) {
          std::string Word = Lex().IdentifierStr;
          getNextToken();
          if (Parser().CurTok == TOK_COLON) {
            getNextToken(); // eat ':'
            Arg.Key = std::move(Word);
            if (!ReadValue())
              return nullptr;
          } else {
            if (!ReadPathTail(Word))
              return nullptr;
            Arg.Value = std::move(Word);
          }
        } else if (!ReadValue()) {
          return nullptr;
        }
        const bool WasNumber = Arg.IsNumber;
        Ann.Args.push_back(std::move(Arg));

        // `1 + 2`: a number that starts an expression is not an argument.
        if (WasNumber && Parser().CurTok != ',' && Parser().CurTok != ')') {
          BadArgument();
          return nullptr;
        }
        if (Parser().CurTok == ',') {
          getNextToken(); // eat ','
        } else if (Parser().CurTok != ')') {
          LogErrorAt(Lex().CurLoc, ErrCode::UnexpectedToken,
                     "I expected a `,` or a `)` in the arguments of `@" + Ann.Name +
                         "`.",
                     SLM::ErrorCategory::SYNTAX_ERROR);
          return nullptr;
        }
      }
      getNextToken(); // eat ')'
    }
    Annotations.push_back(std::move(Ann));
  }

  VisibilityMark DecoratedVis;
  if (Parser().CurTok == TOK_PUB) {
    DecoratedVis = {true, Lex().CurLoc};
    getNextToken(); // eat 'pub'/'public'
  }

  std::unique_ptr<ExprAST> Decl;
  if (Parser().CurTok == TOK_FN) {
    Decl = ParseFuncDef(HasCallerLocation);
  } else if (Parser().CurTok == TOK_EXTERN && !HasCallerLocation) {
    Decl = ParseExternDecl();
  } else if (Parser().CurTok == TOK_OPERATOR && HasCallerLocation && Annotations.empty()) {
    // An operator that panics on a broken precondition (`List`'s `[]`) names
    // its caller's line like any other stdlib function (FREEZE F-API-3).
    // Every operator dispatch site passes the hidden location argument.
    Decl = ParseOperatorDecl(HasCallerLocation);
  } else if (HasCallerLocation) {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
               "I expected `fn` or `operator` after `@caller_location`."
               "\n  Hint: Write `@caller_location` only before a function "
               "or operator declaration, with `fn foo(...): T { ... }` on the "
               "next line.", SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  } else {
    LogErrorAt(Lex().CurLoc, ErrCode::ExpectedKeyword,
               "I expected `fn` or `extern fn` after an annotation."
               "\n  Hint: Write an annotation right before the function declaration "
               "it describes, as in `@ownership(acquires)` followed on the next "
               "line by `extern fn malloc(size: int): void*;`.",
               SLM::ErrorCategory::SYNTAX_ERROR);
    return nullptr;
  }
  if (!Decl)
    return nullptr;

  if (DecoratedVis.IsPublic) {
    if (auto *Visible = dynamic_cast<VisibleDecl *>(Decl.get()))
      Visible->setVisibility(DecoratedVis);
  }
  if (!Annotations.empty()) {
    if (auto *Annotated = dynamic_cast<AnnotatedDecl *>(Decl.get()))
      Annotated->setAnnotations(std::move(Annotations));
    // TDP-2-006: where each test's body is, before any pass reports an error
    // inside it (TestRegistry.h).
    if (auto *F = dynamic_cast<FuncDefExprAST *>(Decl.get()))
      TestRegistry::noteTest(*F);
  }
  return Decl;
}

// ParseStaticPrefixed - called when CurTok == TOK_STATIC at the start of a
// declaration (SY-4). `static fn T.m()` is a static method; `static pub fn`
// puts the words in the wrong order (E087, with a Fix that swaps them).
std::unique_ptr<ExprAST> ParseStaticPrefixed() {
  const SourceLocation StaticLoc = Lex().CurLoc;
  getNextToken(); // eat 'static'
  if (Parser().CurTok == TOK_PUB) {
    const SourceLocation PubLoc = Lex().CurLoc;
    const std::string *Line = FixItSourceLine(PubLoc);
    std::string PubWord = "pub";
    if (LineReadsAt(Line, PubLoc.Col, "public"))
      PubWord = "public";
    TurfError Err(StaticLoc,
                  "I expected `static` after `" + PubWord + "`, not before it.",
                  "Write `" + PubWord + " static fn`.");
    Err.withCode(ErrCode::MisplacedVisibility);
    if (Line && StaticLoc.Line == PubLoc.Line &&
        LineReadsAt(Line, StaticLoc.Col, "static") &&
        PubLoc.Col == StaticLoc.Col + 7)
      Err.withFixIt(StaticLoc.Line, StaticLoc.Col,
                    PubLoc.Col + static_cast<int>(PubWord.size()),
                    PubWord + " static")
          .withFixDescription("write '" + PubWord + " static'");
    Err.raise();
    return nullptr;
  }
  if (Parser().CurTok != TOK_FN) {
    LogErrorAt(StaticLoc, ErrCode::ExpectedKeyword,
               "I expected `fn` after `static`."
               "\n  Hint: Write a static method as `static fn Type.name(...): R`.",
               SLM::ErrorCategory::DECLARATION);
    return nullptr;
  }
  return ParseFuncDef(false, StaticLoc);
}

// ParseVisibilityPrefixed - called when CurTok == TOK_PUB (`pub`/`public`).
//
// The ONE place a declaration's visibility mark is set, so "pub on something
// that is not a declaration" cannot be parsed by accident anywhere else:
// every declaration form is reached through here or not at all (struct fields
// are the one exception -- they are not expressions and ParseStructDecl()
// reads their `pub` itself). The token after `pub` is checked BEFORE it is
// parsed, so a misplacement is reported at the `pub` with a hint naming the
// fix, not as a confusing failure somewhere inside the wrong construct.
//
// `pub extern fn` is accepted: an extern fn is a named top-level function and
// the freeze's rule is "every named declaration" (LEC-002.md, Unresolved
// question 1).
std::unique_ptr<ExprAST> ParseVisibilityPrefixed() {
  using Where = MisplacedVisibilityError::Where;
  VisibilityMark Mark{true, Lex().CurLoc};
  getNextToken(); // eat 'pub'/'public'

  std::unique_ptr<ExprAST> Decl;
  switch (Parser().CurTok) {
  case TOK_FN:
    Decl = ParseFuncDef();
    break;
  case TOK_STATIC: {
    const SourceLocation StaticLoc = Lex().CurLoc;
    getNextToken(); // eat 'static'
    if (Parser().CurTok != TOK_FN) {
      LogErrorAt(StaticLoc, ErrCode::ExpectedKeyword,
                 "I expected `fn` after `static`."
                 "\n  Hint: Write a static method as `pub static fn Type.name(...): R`.",
                 SLM::ErrorCategory::DECLARATION);
      return nullptr;
    }
    Decl = ParseFuncDef(false, StaticLoc);
    break;
  }
  case TOK_STRUCT:
    Decl = ParseStructDecl();
    break;
  case TOK_ENUM:
    Decl = ParseEnumDecl();
    break;
  case TOK_MACHINE:
    Decl = ParseMachineDecl();
    break;
  case TOK_ERROR:
    Decl = ParseErrorDecl();
    break;
  case TOK_EXTERN:
    Decl = ParseExternDecl();
    break;
  case TOK_EXPORT:
    MisplacedVisibilityError(Mark.Loc, Where::WithExport).raise();
    return nullptr;
  case TOK_OPERATOR:
    MisplacedVisibilityError(Mark.Loc, Where::OnOperator).raise();
    return nullptr;
  case TOK_IMPORT:
    MisplacedVisibilityError(Mark.Loc, Where::OnImport).raise();
    return nullptr;
  case TOK_MUTABLE:
  case TOK_IMMUTABLE: {
    // SY-5: `pub immut NAME: T = value;` is a public module constant.
    // ParseModuleConstant() reports `pub mut`.
    std::string Word = "pub";
    if (const std::string *Line = FixItSourceLine(Mark.Loc);
        LineReadsAt(Line, Mark.Loc.Col, "public"))
      Word = "public";
    return ParseModuleConstant(Mark.Loc, /*IsPublic=*/true, Word);
  }
  case TOK_UNSAFE:
    MisplacedVisibilityError(Mark.Loc, Where::OnUnsafeBlock).raise();
    return nullptr;
  case TOK_AT: {
    MisplacedVisibilityError Err(Mark.Loc, Where::BeforeDecorator);
    // The fix moves `pub` to just before the `fn` the decorator is attached
    // to, so read ahead to it -- but only for the one shape the hint
    // describes, `@caller_location` straight into `fn`. Anything else keeps
    // the diagnostic exactly as it was. Error recovery skips to the next
    // declaration either way, so having consumed these tokens changes nothing.
    getNextToken(); // eat '@'
    if (Parser().CurTok == TOK_CALLER_LOCATION) {
      getNextToken(); // eat 'caller_location'
      if (Parser().CurTok == TOK_FN)
        Err.withDecoratorOrderFixIt(Lex().CurLoc);
    }
    Err.raise();
    return nullptr;
  }
  default:
    // DX-8: the use of a variable the writer tried to name `public` is
    // explained by that declaration's error.
    if (Parser().RecoverStatements && Parser().PubRejectedAsName && g_recoverActive)
      throw RecoverUnwind{};
    MisplacedVisibilityError(Mark.Loc, Where::NotFollowedByDeclaration).raise();
    return nullptr;
  }
  if (!Decl)
    return nullptr;

  // Every declaration node this switch can produce derives from VisibleDecl
  // (ASTDecl.h). A failed cast would mean a declaration form was added above
  // without giving it the mixin -- fail loudly rather than drop the `pub`.
  auto *Visible = dynamic_cast<VisibleDecl *>(Decl.get());
  assert(Visible && "declaration parsed under 'pub' cannot carry a visibility");
  if (Visible)
    Visible->setVisibility(Mark);
  return Decl;
}

// RejectReservedWordAsName - call where a NAME is expected and the token is
// not an identifier. `pub`/`public` became reserved words in LEC-002 and a
// lone `_` in LEC-003, so `mut pub: int` and `mut _: int` used to be valid
// (or at least lexable) programs and are now rejected ones; the bare
// "Expected a variable name" would leave the writer guessing why, so this
// names the cause and suggests a rename. Returns true if it reported.
bool RejectReservedWordAsName() {
  if (Parser().CurTok == TOK_WILDCARD) {
    // `_` alone is the wildcard pattern. `_name` is an ordinary identifier, and
    // is the spelling the unused-variable hint already recommends.
    InvalidPatternError(
        Lex().CurLoc,
        "`_` is the wildcard pattern, so I cannot use it as a name.",
        "Pick a real name, or prefix one with an underscore (`_unused`) to "
        "say a variable is deliberately unused. A bare `_` only means "
        "\"match anything\" in a `compare` pattern.")
        .raise();
    return true;
  }
  if (Parser().CurTok != TOK_PUB)
    return false;
  Parser().PubRejectedAsName = true;
  MisplacedVisibilityError(Lex().CurLoc, MisplacedVisibilityError::Where::UsedAsName).raise();
  return true;
}
