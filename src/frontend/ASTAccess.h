#ifndef AST_ACCESS_H
#define AST_ACCESS_H

#include "diagnostics/CompilerFix.h"
#include "frontend/AST.h"
#include "sema/Intrinsics.h"

#include <unordered_map>

// Call to a user-defined function: name(arg1, arg2, ...)
class FuncCallExprAST : public ExprAST {
  std::unique_ptr<ExprAST> Callee;
  std::vector<std::unique_ptr<ExprAST>> Args;
  SourceLocation Loc;

public:
  FuncCallExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Callee,
                  std::vector<std::unique_ptr<ExprAST>> Args)
      : Callee(std::move(Callee)), Args(std::move(Args)), Loc(Loc) {}
  const ExprAST *getCallee() const { return Callee.get(); }
  const SourceLocation &getLoc() const { return Loc; }
  const std::vector<std::unique_ptr<ExprAST>> &getArgs() const { return Args; }
  // Where each argument and the ')' are written (SL-7: the fix for a wrong
  // argument count). Set by the parser; empty for a call it did not parse.
  CallArgSpans ArgSpans;

  // What the passes decided about this call lives in the SemanticModel, by
  // node id (F-S3); these read and record it. A clone is a new node, so it
  // starts with nothing decided.








  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitFuncCall(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<FuncCallExprAST>(Loc, CloneExprAST(Callee.get()),
                                                    CloneExprList(Args));
    Cloned->ArgSpans = ArgSpans; // where the source writes it, like Loc
    return Cloned;
    // What the passes decided is not copied: a clone's model entries are
    // its own, made when it is resolved and checked.
  }
};

// ScopeAccessKind (what a `Left::Right` turns out to mean) is in
// sema/SemanticModel.h: the Resolver decides it, and the model holds it.

// `Left::Right` -- the general namespace-resolution operator. Originally
// only ever meant an enum-variant reference (EnumName::Variant); now also
// covers module-qualified function/type access (io::printline,
// list::List<int>). Renamed from EnumAccessExprAST when this was
// generalized: the class is otherwise unchanged in shape (still exactly
// two names + a location), because the parser was ALREADY fully agnostic
// about what `Identifier '::' Identifier` means -- it just records the two
// names and lets the Resolver decide, so widening what the Resolver is
// willing to decide is all a new kind of `::` usage needs.
class ScopeAccessExprAST : public ExprAST {
    std::string    LeftName;
    std::string    RightName;
    SourceLocation LeftLoc;
    SourceLocation RightLoc;
    SourceLocation Loc;
    // The `Module` in `Module::EnumName::Variant` (empty for the ordinary
    // `EnumName::Variant` form). A THIRD name is otherwise unrepresentable
    // in this node's two-name shape -- `Module::EnumName` on its own parses
    // as an ordinary ScopeAccessExprAST(LeftName=Module, RightName=EnumName)
    // like any other `Left::Right`, but when the PARSER sees yet another
    // `::` immediately follow, it knows the pair it just built was actually
    // a module-qualified ENUM NAME, not the enum-and-variant pair itself --
    // reinterpreted as ModuleQualifier=LeftName, LeftName=RightName (the
    // enum), RightName=the real variant that follows the second `::`. Only
    // meaningful when ResolvedKind == EnumVariant; validated the same way
    // as a qualified type/struct-literal (Resolver::validateModuleQualifier()).
    std::string ModuleQualifier;
    // FDN-003: LeftName has been rewritten from a spelling to a
    // TypeIdentity by the Resolver (resolveScopeLeftType()). Needed for the
    // same reason as NamedType's own flag (Types.h): a main-file type's
    // identity is its bare spelling, so the text alone can't say "done".
    bool LeftIsTypeIdentity = false;
public:



    ScopeAccessExprAST(SourceLocation Loc, std::string LeftName,
                       SourceLocation LeftLoc, std::string RightName,
                       SourceLocation RightLoc, std::string ModuleQualifier = "")
        : LeftName(std::move(LeftName)), RightName(std::move(RightName)),
          LeftLoc(LeftLoc), RightLoc(RightLoc), Loc(Loc),
          ModuleQualifier(std::move(ModuleQualifier)) {}
    // Convenience overload for call sites that don't need distinct
    // left/right locations (both default to the whole expression's Loc).
    ScopeAccessExprAST(SourceLocation Loc, std::string LeftName, std::string RightName)
        : ScopeAccessExprAST(Loc, std::move(LeftName), Loc, std::move(RightName), Loc) {}

