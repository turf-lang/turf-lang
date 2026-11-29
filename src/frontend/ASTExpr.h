#ifndef AST_EXPR_H
#define AST_EXPR_H

#include "frontend/AST.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APSInt.h"

/**
 * @brief A numeric literal. SEM-001 (docs/archive/ARCHITECTURE_OVERHAUL.md
 * §8, FREEZE.md §6.2 row 2): before this shape existed, an integer literal
 * was collapsed into a `long long` at LEX time (`strtoll`, `errno`
 * unchecked -- a 48-digit literal silently became `9223372036854775807`)
 * and a `double Val` copy was populated even when `IsInteger` was true, for
 * no consumer that ever needed it. Now the literal's value is carried
 * EXACTLY -- `llvm::APSInt` (arbitrary-precision, until SEM-002 checks it
 * against a destination type) for an integer, `llvm::APFloat` (the
 * exactly-rounded IEEE double, plus an explicit overflow flag) for a float
 * -- as a genuine tagged union: only one of IntVal_/FloatVal_ is ever
 * meaningful, selected by IsInteger_.
 *
 * `getIntVal()`/`getDoubleVal()` remain as narrow, TRUNCATING convenience
 * accessors (matching the pre-SEM-001 `long long`/`double` surface almost
 * every existing consumer only ever needed -- lint heuristics, debug
 * printing guarded by isInteger(), a compile-time array-bounds pass that
 * only ever deals in `int`-range indices) so this reshape did not force
 * every one of those call sites to become bignum-aware. A consumer that
 * genuinely needs the untruncated value (constant folding across a wide
 * literal, `--dump-ast`'s own round-trip proof, sandbox AST diffing) uses
 * getIntValExact()/getFloatValExact() instead -- see each call site's own
 * comment for which one it needed and why.
 */
class NumberExprAST : public ExprAST {
  llvm::APSInt IntVal_;    // exact, arbitrary-precision; meaningful iff IsInteger_
  llvm::APFloat FloatVal_; // exact rounded double; meaningful iff !IsInteger_
  bool IsInteger_;
  // True for a literal actually written in the source; false for a
  // compiler-synthesized constant (e.g. the desugared `1` in `x++`,
  // ParserStmt.cpp's default range bounds). SEM-002/later passes will use
  // this to decide whether a representability error should cite the
  // user's own source text or stay silent about an internal synthesis --
  // not consulted by anything in SEM-001 itself.
  bool IsUntyped_;
  // Float-only: true if decimal->binary rounding overflowed to +/-inf
  // (FREEZE.md §6.2 row 2's explicit "plus a flag" requirement). Always
  // false for a compiler-synthesized float and for any integer.
  bool Overflowed_ = false;
  // The literal's exact original source text (e.g. "0x1_000", "1.5e-3"),
  // empty for a compiler-synthesized constant. For diagnostics and for
  // --dump-ast's round-trip proof -- NOT necessarily reproducible from
  // IntVal_/FloatVal_ alone (radix, separators, and trailing zeros are all
  // lost once parsed into a value).
  std::string Spelling_;
  SourceLocation Loc_;

  // Full-fidelity constructor: every OTHER constructor below (and clone())
  // delegates here so there is exactly one place that initializes all
  // seven fields together -- see clone()'s own comment for why this
  // matters (a naive clone() built from the two "public convenience"
  // constructors alone silently lost IsUntyped_/Spelling_/Loc_).
  NumberExprAST(llvm::APSInt IV, llvm::APFloat FV, bool IsInteger,
               bool IsUntyped, bool Overflowed, std::string Spelling,
               SourceLocation Loc)
      : IntVal_(std::move(IV)), FloatVal_(std::move(FV)), IsInteger_(IsInteger),
        IsUntyped_(IsUntyped), Overflowed_(Overflowed),
        Spelling_(std::move(Spelling)), Loc_(Loc) {}

public:
  // Compiler-synthesized integer/float constants (IsUntyped_ = false, no
  // source spelling, a default-constructed {0,0,""} location) -- every
  // pre-existing call site that built a NumberExprAST directly
  // (ParserStmt.cpp's desugared range bounds, ParserCore.cpp's `x++`/`x--`
  // desugaring) keeps compiling unchanged through these two.
  explicit NumberExprAST(double Val)
      : NumberExprAST(llvm::APSInt::get(0), llvm::APFloat(Val), false, false,
                      false, "", SourceLocation{}) {}
  explicit NumberExprAST(long long Val)
      : NumberExprAST(llvm::APSInt::get(Val), llvm::APFloat::IEEEdouble(), true,
                      false, false, "", SourceLocation{}) {}

  // A real source literal, built by ParseNumberExpr (ParserLiteral.cpp)
  // from the lexer's own exact scan (NumLitSpelling/NumLitClean/
  // NumLitRadix, Lexer.h) -- IsUntyped_ = true.
  NumberExprAST(llvm::APSInt Val, std::string Spelling, SourceLocation Loc)
      : NumberExprAST(std::move(Val), llvm::APFloat::IEEEdouble(), true, true,
                      false, std::move(Spelling), Loc) {}
  NumberExprAST(llvm::APFloat Val, bool Overflowed, std::string Spelling,
               SourceLocation Loc)
      : NumberExprAST(llvm::APSInt::get(0), std::move(Val), false, true,
                      Overflowed, std::move(Spelling), Loc) {}

  bool isInteger() const { return IsInteger_; }
  bool isUntyped() const { return IsUntyped_; }
  bool overflowed() const { return Overflowed_; }
  const std::string &getSpelling() const { return Spelling_; }
  const SourceLocation &getLoc() const { return Loc_; }

  /// Exact, arbitrary-precision value. Only meaningful when isInteger().
  const llvm::APSInt &getIntValExact() const { return IntVal_; }
  /// Exact rounded value (see overflowed() for whether rounding it FROM the
  /// source text hit +/-inf). Only meaningful when !isInteger().
  const llvm::APFloat &getFloatValExact() const { return FloatVal_; }

