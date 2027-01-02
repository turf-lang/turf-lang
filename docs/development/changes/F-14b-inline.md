# F-14b — Enum payloads stored inline

The storage of an `enum` whose variants have fields (TDP-2-012, `FREEZE.md`
F-ENUM-1). Issue #414.

| | |
|---|---|
| **Status** | landed |
| **Dates** | 2026-12-26 |
| **Line** | 2.5.0 |
| **Depends on** | #405 (F-14b) |

## Why

A value that is a pointer to a GC block allocates each time a variant with
fields is built. The struct with a tag that such an enum replaces does not.

## Layout

`enumLayout()` in `CodegenCore.cpp` decides it once per enum, from the
declaration alone:

- **Inline**, `{ i64 variant, slots... }`. A number of up to eight bytes takes an
  `i64` slot, a pointer a `ptr` slot, anything else a slot of its own type.
  Variants share slots of the same kind and leave the ones they do not use zero.
  A word is therefore never a pointer in one variant and a number in another,
  and the type's one `TurfTypeDesc` bitmap is exact. The runtime is unchanged.
- **On the GC heap**, a pointer to `{ i64 variant, fields... }`, for an enum that
  contains itself: directly, or through a struct, a sized array or another enum
  (`holdsEnum()`). A `List` of it, a reference or a pointer does not count.

The zero value is the first variant with default fields in both. A local array
whose elements hold an inline enum is filled with defaults when that variant
holds a `string` (`typeHoldsString()`, `CodegenArray.cpp`), as for a struct.

Patterns, `hash_of` and construction reach a field through `CodegenEnumBlock()`,
`CodegenEnumIs()` and `CodegenEnumField()`, which know both layouts.

## Measured

`-O2`, medians of 5 runs, against a hand-written struct and tag, same output:

| Case | On the heap | Inline | Struct |
|---|---|---|---|
| Build 50M values and drop them | 3.392 s | 0.044 s | 0.031 s |
| Fill a 1M-element list, 10 times | 2.009 s, 240 MB | 0.115 s, 60 MB | 0.113 s, 60 MB |
| Build 1M, then read them 100 times | 0.465 s, 78 MB | 0.190 s, 25 MB | 0.187 s, 25 MB |

A recursive enum (build and sum a tree of 1M nodes, 10 times, median of 3 runs)
takes 2.90 s; the same tree made of structs and `heap(...)` takes 2.87 s.
About 60% of that is the collector placing and finding blocks (`pidx_place`,
`gc_find_containing`, `gcblock_cmp`) and marking them; no enum code shows in the
profile besides the walk itself. Making it faster is collector work (RT-1, 2.6.0).

## Limits

- A payload still cannot hold a reference to a local (E086), inline or not.
- Slots are not packed: a `bool` field takes eight bytes.