    const std::string& getLeftName()  const { return LeftName; }
    const std::string& getRightName() const { return RightName; }
    const SourceLocation& getLeftLoc()  const { return LeftLoc; }
    const SourceLocation& getRightLoc() const { return RightLoc; }
    /// `Left::Right` as written, from the left name to the end of the right.
    SourceLocation getPathSpan() const {
      SourceLocation S = LeftLoc.Line > 0 ? LeftLoc : Loc;
      if (RightLoc.Line > 0 && RightLoc.EndCol > 0) {
        S.EndLine = RightLoc.EndLine > 0 ? RightLoc.EndLine : RightLoc.Line;
        S.EndCol = RightLoc.EndCol;
      }
      return S;
    }
    const SourceLocation& getLoc()   const { return Loc; }
    const std::string& getModuleQualifier() const { return ModuleQualifier; }
    bool isLeftTypeIdentity() const { return LeftIsTypeIdentity; }
    /// FDN-003: the Resolver's one write -- see LeftIsTypeIdentity.
    void resolveLeftTypeTo(std::string Identity) {
        LeftName = std::move(Identity);
        LeftIsTypeIdentity = true;
    }
    // Pre-existing call sites written against the enum-only meaning of this
    // node (TypeChecker's compare/matches exhaustiveness checks, Codegen's
    // enum-variant codegen) keep working unchanged via these aliases.
    const std::string& getEnumName() const { return LeftName; }
    const std::string& getVariant()  const { return RightName; }
    llvm::Value* codegen() override;
    void accept(ASTVisitor& V) override { V.visitScopeAccess(*this); }
    /// LG-1: `Name<Args>::member` -- the left side written with its type
    /// arguments, as the GenericType a type position would parse
    /// (`List<int>` in `List<int>::default()`). Null for every other
    /// `Left::Right`. The Resolver validates it like a declared type.
    TurfTypePtr LeftType;

    /// LG-2: `module::f::<T>` -- type arguments written for the generic
    /// function this names. Empty for every other `Left::Right`.
    std::vector<TurfTypePtr> TypeArgs;

    std::unique_ptr<ExprAST> clone() const override {
        auto Cloned = std::make_unique<ScopeAccessExprAST>(Loc, LeftName, LeftLoc,
                                                            RightName, RightLoc,
                                                            ModuleQualifier);
        Cloned->LeftIsTypeIdentity = LeftIsTypeIdentity;
        Cloned->LeftType = LeftType;
        Cloned->TypeArgs = TypeArgs;
        return Cloned;
    }
};

// Base.Field
class FieldAccessExprAST : public ExprAST {
  std::unique_ptr<ExprAST> Base;
  std::string FieldName;
  SourceLocation Loc;      ///< location of the '.' token
  SourceLocation NameLoc;  ///< location of the field name token itself -- see issue #230

public:
  FieldAccessExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Base,
                     std::string FieldName, SourceLocation NameLoc)
      : Loc(Loc), Base(std::move(Base)), FieldName(std::move(FieldName)),
        NameLoc(NameLoc) {}

  const SourceLocation &getLoc() const { return Loc; }
  const SourceLocation &getNameLoc() const { return NameLoc; }
  const ExprAST *getBase() const { return Base.get(); }
  const std::string &getFieldName() const { return FieldName; }

  llvm::Value *codegen() override;
  llvm::Value *codegenLValue() override;
  void accept(ASTVisitor &V) override { V.visitFieldAccess(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<FieldAccessExprAST>(Loc, CloneExprAST(Base.get()),
                                                FieldName, NameLoc);
  }
};

// Array literal: [expr, expr, ...]
class ArrayLiteralExprAST : public ExprAST {
  std::vector<std::unique_ptr<ExprAST>> Elements;
  SourceLocation Loc;

public:
  ArrayLiteralExprAST(SourceLocation Loc, std::vector<std::unique_ptr<ExprAST>> Elements)
      : Elements(std::move(Elements)), Loc(Loc) {}

  const SourceLocation &getLoc() const { return Loc; }
  const std::vector<std::unique_ptr<ExprAST>> &getElements() const { return Elements; }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitArrayLiteral(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    std::vector<std::unique_ptr<ExprAST>> ClonedElements;
    for (const auto &E : Elements)
      ClonedElements.push_back(CloneExprAST(E.get()));
    auto Cloned = std::make_unique<ArrayLiteralExprAST>(Loc, std::move(ClonedElements));
    return Cloned;
  }
};