  /// Narrow, truncating convenience accessor -- see the class doc comment.
  /// Safe against a wider-than-64-bit IntVal_ (never asserts/UB): widens or
  /// truncates to exactly 64 bits first, THEN extracts, so a literal like
  /// the 48-digit example in §10.2 returns a well-defined (if meaningless)
  /// value here instead of crashing -- exactness for that case lives only
  /// in getIntValExact().
  long long getIntVal() const { return IntVal_.extOrTrunc(64).getSExtValue(); }
  /// Only meaningful when !isInteger() -- every existing call site already
  /// guards with isInteger() before calling this (Lint.cpp, ASTPrinter).
  double getDoubleVal() const { return FloatVal_.convertToDouble(); }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitNumber(*this); }
  // Uses the private full-fidelity constructor directly (legal from a
  // member function regardless of access) so a clone of a
  // compiler-synthesized node stays compiler-synthesized (IsUntyped_
  // false) and a clone of a real source literal keeps its exact spelling
  // and location -- going through either public convenience constructor
  // instead would have silently reset IsUntyped_ to the wrong value for
  // one of the two cases.
  std::unique_ptr<ExprAST> clone() const override {
    return std::unique_ptr<NumberExprAST>(new NumberExprAST(
        IntVal_, FloatVal_, IsInteger_, IsUntyped_, Overflowed_, Spelling_,
        Loc_));
  }
};

// Binary Operation Node (Branch): Holds the Operator ('+'), the Left side (A),
// and the Right side (B).
class BinaryExprAST : public ExprAST {
  int Op; // The operator, like '+', '-', etc.
  SourceLocation Loc;
  std::unique_ptr<ExprAST> LHS;
  std::unique_ptr<ExprAST> RHS;

public:
  BinaryExprAST(SourceLocation Loc, int Op, std::unique_ptr<ExprAST> LHS,
                std::unique_ptr<ExprAST> RHS)
      : Loc(Loc), Op(Op), LHS(std::move(LHS)), RHS(std::move(RHS)) {}

  // True only for the `x != true` shape ParseUnary() synthesizes to desugar
  // a literal `!x` in the source (see Parser.cpp's ParseUnary, "Desugar: !x
  // -> x != true"). Lint.cpp's redundant-boolean-comparison check would
  // otherwise treat EVERY `!x` in the entire language as if the user had
  // literally written the comparison `x != true` and nag them to "remove"
  // a comparison that doesn't exist in their source at all -- this flag is
  // how that check tells the two apart. Not preserved by construction (only
  // ParseUnary's desugar site sets it); clone() below does propagate it so
  // cloned generic-instantiation bodies don't regain the false positive.
  bool IsDesugaredNot = false;

  const SourceLocation &getLoc() const { return Loc; }
  int getOp() const { return Op; }
  const ExprAST *getLHS() const { return LHS.get(); }
  const ExprAST *getRHS() const { return RHS.get(); }

  /// `operator<sym>` overloads whose name matches this node's operator
  /// token, gathered by Resolver::visitBinary() (empty for non-overloadable
  /// tokens like bitwise/`&&`/`||`, and for whitelisted tokens with no
  /// visible operator declared at all -- e.g. plain `int + int`). Mirrors
  /// FuncCallExprAST::callCandidates()'s two-phase pattern (see its doc
  /// comment). clone() returns a fresh node, so this is empty in cloned trees.

  /// The single overload TypeChecker::visitBinary() selected from
  /// operatorCandidates() by EXACT operand-type match (no numeric
  /// coercion -- see STRING_UFCS_OPERATOR_CHAR_RFC.md §4.2). Null means "no
  /// operator overload applies" -- Codegen falls through to the builtin
  /// arithmetic/comparison switch, exactly as it always has.
  /// clone() returns a fresh node, so this is null in cloned trees — same
  /// clone-semantics contract as ResolvedCallTarget.
  const FunctionSymbolList &operatorCandidates() const {
    return ReadModel().candidates(getNodeID(), OverloadSite::Operator);
  }
  FunctionSymbolList &mutOperatorCandidates() const {
    return WriteModel().candidatesFor(getNodeID(), OverloadSite::Operator);
  }
  const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget() const {
    return ReadModel().target(getNodeID(), OverloadSite::Operator);
  }
  void setOperatorTarget(std::shared_ptr<ResolverFunctionSymbol> Fn) const {
    WriteModel().setTarget(getNodeID(), OverloadSite::Operator, std::move(Fn));
  }

  /// LANG-001: unary `operator!` candidates -- ONLY ever populated when
  /// IsDesugaredNot is true (i.e. this node is really a user-written `!x`,
  /// not a literal `x != true`). Kept SEPARATE from
  /// operatorCandidates()/operatorTarget() above (which, for
  /// this same node, hold the BINARY `operator!=` candidates matching
  /// TOK_NEQ) rather than reusing them, because the two are genuinely
  /// different operators (unary `!` vs. binary `!=`) that happen to share
  /// one synthesized AST node for the `!x` shape -- see
  /// docs/development/changes/LANG-001.md for why `!x` is handled this way
  /// instead of becoming a real UnaryExprAST('!', ...) at parse time (in
  /// short: ParseUnary() has no type information yet, so it can't decide
  /// at parse time whether a given `!x` will end up wanting `operator!` or
  /// the builtin `x != true` comparison -- keeping the existing desugared
  /// shape and layering unary resolution ONTO it, checked first, preserves
  /// the builtin path's exact existing runtime semantics with zero risk of
  /// silently changing what `!5`/`!someBool` compute).
  const FunctionSymbolList &notOperatorCandidates() const {
    return ReadModel().candidates(getNodeID(), OverloadSite::NotOperator);
  }
  FunctionSymbolList &mutNotOperatorCandidates() const {
    return WriteModel().candidatesFor(getNodeID(), OverloadSite::NotOperator);
  }
  const std::shared_ptr<ResolverFunctionSymbol> &notOperatorTarget() const {
    return ReadModel().target(getNodeID(), OverloadSite::NotOperator);
  }
  void setNotOperatorTarget(std::shared_ptr<ResolverFunctionSymbol> Fn) const {
    WriteModel().setTarget(getNodeID(), OverloadSite::NotOperator, std::move(Fn));
  }


  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitBinary(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<BinaryExprAST>(Loc, Op,
                                                   CloneExprAST(LHS.get()),
                                                   CloneExprAST(RHS.get()));
    Cloned->IsDesugaredNot = IsDesugaredNot;
    // A clone's overloads are its own model entries, decided when it is
    // resolved and checked.
    return Cloned;
  }
};

