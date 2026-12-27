#ifndef ERRORS_MEMORY_H
#define ERRORS_MEMORY_H

#include "diagnostics/Errors.h"

// Use-after-free error
class UseAfterFreeError : public TurfError {
public:
  UseAfterFreeError(SourceLocation Loc, const std::string &Name)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot use the memory of `" + Colors::CYAN + Name + Colors::BRIGHT_RED + "` after it was freed." + Colors::RESET,
                  "Stop using `" + Name + "` after it is released by `free()` or by a function declared `@ownership(releases: ...)`, or set the pointer to `null` after releasing it.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};
// Double free error
class DoubleFreeError : public TurfError {
public:
  DoubleFreeError(SourceLocation Loc, const std::string &Name)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I found a second free of `" + Colors::CYAN + Name + Colors::BRIGHT_RED + "`." + Colors::RESET,
                  "Release the pointer only once: `free()` and every function declared `@ownership(releases: ...)` release what they are given.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// The "may" halves of the two errors above. The alias pass reports an ERROR
// only when the pointer was released on EVERY path reaching this point; when
// it was released on SOME paths only, whether this is a bug depends on a
// condition the pass cannot evaluate (a `freed` flag, say), so it warns.
class PossibleUseAfterFreeWarning : public TurfWarning {
public:
  PossibleUseAfterFreeWarning(SourceLocation Loc, const std::string &Name)
      : TurfWarning(Loc,
                    TurfWarning::WarningLabel() + "`" + Colors::CYAN + Name +
                        Colors::BRIGHT_YELLOW +
                        "` may already have been freed on some path reaching this use." +
                        Colors::RESET,
                    "Avoid using `" + Name + "` after releasing it. If a condition "
                    "rules that path out, pass `--allow E170` to silence this.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};
class PossibleDoubleFreeWarning : public TurfWarning {
public:
  PossibleDoubleFreeWarning(SourceLocation Loc, const std::string &Name)
      : TurfWarning(Loc,
                    TurfWarning::WarningLabel() + "`" + Colors::CYAN + Name +
                        Colors::BRIGHT_YELLOW +
                        "` may already have been freed on some path reaching this call." +
                        Colors::RESET,
                    "Release `" + Name + "` only once. If a condition rules "
                    "that path out, pass `--allow E171` to silence this.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// LANG-002: NullabilityPass's dereference gate -- a `&?T`-typed variable was
// field-accessed (`p.field`) without first being proven non-null on every
// path reaching this point (a direct `p != null` / `p == null` comparison,
// possibly through `&&`, an early return, or a `while` condition -- see
// NullabilityPass's own doc comment, src/analysis/Analysis.h). Deliberately in
// the MEMORY_ERROR category, alongside UseAfterFreeError/DoubleFreeError
// just above: a missed null check is the same class of mistake (using a
// reference whose validity was never established) as a missed free-state
// check, and both are raised by a CFG dataflow pass running at the same
// point in the pipeline (FuncDefExprAST::codegen(), CodegenFunc.cpp).
class PossibleNullDereferenceError : public TurfError {
public:
  /// What is reached through the reference. A method call dereferences its
  /// receiver exactly as a field read does (`self` is the receiver).
  enum class Member { Field, Method };
  /// Selects the constructor for a base that is not a variable.
  struct NotAVariable {};

  PossibleNullDereferenceError(SourceLocation Loc, const std::string &Name,
                               const std::string &MemberName,
                               Member Kind = Member::Field)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot " + hintVerb(Kind) + " the " +
                      noun(Kind) + " `" + Colors::CYAN + MemberName +
                      Colors::BRIGHT_RED + "` of `" + Colors::CYAN + Name +
                      Colors::BRIGHT_RED + "`, which might be `null` here." +
                      Colors::RESET,
                  "Add a null check first, for example `if " + Name +
                      " != null { ... }`, and " + hintVerb(Kind) + " `." +
                      MemberName + (Kind == Member::Method ? "()" : "") +
                      "` only inside it.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }

  /// Selects the constructor for a collection a `for` goes through.
  struct Iterated {};
  /// `for x in l` with `l` a `&?List<T>`. @p Name is empty for a value that is
  /// neither a variable nor a field path.
  PossibleNullDereferenceError(SourceLocation Loc, Iterated, const std::string &Name,
                               const std::string &TypeName)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot loop over " + (Name.empty() ? "this `" : "`") +
                      Colors::CYAN + (Name.empty() ? TypeName : Name) + Colors::BRIGHT_RED +
                      "`, which might be `null`" + (Name.empty() ? "." : " here.") +
                      Colors::RESET,
                  Name.empty() ? "Store it in a variable and check that: `mut r: " + TypeName +
                                     " = ...; if r != null { for x in r { ... } }`."
                               : "Add a null check first, for example `if " + Name +
                                     " != null { ... }`, and loop only inside it.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }

  /// A `&?T` value that is neither a variable nor a field path: `get().val`,
  /// `list[i].val`. Only a variable or a field path compared with `null` is
  /// ever narrowed (NullabilityPass, AN-4), so no check written around such
  /// an expression can prove it; the fix is always to name the value first.
  PossibleNullDereferenceError(SourceLocation Loc, NotAVariable,
                               const std::string &TypeName,
                               const std::string &MemberName,
                               Member Kind = Member::Field)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot " + hintVerb(Kind) + " the " +
                      noun(Kind) + " `" + Colors::CYAN + MemberName +
                      Colors::BRIGHT_RED + "` of this `" + Colors::CYAN +
                      TypeName + Colors::BRIGHT_RED +
                      "`, which might be `null`." + Colors::RESET,
                  "Store it in a variable and check that, because a null check "
                  "works only on a variable or a field (`a.next`): `mut r: " + TypeName +
                      " = ...; if r != null { ... r." + MemberName +
                      (Kind == Member::Method ? "()" : "") + " ... }`.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }

private:
  static const char *verb(Member K) {
    return K == Member::Method ? "calling" : "accessing";
  }
  static const char *noun(Member K) {
    return K == Member::Method ? "method" : "field";
  }
  static const char *hintVerb(Member K) {
    return K == Member::Method ? "call" : "access";
  }
};

// LANG-002: the companion check for the explicit `p to &T` narrowing cast
// (the only way to convert a `&?T` value into a `&T`-typed one -- see
// TurfNullableReferenceType's own doc comment, Types.h, for why this is
// never granted implicitly). Syntactically this cast is always legal (both
// sides are pointer-shaped, neither is a raw pointer, so it needs no
// `unsafe`) -- ITS soundness is exactly the same "proven non-null on this
// path" question the dereference gate above answers, just applied to a
// cast expression instead of a field access, so NullabilityPass checks both
// with the same dataflow state.
class UnnarrowedNullableCastError : public TurfError {
public:
  /// Selects the constructor for an operand that is not a variable.
  struct NotAVariable {};

  /// @p CopyOut: the cast copies the value out (`r to T`) rather than making
  /// a `&T`; the message says which.
  /// @p DestName: the type written after `to`, shown in the hint's example.
  UnnarrowedNullableCastError(SourceLocation Loc, const std::string &Name,
                              bool CopyOut = false, const std::string &DestName = "")
      : TurfError(Loc,
                  Colors::BRIGHT_RED +
                      (CopyOut ? "I cannot copy `" + Colors::CYAN + Name +
                                     Colors::BRIGHT_RED + "` out here"
                               : "I cannot cast `" + Colors::CYAN + Name +
                                     Colors::BRIGHT_RED + "` to a non-null reference here") +
                      ", because it might be `null`." + Colors::RESET,
                  "Narrow it first with a direct null check, for example `if " +
                      Name + " != null { ... " + Name +
                      " to " + (DestName.empty() ? (CopyOut ? "T" : "&T") : DestName) +
                      " ... }`, so the cast runs only where it is "
                      "known to be safe.") {
    Category_ = SLM::ErrorCategory::TYPE_MISMATCH;
  }

  /// AN-4: a `&?T` variable or field path used as a `&T` without a cast.
  enum class Use {
    /// Passed, returned or stored as a `&T` where it is not proven non-null.
    Converted,
    /// Inside a `defer`: it runs at the scope's exits, where no check made
    /// before them is known to hold.
    Deferred
  };
  /// @p DestName spells the non-null type (`&Node`) for the hint; empty when not known.
  UnnarrowedNullableCastError(SourceLocation Loc, const std::string &Name, Use U,
                              const std::string &DestName = "")
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot use `" + Colors::CYAN + Name +
                      Colors::BRIGHT_RED + "` as a non-null reference " +
                      (U == Use::Deferred ? "in a `defer`" : "here") +
                      ", because it might be `null`." + Colors::RESET,
                  U == Use::Deferred
                      ? "Check it inside the deferred statement and cast there: `defer if " +
                            Name + " != null { ... " + Name + " to " +
                            (DestName.empty() ? std::string("&T") : DestName) + " ... }`."
                      : "Check it first, `if " + Name + " != null { ... }`, and use it inside." +
                            std::string(Name.find('.') != std::string::npos
                                            ? " A check on a field holds until the next call or "
                                              "the next write to a field of that name."
                                            : " A check on a variable holds until the variable "
                                              "is assigned again.")) {
    Category_ = SLM::ErrorCategory::TYPE_MISMATCH;
  }

  /// `(get() to &Node)`: the operand is neither a variable nor a field path,
  /// so nothing can have narrowed it (see PossibleNullDereferenceError's
  /// second constructor).
  UnnarrowedNullableCastError(SourceLocation Loc, NotAVariable,
                              const std::string &TypeName, bool CopyOut = false)
      : TurfError(Loc,
                  Colors::BRIGHT_RED +
                      (CopyOut ? "I cannot copy this `" + Colors::CYAN +
                                     TypeName + Colors::BRIGHT_RED + "` out"
                               : "I cannot cast this `" + Colors::CYAN + TypeName +
                                     Colors::BRIGHT_RED + "` to a non-null reference") +
                      ", because it might be `null`." + Colors::RESET,
                  "Store it in a variable, check it, and cast inside the "
                  "check, because a null check works only on a variable or a field (`a.next`): "
                  "`mut r: " + TypeName + " = ...; if r != null { ... r to " +
                      nonNullOf(TypeName, CopyOut) + " ... }`.") {
    Category_ = SLM::ErrorCategory::TYPE_MISMATCH;
  }

private:
  // `&?Node` -> `&Node` (a non-null reference) or `Node` (a copy).
  static std::string nonNullOf(const std::string &Nullable, bool CopyOut) {
    const std::string Inner = Nullable.rfind("&?", 0) == 0 ? Nullable.substr(2) : Nullable;
    return CopyOut ? Inner : "&" + Inner;
  }
};
// `recover as err run { ... }` on a call whose only possible failure(s) are
// bare-form error types (`error Name;`, sugar for a single, informationless
// DEFAULT variant) -- errors_and_recover.md explicitly calls this out as a
// diagnostic error: a bare error carries nothing to discriminate on, so
// binding `err` to compare it against anything is pointless. Determined by scanning the
// callee's own `return` statements for which declared error types it can
// actually produce (Resolver::CollectReturnedErrorTypeNames).
// FDN-002 (docs/development/ROADMAP_v2.0.0.md; FREEZE.md §6.13, F-MEM-5):
// EscapePass's one diagnostic -- raised at each of the five sinks
// (EscapePass's own doc comment, Analysis.h) when the value flowing in has
// been POSITIVELY proven Stack-provenance (points into the current
// function's own frame). `SinkDescription` names the specific sink in the
// message ("returned", "stored into a field that outlives this function",
// "pushed into a collection", "boxed with heap()") so the same class covers
// every sink without a diagnostic subclass per sink -- mirrors how
// UseAfterFreeError/DoubleFreeError just above share one MEMORY_ERROR
// category for the same class of mistake (using a reference whose validity
// this function cannot vouch for past its own return).
class DanglingReferenceEscapeError : public TurfError {
public:
  DanglingReferenceEscapeError(SourceLocation Loc,
                               const std::string &SinkDescription)
      : TurfError(Loc,
                  Colors::BRIGHT_RED +
                      "I cannot let a reference into this function's own "
                      "local storage be " + Colors::CYAN + SinkDescription +
                      Colors::BRIGHT_RED +
                      ", because it would dangle when this function returns."
                      + Colors::RESET,
                  "Copy it onto the GC heap first with `heap(value)`, which "
                  "gives a reference that outlives this function, or "
                  "return or store a reference you received as a parameter "
                  "instead of a local's.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// ─── F-1 phase 2 (#368): closures ───────────────────────────────────────────

// E198: an assignment, inside a lambda, to a local it captured. The lambda has
// its own copy, made when it was evaluated, so the assignment could change only
// that copy and never the variable it names.
class CapturedVariableAssignmentError : public TurfError {
public:
  CapturedVariableAssignmentError(SourceLocation Loc, const std::string &VarName)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot change `" + Colors::CYAN + VarName +
                      Colors::BRIGHT_RED +
                      "` in this lambda, because the lambda has its own copy of it, "
                      "made when the lambda was created." + Colors::RESET,
                  "To share a value the lambda changes, put it in a struct on the "
                  "heap with `heap(...)` and capture the `&` reference, or return "
                  "the new value from the lambda.") {
    Category_ = SLM::ErrorCategory::DECLARATION;
  }
};

// E199: a lambda capturing a reference into the creating function's own stack
// storage. The environment is on the GC heap and the function value may
// outlive the frame, so the reference would dangle (the F-MEM-5 rule E086
// applies to a field of a longer-lived object).
class StackReferenceCaptureError : public TurfError {
public:
  /// @p IsView: the capture is a `T[]` slice, whose array may be on the
  /// stack of any function the lambda outlives (a slice is never stored,
  /// E140).
  StackReferenceCaptureError(SourceLocation Loc, const std::string &VarName,
                             bool IsView = false)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot let this lambda capture `" + Colors::CYAN +
                      VarName + Colors::BRIGHT_RED +
                      (IsView ? "`, because it is a view of an array that may be in a "
                                "function's local storage, and the lambda can outlive "
                                "that function."
                              : "`, because it refers to this function's own local "
                                "storage, and the lambda can outlive this function.") +
                      Colors::RESET,
                  IsView ? "Copy the elements the lambda needs into a `List` and capture "
                           "that, or pass the array to the lambda as an argument."
                         : "Copy the value onto the GC heap with `heap(value)` and capture "
                           "that reference, or capture the value itself instead of a "
                           "reference to it.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// E200: a lambda that captures, passed where C expects a function pointer
// (FREEZE F-FN-3): C calls one code pointer and has nowhere to pass the
// environment.
class CapturingLambdaToCError : public TurfError {
public:
  CapturingLambdaToCError(SourceLocation Loc, const std::string &CalleeName,
                          const std::string &Captured)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot pass this lambda to the C function `" +
                      Colors::CYAN + CalleeName + Colors::BRIGHT_RED +
                      "`, because it captures `" + Captured +
                      "`, and C calls a function pointer with no place for "
                      "captured values." + Colors::RESET,
                  "Pass a named function or a lambda that uses only its own "
                  "parameters, and hand the C function what it needs through "
                  "its own arguments.") {
    Category_ = SLM::ErrorCategory::TYPE_MISMATCH;
  }
};

class BareErrorAsBindingError : public TurfError {
public:
  BareErrorAsBindingError(SourceLocation Loc, const std::string &BoundName)
      : TurfError(Loc,
                  Colors::BRIGHT_RED + "I cannot use `recover as " + Colors::CYAN + BoundName +
                      Colors::BRIGHT_RED +
                      " run` here, because every error this call can "
                      "fail with is a bare `error Name;` declaration." +
                      Colors::RESET,
                  "Use `recover run { ... }` or `recover produce value` "
                  "instead, since they do not inspect which error happened. A "
                  "bare error type carries no information to discriminate "
                  "on.") {
    Category_ = SLM::ErrorCategory::CONTROL_FLOW;
  }
};

// ─── AN-1 (TDP-2-007, issue #349): checks on `unsafe` code ─────────────────
// Warnings, each starting at `allow`; B-1 decides which become errors in 3.0.

// E188: a dereference (field, index, method) through a raw-pointer variable
// that is not proven non-null on every path (NullabilityPass).
class RawPointerMaybeNullWarning : public TurfWarning {
public:
  RawPointerMaybeNullWarning(SourceLocation Loc, const std::string &Var)
      : TurfWarning(Loc,
                    "`" + Var + "` is a raw pointer that may be null here, and "
                    "this reads or writes through it.",
                    "Test it first (`if " + Var + " != null { ... }`), or use a "
                    "`&T`, which is never null.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// E189: freeing memory this function provably did not get from an
// allocation: the address of a variable, or a number made into a pointer.
class FreeOfNonHeapPointerWarning : public TurfWarning {
public:
  FreeOfNonHeapPointerWarning(SourceLocation Loc, const std::string &What)
      : TurfWarning(Loc,
                    "This frees " + What + ", which did not come from an "
                    "allocation: freeing it corrupts memory.",
                    "Free only what `mem::alloc` (or another allocating "
                    "function) returned; the address of a variable is freed "
                    "when its function returns.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// E190: a write through a pointer made from an `immut` array.
class WriteThroughImmutableArrayWarning : public TurfWarning {
public:
  WriteThroughImmutableArrayWarning(SourceLocation Loc, const std::string &Var,
                                    const std::string &Array)
      : TurfWarning(Loc,
                    "This writes through `" + Var + "`, which points into `" +
                    Array + "`, an `immut` array: the write changes a value "
                    "declared never to change.",
                    "Declare `" + Array + "` with `mut`, or copy it into a "
                    "`mut` array and point into that.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// E191: indexing a raw pointer with an index not proven within a known,
// non-negative range (ValueRangePass).
class UncheckedPointerIndexWarning : public TurfWarning {
public:
  UncheckedPointerIndexWarning(SourceLocation Loc, const std::string &Var)
      : TurfWarning(Loc,
                    "This indexes the raw pointer `" + Var + "` with an index "
                    "the compiler cannot bound: nothing checks that it stays "
                    "inside the memory `" + Var + "` points to.",
                    "Keep the index in a range the code makes visible (a loop "
                    "`for i in 0..N`, or a test `if i >= 0 && i < N`), or use an "
                    "array, whose index is checked.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// E192: an integer converted to a pointer or a reference.
class IntToPointerCastWarning : public TurfWarning {
public:
  IntToPointerCastWarning(SourceLocation Loc, const std::string &Dest)
      : TurfWarning(Loc,
                    "This converts an integer to `" + Dest + "`: the compiler "
                    "cannot know what, if anything, is at that address.",
                    "Get the pointer from what it points to (`&x`, an "
                    "allocation), or write `null` for no address.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// E193: an `unsafe { }` block in which nothing needs it.
class UnneededUnsafeBlockWarning : public TurfWarning {
public:
  explicit UnneededUnsafeBlockWarning(SourceLocation Loc)
      : TurfWarning(Loc,
                    "Nothing in this `unsafe { }` block needs it: it holds no "
                    "raw-pointer declaration, cast or dereference.",
                    "Remove the `unsafe { }` and keep its statements, so the "
                    "unsafe blocks that remain mark the code that needs care. "
                    "To silence this on purpose, pass `--allow E193`.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

// E194: an `unsafe { }` block with more statements than LargeUnsafeLimit.
class LargeUnsafeBlockWarning : public TurfWarning {
public:
  static constexpr int LargeUnsafeLimit = 40;
  LargeUnsafeBlockWarning(SourceLocation Loc, int Statements)
      : TurfWarning(Loc,
                    "This `unsafe { }` block holds " + std::to_string(Statements) +
                    " statements (more than " + std::to_string(LargeUnsafeLimit) +
                    "): the code that needs care is hard to find in it.",
                    "Keep only the raw-pointer operations inside `unsafe { }`, "
                    "and move the rest out, or into a function. To silence "
                    "this on purpose, pass `--allow E194`.") {
    Category_ = SLM::ErrorCategory::MEMORY_ERROR;
  }
};

#endif