// Array element access: arr[index]
class ArrayAccessExprAST : public ExprAST {
  std::unique_ptr<ExprAST> Base;
  std::unique_ptr<ExprAST> Index;
  SourceLocation Loc;

public:
  ArrayAccessExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Base,
                     std::unique_ptr<ExprAST> Index)
      : Base(std::move(Base)), Index(std::move(Index)), Loc(Loc) {}

  const SourceLocation &getLoc() const { return Loc; }
  const ExprAST *getBase() const { return Base.get(); }
  const ExprAST *getIndex() const { return Index.get(); }



  llvm::Value *codegen() override;
  llvm::Value *codegenLValue() override;
  void accept(ASTVisitor &V) override { V.visitArrayAccess(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<ArrayAccessExprAST>(Loc, CloneExprAST(Base.get()),
                                                CloneExprAST(Index.get()));
  }
};

// Range slicing: `arr[start..end]`, `arr[start..]`, `arr[..end]`, `arr[..]`.
// A view, not a copy: the result is a `T[]` slice into the base array's own
// storage (the same `{ ptr, i64 }` a `T[]` parameter receives). `end` is
// exclusive, as in `0..n`; a negative bound counts from the end, as in
// `arr[-1]`. Its own node rather than an ArrayAccessExprAST flag because
// every pass treats an ArrayAccessExprAST as ONE element -- an lvalue slot,
// a bounds-checked index, an `operator[]` site -- and a slice is none of
// those.
class SliceExprAST : public ExprAST {
  std::unique_ptr<ExprAST> Base;
  std::unique_ptr<ExprAST> Start; ///< null when omitted (`arr[..e]`) = 0
  std::unique_ptr<ExprAST> End;   ///< null when omitted (`arr[s..]`) = length
  SourceLocation Loc;             ///< the '[' token

public:
  SliceExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Base,
               std::unique_ptr<ExprAST> Start, std::unique_ptr<ExprAST> End)
      : Base(std::move(Base)), Start(std::move(Start)), End(std::move(End)),
        Loc(Loc) {}

  const SourceLocation &getLoc() const { return Loc; }
  const ExprAST *getBase() const { return Base.get(); }
  const ExprAST *getStart() const { return Start.get(); }
  const ExprAST *getEnd() const { return End.get(); }

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitSlice(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    return std::make_unique<SliceExprAST>(Loc, CloneExprAST(Base.get()),
                                          CloneExprAST(Start.get()),
                                          CloneExprAST(End.get()));
  }
};

// list method call: nums.push(val)  /  nums.pop()  /  nums.length
// Note: list<T> *declaration* is now a plain VarDeclExprAST with a
// GenericType("list", [elemType]) — no separate ListDeclExprAST needed.
class MethodCallExprAST : public ExprAST {
  std::unique_ptr<ExprAST> Base;
  std::string Method;
  std::vector<std::unique_ptr<ExprAST>> Args;
  SourceLocation Loc;      ///< location of the '.' token
  SourceLocation NameLoc;  ///< location of the method name token itself -- see issue #230

public:
  MethodCallExprAST(SourceLocation Loc, std::unique_ptr<ExprAST> Base,
                    std::string Method, SourceLocation NameLoc,
                    std::vector<std::unique_ptr<ExprAST>> Args = {})
      : Base(std::move(Base)), Method(std::move(Method)), Args(std::move(Args)),
        Loc(Loc), NameLoc(NameLoc) {}

  // Where each argument and the ')' are written (SL-7), as FuncCallExprAST.
  CallArgSpans ArgSpans;

  const SourceLocation &getLoc() const { return Loc; }
  const SourceLocation &getNameLoc() const { return NameLoc; }
  const ExprAST *getBase() const { return Base.get(); }
  const std::string &getMethod() const { return Method; }
  const std::vector<std::unique_ptr<ExprAST>> &getArgs() const { return Args; }


  // How this call lowers, decided by TypeChecker::visitMethodCall() and kept
  // in the SemanticModel by node id (F-S3); a clone starts with none of it.






  /// LG-2: `obj.method::<T>(...)` -- type arguments written for a generic
  /// function called through UFCS. Empty for every other method call.
  std::vector<TurfTypePtr> TypeArgs;

  llvm::Value *codegen() override;
  void accept(ASTVisitor &V) override { V.visitMethodCall(*this); }
  std::unique_ptr<ExprAST> clone() const override {
    auto Cloned = std::make_unique<MethodCallExprAST>(
        Loc, CloneExprAST(Base.get()), Method, NameLoc, CloneExprList(Args));
    Cloned->TypeArgs = TypeArgs;
    Cloned->ArgSpans = ArgSpans;
    return Cloned;
    // What the passes decided is not copied: a clone's model entries are
    // its own, made when it is resolved and checked.
  }

private:
};

#endif