// Assignment Node, represents things like "x = 5 + 2"
class AssignmentExprAST : public ExprAST {
  std::unique_ptr<ExprAST> LHS;
  SourceLocation Loc;
  std::unique_ptr<ExprAST> RHS;

public:
  AssignmentExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> LHS,
                    std::unique_ptr<ExprAST> RHS)
      : LHS(std::move(LHS)), Loc(Loc), RHS(std::move(RHS)) {}

  const SourceLocation &getLoc() const { return Loc; }
  const ExprAST *getLHS() const { return LHS.get(); }
  const ExprAST *getRHS() const { return RHS.get(); }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitAssignment(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<AssignmentExprAST>(Loc, CloneExprAST(LHS.get()),
                                               CloneExprAST(RHS.get()));
  }
};

// Compound Assignment Node, represents things like "x += 5"
class CompoundAssignmentExprAST : public ExprAST {
  SourceLocation Loc;
  int Opcode;
  std::unique_ptr<ExprAST> LHS;
  std::unique_ptr<ExprAST> RHS;

public:
  CompoundAssignmentExprAST(SourceLocation Loc, int Opcode,
                            std::unique_ptr<ExprAST> LHS,
                            std::unique_ptr<ExprAST> RHS)
      : Loc(Loc), Opcode(Opcode), LHS(std::move(LHS)), RHS(std::move(RHS)) {}

  const SourceLocation &getLoc() const { return Loc; }
  int getOpcode() const { return Opcode; }
  const ExprAST *getLHS() const { return LHS.get(); }
  const ExprAST *getRHS() const { return RHS.get(); }

  /// LANG-001/F-OP-2: compound assignment DESUGARS (`a op= b` ≡ `a = a op
  /// b`) -- there is no `operator+=`. Rather than literally rewriting the
  /// AST into an Assignment(Binary(...)) (which would evaluate the LHS
  /// LOCATION twice if it were ever a call/index expression -- explicitly
  /// disallowed by §13.5), this node keeps its single existing LHS
  /// evaluation and instead consults the underlying binary operator's own
  /// overload table, exactly like BinaryExprAST does. Gathered by
  /// Resolver::visitCompoundAssignment() keyed on `operatorFunctionName(
  /// Opcode)` (empty for a non-overloadable Opcode, e.g. the bitwise
  /// compound forms already reject non-int operands their own way).

  /// The single overload selected by exact match against (LHSType,
  /// RHSType). Not copied by clone().
  const FunctionSymbolList &operatorCandidates() const {
    return ReadModel().candidates(getNodeID(), OverloadSite::Operator);
  }
  FunctionSymbolList &mutOperatorCandidates() const {
    return WriteModel().candidatesFor(getNodeID(), OverloadSite::Operator);
  }
  const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget() const {
    return ReadModel().target(getNodeID(), OverloadSite::Operator);
  }
  void setOperatorTarget(std::shared_ptr<ResolverFunctionSymbol> Fn) const {
    WriteModel().setTarget(getNodeID(), OverloadSite::Operator, std::move(Fn));
  }


  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitCompoundAssignment(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<CompoundAssignmentExprAST>(
        Loc, Opcode, CloneExprAST(LHS.get()), CloneExprAST(RHS.get()));
  }
};

// Postfix Node, represents things like "x++" or "x--"
// Increment/decrement, both directions: `x++`/`x--` (IsPrefix=false) and
// `++x`/`--x` (IsPrefix=true). LANG-001 follow-up: prefix used to be a
// SEPARATE parse-time desugaring straight to `x = x + 1`
// (AssignmentExprAST(BinaryExprAST)), which only ever accepted a bare
// TOK_IDENTIFIER operand -- `++arr[0]`/`++obj.field` were parse errors,
// asymmetric with postfix (parsed as part of the general postfix chain, so
// `arr[0]++` already worked). Unified onto this ONE node for both
// directions instead: the operand is parsed the same way postfix's always
// was (`ParsePrimary()` -- primary + the full `[]`/`.`/`()` postfix chain),
// its LOCATION is evaluated exactly once (via codegenLValue()), and IsPrefix
// only changes (a) which value the expression evaluates to (old vs. new)
// and (b) nothing else -- the overload-resolution/immutability/scope-
// boundary logic is completely shared between both directions now.
class PostfixExprAST : public ExprAST {
  SourceLocation Loc;
  int Opcode;
  std::unique_ptr<ExprAST> Operand;

public:
  PostfixExprAST(SourceLocation Loc, int Opcode,
                 std::unique_ptr<ExprAST> Operand, bool IsPrefix = false)
      : Loc(Loc), Opcode(Opcode), Operand(std::move(Operand)),
        IsPrefix(IsPrefix) {}

  const SourceLocation &getLoc() const { return Loc; }
  int getOpcode() const { return Opcode; }
  const ExprAST *getOperand() const { return Operand.get(); }

  /// See the class doc comment above. Prefix's result is the NEW value;
  /// postfix's is the OLD value -- everything else about resolution and
  /// lowering is shared.
  bool IsPrefix;

  /// `operator+`/`operator-` candidates (arity 2), matched against
  /// (OperandType, int) -- the implicit "+1"/"-1" is always a plain `int`,
  /// for EITHER direction. Gathered by Resolver::visitPostfixExpr().
  /// Empty for a numeric operand (falls through to the builtin +1/-1 path
  /// unchanged).

  /// The single overload selected by exact match. Not copied by clone().
  const FunctionSymbolList &operatorCandidates() const {
    return ReadModel().candidates(getNodeID(), OverloadSite::Operator);
  }
  FunctionSymbolList &mutOperatorCandidates() const {
    return WriteModel().candidatesFor(getNodeID(), OverloadSite::Operator);
  }
  const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget() const {
    return ReadModel().target(getNodeID(), OverloadSite::Operator);
  }
  void setOperatorTarget(std::shared_ptr<ResolverFunctionSymbol> Fn) const {
    WriteModel().setTarget(getNodeID(), OverloadSite::Operator, std::move(Fn));
  }


  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitPostfixExpr(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<PostfixExprAST>(Loc, Opcode,
                                            CloneExprAST(Operand.get()),
                                            IsPrefix);
  }
};

// Variable Node, represents variable name like "x", "y", etc.
class VariableExprAST : public ExprAST {
  std::string Name;
  SourceLocation Loc;

public:
  VariableExprAST(SourceLocation Loc, std::string Name)
      : Loc(Loc), Name(Name) {}

  const std::string &getName() const { return Name; }
  llvm::Value *codegen() override;
  llvm::Value *codegenLValue() override;
  void accept(ASTVisitor &V) override { V.visitVariable(*this); }
  const SourceLocation &getLoc() const { return Loc; }

  // What the Resolver decided this name is lives in the SemanticModel, by
  // node id (F-S3); a clone has nothing decided until it is resolved.

  /// The variable a successful lookupVariable() found.
  const std::shared_ptr<VariableSymbol> &resolvedSymbol() const {
    return ReadModel().symbol(getNodeID(), SymbolSlot::Name);
  }
  void setResolvedSymbol(std::shared_ptr<VariableSymbol> Sym) const {
    WriteModel().setSymbol(getNodeID(), SymbolSlot::Name, std::move(Sym));
  }
  const VariableSymbol *getResolvedSymbol() const { return resolvedSymbol().get(); }

  /// Populated by the Resolver instead of ResolvedSymbol when this bare name
  /// refers to an `export immut` constant (self-reference in the declaring
  /// file, or an on-demand-imported bare name) rather than a real scoped
  /// variable -- exported constants have no alloca/storage (see
  /// ResolverConstantSymbol's doc comment), so Codegen checks this field
  /// FIRST and emits the literal value directly, never falling through to
  /// the ordinary ResolvedSymbol/NamedValues lookup chain. Points into a
  /// long-lived unordered_map owned by the Resolver's symbol table (never
  /// erased during a compile), so the raw pointer stays valid throughout.
  const ResolverConstantSymbol *resolvedConstant() const {
    return ReadModel().constant(getNodeID());
  }
  void setResolvedConstant(const ResolverConstantSymbol *C) const {
    WriteModel().setConstant(getNodeID(), C);
  }

  /// Populated by the Resolver instead of ResolvedSymbol/ResolvedConstant when
  /// this bare name refers to a real top-level `fn` used as a first-class
  /// function VALUE (e.g. `double_it` in `mutable f: fn(int): int =
  /// double_it;` or `apply(double_it, 5)`) rather than a local variable or
  /// constant. Only set here in visitVariable() -- a bare name in CALL
  /// position (the direct callee of a FuncCallExprAST) never reaches
  /// visitVariable() at all, and is resolved via the ordinary
  /// callCandidates()/ResolvedCallTarget path on FuncCallExprAST instead
  /// (see Resolver::visitFuncCall's VarCallee branch). A distinct field from
  /// ResolvedSymbol because a function value has no alloca/storage of its
  /// own to look up -- Codegen returns the llvm::Function* directly.
  const std::shared_ptr<ResolverFunctionSymbol> &resolvedFunctionRef() const {
    return ReadModel().function(getNodeID());
  }
  void setResolvedFunctionRef(std::shared_ptr<ResolverFunctionSymbol> Fn) const {
    WriteModel().setFunction(getNodeID(), std::move(Fn));
  }

  /// The module this node names when it is the base of a module-qualified
  /// method call (e.g. `io` in `io.printline(...)`). Empty for ordinary
  /// variables.
  const std::string &resolvedModuleName() const { return ReadModel().moduleName(getNodeID()); }
  void setResolvedModuleName(std::string Name) const {
    WriteModel().setModuleName(getNodeID(), std::move(Name));
  }
  /// This name is a struct's (the base of `Point.origin()`-style static use).
  bool isStructName() const {
    return ReadModel().fact(getNodeID(), SemanticModel::NameFact::StructName);
  }
  void setStructName(bool On) const {
    WriteModel().setFact(getNodeID(), SemanticModel::NameFact::StructName, On);
  }
  /// Set by the Resolver: this reads a size parameter of the enclosing
  /// generic function (`N` in `fn<T, N: size>`). Copied by clone(), so the
  /// monomorphizer can find it in an instantiation's body.
  bool IsSizeParamRef = false;
  /// The size parameter's value in an instantiation (set by the
  /// monomorphizer): the read is the constant `int` SizeValue.
  std::optional<int> SizeValue;
  /// LG-2: `name::<T>` -- type arguments written for the generic function
  /// this names, called (`identity::<int>(3)`) or used as a value
  /// (`immut g = identity::<int>;`). Empty for every other name.
  std::vector<TurfTypePtr> TypeArgs;
  /// F-1 phase 2 (#368): on the name the Parser leaves where a lambda is
  /// written (IsLambdaName()), one read per local the lambda captures, in its
  /// FuncDefExprAST::Captures order, resolved in the enclosing function. They
  /// are the values the environment is filled with when the lambda is
  /// evaluated, so every pass that follows reads (definite assignment, the
  /// escape check, unused variables) sees them here. Copied by clone() by
  /// name; a clone is resolved again.
  std::vector<std::unique_ptr<VariableExprAST>> CaptureReads;

  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<VariableExprAST>(Loc, Name);
    Cloned->TypeArgs = TypeArgs;
    for (const auto &R : CaptureReads)
      Cloned->CaptureReads.push_back(
          std::unique_ptr<VariableExprAST>(static_cast<VariableExprAST *>(R->clone().release())));
    Cloned->IsSizeParamRef = IsSizeParamRef;
    Cloned->SizeValue = SizeValue;
    return Cloned;
    // What the Resolver decided is not copied: the clone's model entries are
    // its own, made when it is resolved.
  }
};

class UnaryExprAST : public ExprAST {
  SourceLocation Loc;
  int Opcode;
  std::unique_ptr<ExprAST> Operand;

public:
  // Before this field existed, UnaryExprAST carried no source location at
  // all, and TypeChecker::visitUnary()'s type-mismatch diagnostics for '-'
  // and '~' had no location to report at all -- they hardcoded {0, 0}
  // directly, producing "error at line 0, col 0" with no code snippet
  // shown. Every construction site (Parser.cpp) now passes the operator
  // token's real location explicitly.
  UnaryExprAST(SourceLocation Loc, int Opcode, std::unique_ptr<ExprAST> Operand)
      : Loc(Loc), Opcode(Opcode), Operand(std::move(Operand)) {}

  const SourceLocation &getLoc() const { return Loc; }
  int getOpcode() const { return Opcode; }
  const ExprAST *getOperand() const { return Operand.get(); }

  /// LANG-001: `operator<sym>` overloads (arity 1) whose name matches this
  /// node's opcode, gathered by Resolver::visitUnary() -- mirrors
  /// BinaryExprAST::operatorCandidates() exactly (empty for a
  /// non-overloadable opcode, e.g. unary '+', and for an overloadable one
  /// with no visible declaration -- plain `-5` on a numeric literal has
  /// none). clone() returns a fresh node, so this is empty in cloned trees.

  /// The single overload TypeChecker::visitUnary() selected from
  /// operatorCandidates() by EXACT operand-type match (F-OP-1 -- no
  /// numeric coercion). Null means "no operator overload applies" --
  /// Codegen falls through to the builtin unary switch, exactly as it
  /// always has. Not copied by clone() -- same contract as
  /// BinaryExprAST::operatorTarget().
  const FunctionSymbolList &operatorCandidates() const {
    return ReadModel().candidates(getNodeID(), OverloadSite::Operator);
  }
  FunctionSymbolList &mutOperatorCandidates() const {
    return WriteModel().candidatesFor(getNodeID(), OverloadSite::Operator);
  }
  const std::shared_ptr<ResolverFunctionSymbol> &operatorTarget() const {
    return ReadModel().target(getNodeID(), OverloadSite::Operator);
  }
  void setOperatorTarget(std::shared_ptr<ResolverFunctionSymbol> Fn) const {
    WriteModel().setTarget(getNodeID(), OverloadSite::Operator, std::move(Fn));
  }


  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitUnary(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<UnaryExprAST>(Loc, Opcode,
                                          CloneExprAST(Operand.get()));
  }
}; // UnaryExprAST

// Address-of expression: &expr — evaluates to a pointer to the operand's
// storage location. The operand must be an lvalue (named variable or field).
class AddressOfExprAST : public ExprAST {
  SourceLocation Loc;
  std::unique_ptr<ExprAST> Operand;

public:
  AddressOfExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Operand)
      : Loc(Loc), Operand(std::move(Operand)) {}

  SourceLocation getLoc() const { return Loc; }
  const ExprAST *getOperand() const { return Operand.get(); }

  llvm::Value *codegen() override;
  // &expr is never itself an lvalue.
  llvm::Value *codegenLValue() override { return nullptr; }
  // Dispatch to the dedicated visitAddressOf hook so the TypeChecker and
  // Resolver can handle &expr as distinct from plain unary negation.
  void accept(ASTVisitor &V) override { V.visitAddressOf(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<AddressOfExprAST>(Loc, CloneExprAST(Operand.get()));
  }
};

class SizeOfExprAST : public ExprAST {
  SourceLocation Loc;
  TurfTypePtr TypeArg;

public:
  SizeOfExprAST(SourceLocation Loc, TurfTypePtr TypeArg)
      : Loc(Loc), TypeArg(std::move(TypeArg)) {}

  const SourceLocation &getLoc() const { return Loc; }
  TurfTypePtr getTypeArg() const { return TypeArg; }
  /// TYPE-002 (S12a): lets the monomorphizer rewrite `sizeof(T)` to
  /// `sizeof(int)` (etc.) on a clone -- mirrors VarDeclExprAST::setTypePtr().
  void setTypeArg(TurfTypePtr T) { TypeArg = std::move(T); }
  /// Where the type between the parentheses is written.
  SourceLocation TypeLoc;

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitSizeOf(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<SizeOfExprAST>(Loc, TypeArg);
    Cloned->TypeLoc = TypeLoc;
    return Cloned;
  }
};

/// `caller_location` (STD-002, ARCHITECTURE_OVERHAUL.md §8/§15.6(a)) -- a
/// bare, non-callable expression of type `string`, legal only inside a
/// function declared `@caller_location` (FuncDefExprAST::HasCallerLocation).
/// Deliberately its OWN tiny node type rather than an ordinary
/// VariableExprAST("caller_location"): the value it reads is never a real
/// declared Turf-level parameter (it never appears in Params -- see
/// FuncDefExprAST's own doc comment for why: keeping it out of Params is
/// what keeps overload arity/mangling completely untouched by this feature),
/// so it has no ResolvedSymbol, is never assignable, and must not be
/// reachable through any of the generic VariableExprAST machinery
/// (LValue codegen, `self`-name special-casing, etc.) that assumes a real
/// declared symbol exists. TypeChecker::visitCallerLocation() is the sole
/// gate deciding whether this is legal at all (mirrors the unsafe-gate's
/// TypeChecker-only enforcement, docs/architecture/pointers_and_references.md
/// §2.5); Codegen reads the enclosing function's own hidden parameter
/// directly out of NamedValues (CodegenCore.cpp's BuildCallerLocationValue(),
/// shared with the call-site injection logic in CodegenFunc.cpp).
class CallerLocationExprAST : public ExprAST {
  SourceLocation Loc;

public:
  explicit CallerLocationExprAST(SourceLocation Loc) : Loc(Loc) {}

  const SourceLocation &getLoc() const { return Loc; }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitCallerLocation(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<CallerLocationExprAST>(Loc);
  }
};

// ── Compare / Matches / Done ─────────────────────────────────────────────────
// A single arm in a compare statement.
// 'Values' holds all the stacked patterns:
//   matches (1):
//   matches (2):
//     body
//   done
// → one MatchesArm with Values = {1, 2} and the shared body.
struct MatchesArm {
  SourceLocation Loc;                           ///< location of the first 'matches'
  /// One entry per stacked `matches` header. A plain expression is the
  /// original value pattern (equality against the subject, unchanged since
  /// before LEC-003); a WildcardPatternExprAST, BindingPatternExprAST or
  /// StructPatternExprAST is one of the destructuring forms (FREEZE.md §6.17).
  std::vector<std::unique_ptr<ExprAST>> Values;
  /// Parallel to `Values` (always the same length): header K's `if <guard>`,
  /// or nullptr. A guard belongs to ITS header, not the arm -- `matches A if
  /// g: matches B:` runs the shared body for (A and g) or B -- so every
  /// header is an independent alternative tried in source order.
  std::vector<std::unique_ptr<ExprAST>> Guards;
  std::unique_ptr<ExprAST> Body;                ///< shared arm body (BlockExprAST)
  /// The arm's bindings, one symbol per distinct name, declared by the
  /// Resolver in the arm's own scope. Every header of the arm must bind
  /// exactly these names (same name, same type), so the shared body reads
  /// one symbol no matter which header matched. Resolve-time state: never
  /// copied by clone(): cloned ASTs must be re-resolved.
  std::vector<std::shared_ptr<VariableSymbol>> Bindings;
};

// ── Destructuring patterns (LEC-003, FREEZE.md §6.17 / F-PAT-1) ──────────────
//
// Patterns are ExprAST nodes (they are children of a CompareExprAST, appear
// as CFG statements and are visited by the same ASTVisitor as everything
// else) but they are never evaluated: codegen() is deliberately a fatal
// error, because a pattern is lowered by CompareExprAST::codegen() as part of
// the arm's test, never on its own.
//
// Which node a `matches` header produces:
//   matches 3:               -> NumberExprAST (the legacy value pattern)
//   matches _:               -> WildcardPatternExprAST
//   matches Point { x, .. }: -> StructPatternExprAST
//   (nested, inside a struct pattern's field list)
//   x: 0 / x: Color::Red     -> the value expression itself
//   x: _                     -> WildcardPatternExprAST
//   x / x: name              -> BindingPatternExprAST
//   x: Inner { a }           -> StructPatternExprAST
// A bare identifier is a BINDING only inside a destructuring pattern; at the
// top of a header it stays an ordinary value expression (equality against a
// variable), which is what keeps every pre-LEC-003 program meaning what it
// meant.

/// `_` -- matches anything, binds nothing.
class WildcardPatternExprAST : public ExprAST {
  SourceLocation Loc;

public:
  explicit WildcardPatternExprAST(SourceLocation Loc) : Loc(Loc) {}
  const SourceLocation &getLoc() const { return Loc; }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitWildcardPattern(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<WildcardPatternExprAST>(Loc);
  }
};

/// A name inside a destructuring pattern: binds the matched value,
/// immutably, for the arm's guard and body.
class BindingPatternExprAST : public ExprAST {
  std::string Name;
  SourceLocation Loc;

public:
  BindingPatternExprAST(SourceLocation Loc, std::string Name)
      : Name(std::move(Name)), Loc(Loc) {}
  const SourceLocation &getLoc() const { return Loc; }
  const std::string &getName() const { return Name; }

  /// Set by the Resolver (the arm's shared symbol for this name). The
  /// symbol's Type is a placeholder until TypeChecker::visitCompare() writes
  /// the matched field's real type into it -- the same "placeholder now,
  /// refine later" contract ForEachExprAST's loop variable uses. In the
  /// SemanticModel (F-S3).
  const std::shared_ptr<VariableSymbol> &resolvedVar() const {
    return ReadModel().symbol(getNodeID(), SymbolSlot::Name);
  }
  void setResolvedVar(std::shared_ptr<VariableSymbol> Sym) const {
    WriteModel().setSymbol(getNodeID(), SymbolSlot::Name, std::move(Sym));
  }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitBindingPattern(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<BindingPatternExprAST>(Loc, Name);
  }
};

/// One `name` or `name: <pattern>` entry of a struct pattern.
struct FieldPattern {
  std::string Name;             ///< the struct field being matched
  SourceLocation Loc;           ///< the field name's location
  std::unique_ptr<ExprAST> Sub; ///< what the field's value must match
  /// `{ x }` (true) versus `{ x: x }`: the shorthand's sub-pattern is a
  /// BindingPatternExprAST synthesized by the Parser, so a diagnostic about
  /// it can say "the field `x`" rather than point at text that isn't there.
  bool IsShorthand = false;
  /// Set by the TypeChecker: the field's type for THIS instantiation (generic
  /// parameters substituted, NamedType resolved), which Codegen reads to load
  /// and compare the field without re-deriving it.
  TurfTypePtr FieldType;
};

/// `Name { field: pattern, field, .. }` -- destructures a struct value.
class StructPatternExprAST : public ExprAST {
  SourceLocation Loc;
  /// The struct as SPELLED (`Point`, `geometry::Point`), a NamedType the
  /// Resolver validates and rewrites to a TypeIdentity exactly like a type
  /// annotation's. Shared, not deep-copied, by clone() -- like every other
  /// AST type pointer -- so a cloned pattern keeps its resolution.
  TurfTypePtr TypeSpelling;
  std::vector<FieldPattern> Fields;
  bool HasRest;            ///< a trailing `..`: fields not listed are ignored
  SourceLocation RestLoc;

public:
  StructPatternExprAST(SourceLocation Loc, TurfTypePtr TypeSpelling,
                       std::vector<FieldPattern> Fields, bool HasRest,
                       SourceLocation RestLoc)
      : Loc(Loc), TypeSpelling(std::move(TypeSpelling)),
        Fields(std::move(Fields)), HasRest(HasRest), RestLoc(RestLoc) {}

  const SourceLocation &getLoc() const { return Loc; }
  const TurfTypePtr &getTypeSpelling() const { return TypeSpelling; }
  const std::vector<FieldPattern> &getFields() const { return Fields; }
  std::vector<FieldPattern> &getFieldsMut() { return Fields; }
  bool hasRest() const { return HasRest; }
  const SourceLocation &getRestLoc() const { return RestLoc; }

  /// Set by the TypeChecker: the type of the value this pattern is matched
  /// against -- a struct, or a `&Struct` the pattern looks through. Kept as
  /// the subject/field declared it (a NamedType or GenericType is NOT
  /// resolved here): Codegen resolves it to the instantiated LLVM struct the
  /// same way FieldAccessExprAST::codegen() resolves a base's type.
  TurfTypePtr MatchedType;

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitStructPattern(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    std::vector<FieldPattern> ClonedFields;
    ClonedFields.reserve(Fields.size());
    for (const auto &F : Fields) {
      FieldPattern C;
      C.Name = F.Name;
      C.Loc = F.Loc;
      C.Sub = CloneExprAST(F.Sub.get());
      C.IsShorthand = F.IsShorthand;
      ClonedFields.push_back(std::move(C));
    }
    return std::make_unique<StructPatternExprAST>(
        Loc, TypeSpelling, std::move(ClonedFields), HasRest, RestLoc);
    // Note: MatchedType and each FieldType are TypeChecker output,
    // intentionally NOT copied -- a clone is re-typechecked. ✓
  }
};

/// `Type::Variant`, `Type::Variant(sub, sub)` or `Type::Variant(sub, ..)` --
/// destructures an error value (LEC-004, FREEZE.md §6.18 / F-ERR-1): matches
/// when the value's tag is this variant and each listed payload field, read
/// positionally, matches its sub-pattern.
///
/// Sub-patterns are what a struct pattern's fields take (`_`, a name that
/// binds, a literal, an enum variant, a nested struct pattern). Like a struct
/// pattern it lists every field or ends in `..`, so it cannot keep compiling,
/// meaning something different, after a field is added to the variant.
class ErrorVariantPatternExprAST : public ExprAST {
  SourceLocation Loc;
  /// The `Left::Right` that names the variant, always the ScopeAccessExprAST
  /// the expression parser built for it (held as ExprAST only because that
  /// class is declared after this header, ASTAccess.h), so the Resolver
  /// validates and rewrites it the way it does any other scope access: the
  /// error type's identity, visibility, "no such variant" suggestions. Never
  /// visited as an expression -- a pattern is lowered by
  /// CompareExprAST::codegenPatterns().
  std::unique_ptr<ExprAST> Head;
  std::vector<std::unique_ptr<ExprAST>> Subs;
  bool HasParens; ///< written `E::V(...)` versus the bare `E::V`
  bool HasRest;   ///< a trailing `..`: fields not listed are ignored
  SourceLocation RestLoc;

public:
  ErrorVariantPatternExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Head,
                             std::vector<std::unique_ptr<ExprAST>> Subs,
                             bool HasParens, bool HasRest, SourceLocation RestLoc)
      : Loc(Loc), Head(std::move(Head)), Subs(std::move(Subs)),
        HasParens(HasParens), HasRest(HasRest), RestLoc(RestLoc) {}

  const SourceLocation &getLoc() const { return Loc; }
  const ExprAST *getHead() const { return Head.get(); }
  ExprAST *getHeadMut() { return Head.get(); }
  std::unique_ptr<ExprAST> releaseHead() { return std::move(Head); }
  const std::vector<std::unique_ptr<ExprAST>> &getSubs() const { return Subs; }
  std::vector<std::unique_ptr<ExprAST>> &getSubsMut() { return Subs; }
  bool hasParens() const { return HasParens; }
  bool hasRest() const { return HasRest; }
  const SourceLocation &getRestLoc() const { return RestLoc; }

  /// Set by the TypeChecker: one entry per listed sub-pattern, the declared
  /// type of the payload field it is matched against (NamedType resolved), for
  /// Codegen to load and compare the field without re-deriving it.
  std::vector<TurfTypePtr> FieldTypes;

  /// Set by the TypeChecker: every listed field's pattern is irrefutable (`_`
  /// or a name), so this header matches EVERY error of its variant. That is
  /// what lets the variants of a declared error type, covered one by one,
  /// make a `compare` exhaustive without `otherwise` -- though never a
  /// catch-all arm, which only `_` is for an error value.
  bool FieldsIrrefutable = false;

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitErrorVariantPattern(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    std::vector<std::unique_ptr<ExprAST>> ClonedSubs;
    ClonedSubs.reserve(Subs.size());
    for (const auto &S : Subs)
      ClonedSubs.push_back(CloneExprAST(S.get()));
    return std::make_unique<ErrorVariantPatternExprAST>(
        Loc, CloneExprAST(Head.get()), std::move(ClonedSubs), HasParens, HasRest,
        RestLoc);
    // Note: FieldTypes is TypeChecker output, intentionally NOT copied. ✓
  }
};

/// compare (subject) { matches val: ... done  otherwise: ... }
class CompareExprAST : public ExprAST {
  SourceLocation Loc;
  std::unique_ptr<ExprAST> Subject;
  std::vector<MatchesArm> Arms;
  std::unique_ptr<ExprAST> OtherBody;  ///< nullptr if no 'otherwise'
  SourceLocation OtherLoc;

public:
  /// Set by TypeChecker when the subject is a string — selects strcmp chain codegen.
  bool SubjectIsString = false;
  bool SubjectIsEnum   = false;
  /// Set by the TypeChecker: with no `otherwise`, the arms provably cover
  /// every value of the subject (FREEZE.md §6.17: a complete set of enum
  /// variants or bool values, or an unguarded irrefutable header), so the
  /// "no arm matched" path cannot happen. The CFG reads it to decide whether
  /// that path exists at all -- see CFGBuilder::visitCompare(). Generalizes
  /// what SubjectIsEnum alone used to say before patterns existed.
  bool Exhaustive = false;

  /// True when this compare needs the ordered test-chain lowering rather than
  /// the original `switch`/`strcmp` one: some header is a destructuring
  /// pattern or carries a guard. A compare of plain value patterns never
  /// does, so every pre-LEC-003 program keeps its exact code generation.
  bool needsPatternCodegen() const {
    for (const auto &Arm : Arms) {
      for (const auto &G : Arm.Guards)
        if (G)
          return true;
      for (const auto &V : Arm.Values)
        if (dynamic_cast<const WildcardPatternExprAST *>(V.get()) ||
            dynamic_cast<const BindingPatternExprAST *>(V.get()) ||
            dynamic_cast<const StructPatternExprAST *>(V.get()) ||
            dynamic_cast<const ErrorVariantPatternExprAST *>(V.get()))
          return true;
    }
    return false;
  }

  CompareExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Subject,
                 std::vector<MatchesArm> Arms,
                 std::unique_ptr<ExprAST> OtherBody,
                 SourceLocation OtherLoc)
      : Loc(Loc), Subject(std::move(Subject)), Arms(std::move(Arms)),
        OtherBody(std::move(OtherBody)), OtherLoc(OtherLoc) {}

  const SourceLocation &getLoc()       const { return Loc; }
  const SourceLocation &getOtherLoc()  const { return OtherLoc; }
  const ExprAST        *getSubject()   const { return Subject.get(); }
        ExprAST        *getSubjectMut()      { return Subject.get(); }
  const std::vector<MatchesArm> &getArms() const { return Arms; }
        std::vector<MatchesArm> &getArmsMut()    { return Arms; }
  const ExprAST *getOtherBody()        const { return OtherBody.get(); }
        ExprAST *getOtherBodyMut()           { return OtherBody.get(); }

  llvm::Value *codegen() override;
  /// The ordered test-chain lowering codegen() hands off to when
  /// needsPatternCodegen() (CodegenPattern.cpp).
  llvm::Value *codegenPatterns();
  void accept(ASTVisitor &V) override { V.visitCompare(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    std::vector<MatchesArm> ClonedArms;
    ClonedArms.reserve(Arms.size());
    for (const auto &Arm : Arms) {
      MatchesArm CA;
      CA.Loc = Arm.Loc;
      for (const auto &V : Arm.Values)
        CA.Values.push_back(CloneExprAST(V.get()));
      for (const auto &G : Arm.Guards)
        CA.Guards.push_back(CloneExprAST(G.get()));
      CA.Body = CloneExprAST(Arm.Body.get());
      ClonedArms.push_back(std::move(CA));
    }
    return std::make_unique<CompareExprAST>(
        Loc, CloneExprAST(Subject.get()), std::move(ClonedArms),
        CloneExprAST(OtherBody.get()), OtherLoc);
  }
};

class BoolExprAST : public ExprAST {
  bool Val;

public:
  BoolExprAST(bool Val) : Val(Val) {}
  bool getVal() const { return Val; }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitBool(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<BoolExprAST>(Val);
  }
};

// A single-byte char literal ('x'). Deliberately a distinct AST node from
// StringExprAST -- see STRING_UFCS_OPERATOR_CHAR_RFC.md §3: char is a byte,
// not a codepoint, with no arithmetic and only built-in comparisons.
class CharExprAST : public ExprAST {
  char Val;

public:
  explicit CharExprAST(char Val) : Val(Val) {}
  char getVal() const { return Val; }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitChar(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<CharExprAST>(Val);
  }
};

class StringExprAST : public ExprAST {
  std::string Val;

public:
  StringExprAST(std::string Val) : Val(std::move(Val)) {}
  const std::string &getValue() const { return Val; }
  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitString(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<StringExprAST>(Val);
  }
};

class NullExprAST : public ExprAST {
  SourceLocation Loc;

public:
  NullExprAST(SourceLocation Loc) : Loc(Loc) {}
  const SourceLocation &getLoc() const { return Loc; }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitNull(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<NullExprAST>(Loc);
  }
};

// Explicit type conversion: int(expr) / double(expr)
class CastExprAST : public ExprAST {
  TurfTypePtr DestType;
  std::unique_ptr<ExprAST> Operand;
  SourceLocation Loc;

public:
  CastExprAST(SourceLocation Loc, TurfTypePtr DestType,
              std::unique_ptr<ExprAST> Operand)
      : DestType(std::move(DestType)), Operand(std::move(Operand)), Loc(Loc) {}

  const TurfType *getDestType() const { return DestType.get(); }
  TurfTypePtr getDestTypePtr() const { return DestType; }
  /// TYPE-002 (S12a): lets the monomorphizer rewrite `x to T` to `x to int`
  /// (etc.) on a clone -- mirrors VarDeclExprAST::setTypePtr().
  void setDestType(TurfTypePtr T) { DestType = std::move(T); }
  const ExprAST *getOperand() const { return Operand.get(); }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitCast(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<CastExprAST>(Loc, DestType,
                                         CloneExprAST(Operand.get()));
  }
  // Kept for codegen access
  const SourceLocation &getLoc() const { return Loc; }
};

#endif
