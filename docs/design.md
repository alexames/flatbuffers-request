# Design notes

## Overview

`flatbuffers-request` has two halves:

1. **Parse** ([src/FlatbufferRequestParse.cpp](../src/FlatbufferRequestParse.cpp)) —
   turns request text into a serialized `Request` flatbuffer (schema in
   [schemas/fbrequest/FlatbufferRequest.fbs](../schemas/fbrequest/FlatbufferRequest.fbs)).
   Each operation stores an **offset path** (a `[uint32]` vector of vtable
   offsets / vector indices / union discriminants) plus, for `put`, a
   payload: a flatbuffer of the table it writes for a table, a union member
   or an element of a vector of tables, and a flexbuffer for anything else
   (a whole vector of tables as a flexbuffer list of such flatbuffers).
   Which it is follows from what the path names in the target schema, so the
   `Request` schema gives the payload no `flexbuffer` or `nested_flatbuffer`
   attribute: its generated verifier, `fbrequest::wire::VerifyRequestBuffer`,
   checks the payload only as bytes, and passes every request the parser
   writes. The apply verifies each payload as its path's kind before reading
   it.

2. **Apply** ([src/FlatbufferRequestApply.cpp](../src/FlatbufferRequestApply.cpp)) —
   walks the target reflection schema and rebuilds the buffer, copying every
   field that is unchanged and substituting the field named by the offset path.
   Everything the path does not reach is copied by the library's own
   reflection-driven copy ([src/TableCopy.cpp](../src/TableCopy.cpp), sharing its layout rules with [verification](../src/Verification.cpp)); see
   [Copying what a request does not edit](#copying-what-a-request-does-not-edit).

Splitting parse from apply means a request can be serialized, logged, sent over
a wire, or replayed — apply is a pure function of `(schema, source, request)`.

## Serialized storage

Request::fromBytes owns a verified request and accepts a moved byte vector.
RequestView::fromBytes borrows aligned storage. Keep those bytes unchanged
and alive while using the view. Both check the wire envelope and operation
tag. Application checks the paths and payloads against the chosen schema.

[Indexed insertion](insertion.md) uses a separate operation tag to shift
vector elements. Existing operation numbers and request envelopes are
unchanged. Only send insertions to readers that support tag 4.

## Resolving paths

`SchemaPath.cpp` walks named segments and numeric offsets with the same
traversal rules. A resolved path retains the destination and any restrictions
inherited from ancestors. Typed construction can check permission for the
chosen operation without repeating the lookup. A readable index can still
exceed the growth allowed for a put.

During application, the classifier and editor still descend through the
current document. Stored values, active union members and vector indices
can change after each patch child. Terminal schema metadata alone cannot
identify those values.

## Applying a request

Plan.cpp checks operation shape, resolves stored values and classifies edits
before the caller's builder is touched. ApplyPut.cpp and ApplyDelete.cpp
write individual operations. ApplyPatch.cpp executes ordered updates and
can batch scalar puts, edit a child locally, reuse stored scalars, write a
final put or delete directly, or remove a scalar slice. Private sequential
mode bypasses these shortcuts, including in nested patches. A checked patch
that makes a table too wide is repeated in that mode to find the operation.
ApplyInternal.hpp is private to these implementations. The installed API
remains in the fbrequest headers.

## Reporting what was written

Apply resolves a request's path against the schema and the source, and checks
its payload against the type it is written as, before it builds anything into
the caller's builder, and answers `Applied`, `NotStored` or `Refused`
(`tryApplyRequest`). Only an `Applied` request builds into the caller's
builder, so a request that would change nothing leaves it as it was, and the
caller can tell a delete of something absent (`NotStored`, which an idempotent
caller treats as success) from a request no buffer could serve (`Refused`).
The split follows what each half can know: the parser refuses what the schema
alone decides -- a struct's members, an array's length -- and the apply
decides what depends on the buffer.

A hand-built request can hold what the parser never writes, so the apply
first checks, once, the shape the schema alone decides: every operation is
present and of a declared type, carries its path, a put its payload, a patch
its operations with a type for each, and every patch stops at a table or a
struct a put could reach. The classify pass then resolves each put's and
delete's path against the buffer, and decides there, once, how far a request
may grow vectors: the caller's builder, counted as it is on entry, and every
vector the request grows or builds whole -- a vector grown inside an element
of another, a whole vector counted at its payload's strings and tables once
per element -- take at most half of what a flatbuffer holds together. A put
in a patch counts, besides, the whole table the operations before it built,
so the vectors several puts grow are bounded together. The builders grow every vector a request
classified `Applied` grows, however much of the rest of the table they build
first, so `Applied` always means the edit was made. The rest of the table is
copied beside the vectors without a bound of its own: a source near what a
flatbuffer holds, or one sharing a table between many offsets, can still
build past it.

## Replay across schema revisions

A raw Request contains offsets without type identity. Replay it only against
a schema with matching field offsets, types and union tags. For persistent
logs, bindSchema wraps those bytes with the application-owned schema version
in an FBRQ envelope. Increment that version whenever the interpretation of
a path or payload changes. readBound verifies the envelope, checks the
expected identifier and returns a view into the original storage. Raw and
bound readers are distinct. This detects accidental mismatches and does not
authenticate the sender. Keep existing raw logs with their original schema.

## Selecting a document root

Keep one declared root table per binary reflection schema. Defer a runtime
root override. A path and a verified document currently identify their
root by schema instance. Changing only the root used by the editor would
let a path verified for one table write a different field at the same
vtable offset. Two tables can even have identical layouts.

For applications with multiple standalone tables, share the definitions
and give each document type a small schema file.

```fbs
// types.fbs
namespace app;
table Player { score:int; }
table Game { turn:int; }
```

```fbs
// player.fbs
include "types.fbs";
root_type app.Player;
file_identifier "PLAY";
```

```fbs
// game.fbs
include "types.fbs";
root_type app.Game;
file_identifier "GAME";
```

Run `flatc -b --schema player.fbs game.fbs`. Load the appropriate
`.bfbs` with `SchemaBuffer::fromBytes`. A rootless collection of definitions
cannot serve as a document schema. Use the same instance for parsing,
path resolution, inspection, patch construction, verification, editing and
copying. A patch scope selects a nested value within that document.

Choose the schema from trusted application context. Structural verification
alone cannot distinguish these two examples. When the input format requires
a file identifier, check it separately before editing. Finishing an edit or
buffer copy emits the declared identifier. Give each root its own versioned
replay identity, such as `app.Player/1` and `app.Game/1`. Raw offset
requests cannot detect the wrong root.

Reconsider a runtime selector if applications must consume a single
rootless artifact. It would need a shared context binding the schema,
root and output identifier across all the operations above. Resolve the
root by qualified name in that schema, reject unknown tables, structs
and foreign descriptors, and compare paths and verified views by both
schema and root. An alternate root would require an explicit identifier
policy and a separate replay identity. Existing schema-only calls would
continue to use the declared root.

## Why offset paths, not field names

The parsed `Request` records numeric vtable offsets rather than field names, so
apply never re-parses identifiers and the request is a compact binary. The
schema is still required at apply time (to know field types and rebuild the
table), but path resolution is a cheap integer walk.

## Structs and arrays

A struct is stored inline in whatever holds it, with no vtable and no offset of
its own, so its members are all always present and the whole of it is rewritten
whenever any part is. Apply therefore builds a struct as a byte **image** — the
stored bytes where the buffer has them, zeroes where it does not — writes the
payload into that image, and pushes it inline.

- **`put` reaches a struct member** (`put scalars.i8 7`), a whole struct
  (`put scalars {...}`, a map naming any subset of members, the rest keeping
  what they had), and a struct the buffer does not store yet (the unnamed
  members start from zero).
- **`delete` of a struct member is refused**: a struct has no way to record
  that a member is absent, so there is nothing for a delete to do.
- **Fixed-size arrays of scalars** inside a struct take a put by element
  (`put scalars.i32_array[3] 9`) or whole (`put scalars.i32_array [7, 8]`,
  leaving the elements the payload does not reach). An array cannot grow or
  shrink, so a payload longer than `N` is refused.
- **A struct put writes what its payload names, or is refused.** Each
  declared member may appear at most once, including in nested maps. A map
  naming no member (`put scalars {}`), or naming any member the struct does
  not declare (`put scalars {"i8": 1, "zzz": 2}`), an empty array, an array
  longer than its length, and any of these as the value of a member a map
  names (`put nested {"inner": {}, "tail": 77}`), are refused rather than
  written in part or not at all. So is a member whose value is of the wrong
  kind: a non-map for a nested struct, a non-array for an array, a string,
  map or array for a scalar. The parser decides all of this from the schema
  alone; the apply refuses a hand-built request carrying one.

### Vectors of structs

A vector of structs holds its elements inline too, each the struct's bytes at
its size, with no offset per element. Apply rebuilds the whole vector around
the element a request writes, at the struct's alignment or what the field's
`force_align` asks, the element built as an image as a struct field is:

- **A member of an element** (`put struct_vector[1].i8 5`, through nested
  structs and into an array, `put holder_vector[1].inner.arr[2] 7`) is
  written into the stored element's image, as a struct field's member is.
- **An element by map** (`put struct_vector[1] {"i8": 5}`) writes the members
  the map names, and the rest of the element keeps what it stores. An empty
  map names the element alone, which a struct field's map does not:
  `put struct_vector[n] {}`, with `n` the vector's length, appends a zeroed
  element, and it is how a vector the buffer does not store is started
  element by element. On an element the vector stores it changes nothing,
  and is applied, as a put of the value a field holds is.
- **An index past the end** grows the vector to reach it, as every vector
  does, with the elements between zeroed: a struct the buffer does not store
  reads as zeroes. A vector grows, and a whole put builds one, only as far
  as the struct's size per element lets it fit in a flatbuffer.
- **The vector whole** (`put struct_vector [{...}, ...]`) replaces every
  element, so there is no stored element for a member the value leaves out to
  keep: each element names every member exactly once, a nested struct every
  member of its own, and a fixed-length array every element. A member
  missing, undeclared or named twice is refused rather than written as zero.
  `[]` stores the vector empty.
- **A `patch` of an element** (`patch struct_vector[1] { put i8 5 ; put i16 6 }`)
  applies its puts to it in turn. A delete inside an element is refused, as
  inside any struct; `delete struct_vector[1]` removes the element, closing
  the gap.

### What a put refuses

A `put` is REFUSED, rather than served wrongly, for:

- an element of an array **of structs** inside a struct
  (`put nested.structs[0].a 2`, `put nested_vector[0].structs [...]`), and a
  `patch` of one. The struct writer computes no stride for one, so no value
  writes such an array, and a whole put of a vector of structs holding one
  takes only `[]`. The members beside the array are written as any member is.
- a whole vector of **unions**, whose element types live in a second vector
  that a JSON array cannot carry.
- a payload of the wrong kind for its field — a string where a number belongs
  (the wire always carries an enum's numeric value: apply would read a name
  as 0, so the text parser replaces a declared name with its value and
  refuses any other string), a
  list or a map where a scalar belongs, or a non-map for a struct -- or out of
  its range: an integer past its width, a finite float past a float32's. See
  [grammar.md](grammar.md#values).

The flexbuffer payloads are read by the library's own value reader rather
than FlatBuffers' flexbuffer parser, which reads a numeral past the signed
64-bit range as 0: a uint64 above 2^63 - 1 would be written as 0, and an
out-of-range value could not be told from a 0 the request spelled.

A struct payload, and each element of a whole vector of structs, is carried
as a **flexbuffer map**, not as a table: a struct cannot be a parser root
type, and apply writes its members by name into the image.

### Payload implementation

`PayloadLexer.cpp` scans identifiers, escaped strings and numeric tokens
without schema access. `PayloadText.cpp` parses maps and lists and tracks
the selected field. It gives `takeNumber` the remaining text and the field
type. `PayloadNumber.cpp` calls the lexer to consume one numeral, converts
it at the destination width and handles enum names, scalar range checks
and stored bytes.

`TableJson.cpp` checks table tokens after union tags determine the field
types. The parser retains its schema and builder across elements.
`PayloadValue.cpp` checks decoded values and lists. `StructPayload.cpp`
validates members and writes partial or complete struct images using
the same scalar rules. Both units use `PayloadList.hpp` for list checks.
Replay requires no text conversion.
The helper headers stay private to the library.

## Coupling to FlatBuffers internals

Apply and parse use FlatBuffers surface that is **not** part of its stable
public API: the `Parser`, its `builder_` / `flex_builder_` members,
`GetFieldT` / `GetFieldI` / `GetFieldS`, `GetTypeSize`, `UnionTypeFieldSuffix`,
and the `reflection::*` generated structs.

Consequences:

- The library must be **compiled against the same FlatBuffers version** its
  generated header was produced with (the generated header's `static_assert`
  enforces this), and the FlatBuffers types in its public API make that a hard
  ABI contract for consumers too.
- A FlatBuffers release that reshuffles those internals can break the build even
  though the request logic is unchanged. Treat a major FlatBuffers bump as a
  reason for a new release here, not a silent rebuild. The tested floor is
  recorded in [vcpkg.json](../vcpkg.json).

Severing this coupling (depending only on the stable reflection API) is possible
but a larger rework; it is intentionally deferred.

## Copying what a request does not edit

A request rebuilds the tables its path steps through and copies every other
field the buffer stores, and a put of a table copies its value into the
buffer the same way. FlatBuffers' own `CopyTable` cannot do either faithfully:
it reads every union member as a table (a struct, a string, NONE or an
undeclared member included), copies a vector of unions as offsets into the
buffer it copies from, reads a string or vector held through a 64-bit offset
through 32 bits, lays out a vector of structs at 4 bytes whatever the struct's
alignment, and aligns no vector past its element. So the library copies with
its own reflection-driven copy, which reads each field as its type declares
it:

- a union member by its discriminant's VALUE, as the table, struct or string
  it holds, in a union field and in each element of a vector of unions;
- a string or vector held through a 64-bit offset through 64 bits, and a
  `vector64`'s 64-bit length. The caller's builder is a 32-bit
  `FlatBufferBuilder`, which has no separate 64-bit region, so the copied
  object is placed where the copy reaches it and referred to through a 64-bit
  offset, as FlatBuffers' own parser writes such a field into its 32-bit
  builder. A buffer under 2 GiB reaches every object either way;
- a vector of structs at the struct's alignment, and a vector at what its
  `force_align`, `nested_flatbuffer` or `flexbuffer` attribute asks. These
  attributes reach a serialized schema only when it is built with
  `flatc --bfbs-builtins`; without them the schema does not say, and a
  vector is aligned to its element. A nested flatbuffer is aligned to the
  widest alignment the schema declares anywhere (a struct's, or a field's
  `force_align`), since the alignment its buffer was built with is not
  recorded.

When the BFBS retains built-in attributes, verification checks each present
`nested_flatbuffer` byte vector against its declared root. The embedded
verifier reads only that vector's bytes. All such roots share the containing
document's depth and table-count limits. Generated verification resets
the budget for each embedded buffer. The shared limits can therefore
reject a document its generated reader accepts. A combined depth above
64 or more than 1,000,000 total table visits gives `InvalidSource` on
input. Embedded alignment is relative to each byte vector's data, so a
nested double can be valid at an address four bytes off an eight-byte
boundary in the outer document. An unresolved root or a present
empty payload fails verification. An absent optional vector is valid.
The vector byte budget counts the embedded bytes once. The editor treats
the contents as bytes for path traversal and key-order checks.

A `flexbuffer` attribute selects the FlexBuffers verifier instead. Each
payload has its own FlexBuffers limits. Without either attribute the
field is an ordinary byte vector and the library cannot check its contents.
Use `flatc --bfbs-builtins` when readers depend on embedded verification.

Some payloads have no layout the schema gives, so no copy of them can come
out as it went in: a union payload stored under NONE or under a member its
union does not declare (which a buffer written with a newer schema may hold),
and a vector of unions whose discriminants do not pair one to one with its
elements. Two more cannot be kept by a copy that rebuilds tables field by
field from the schema: a discriminant stored without the union it names,
which the builders write only beside its value, and a field at a vtable
offset the schema does not declare. A request that would copy any of these
is `Refused` before anything is built. The text parser checks replacement
tables for copy fidelity, including nested tables and list elements, and
reports `InvalidValue` for orphaned tags. Application still checks tables
in requests constructed elsewhere. Indexed puts and inserts also refuse
a nonempty union tag vector without its values, even for a single tag at
the requested index. Empty tags can grow alongside a new values vector.
One that does not copy it -- a delete of the union, the element or a table
holding it, or a put switching the union to another member -- is applied.

A put's table value is verified by the library's own verifier, which reads
the same field kinds the copy does, rather than FlatBuffers' reflection
`Verify`. That one reads a 64-bit offset through 32 bits, asserts in a debug
build on a `vector64`, and looks a union member up by its position among the
union's values. `verifyBuffer` offers the same verifier to a caller, and the
`fbrequest` tool verifies its input with it.

A put that names a field held through a 64-bit offset is written through one
where the field's length is 32 bits (`offset64` strings and vectors, whole).
An element of such a vector, and a `vector64` written whole or by element, are
refused: the rebuilds of a vector read and write their elements through
32-bit accessors.

## Edit budgets

Limits caps input text and wire bytes independently. The operation count
includes patch containers. Depth counts enclosing patch containers and
the full offset path counts indices and member tags as well as fields.
Text parsing caps nesting at 60.

Each checked put limits each new, replaced or grown vector separately to
the smaller of `maxVectorBytes` and `maxOutputBytes`. Count the resulting
element storage, including padding elements, without the length prefix.
Scalars and structs count at their wire stride. References count at the
offset width. Nested vectors in supplied tables each get their own check.
Existing vectors copied unchanged, shortened by deletion or edited without
growth do not consume this allowance. A violation returns `ResourceLimit`
before rebuilding that put. Parsing and payload storage can allocate earlier.

The sum of new vector element bytes across the request also cannot
exceed `maxOutputBytes`. Extending a vector charges only the added
elements. For skipped indices in string, table or union vectors, the
aggregate guard reserves 16 bytes per gap element, including the offset,
empty target and any union tag, even when pooling can reuse a string.
This estimate does not change the per-vector limit.
Replacing a vector or supplying it in a table charges all its
elements. This is a conservative allocation guard, so later deletes
and replacements do not refund earlier allocations. A patch stops before
building the operation that would exceed the limit.

Separately, the internal cumulative growth guard reserves at most half of
FlatBuffers' addressable space for the builder, live patch intermediates and
estimated vector growth along the path. This conservative guard includes
padding costs and whole-vector string or table payloads. It can return
`Refused`. The exact output byte check runs after finishing.

Checked edits, copies and descriptions each have one `maxBuilderBytes`
allowance per call.
It covers FlatBuffers backing capacity and field and vector offset arrays.
The allocator checks each block before growth, including both blocks during
resize and all retained patch intermediates. Releasing a block restores its
allowance. Repeated references consume space each time they are copied.
The budget charges actual allocations. A batch that emits its final
document directly keeps no intermediate documents alive. For example,
repeated deletes of the same root scalar vector index can fit a builder
cap that would refuse rebuilding the document after every delete.
The finished output must still fit `maxOutputBytes`.

Pooled strings can reuse a body, though the builder may temporarily write
another copy while looking for a match. A refusal gives `ResourceLimit`.

The allocator refuses by throwing an internal budget exception through
FlatBuffers' builder code, including `Parser::ParseJson` during table
description. Checked entry points translate budget exceptions to
`ResourceLimit`. Other exceptions, such as
`std::bad_alloc` or ones thrown by a caller's allocator, still propagate.
The library must therefore be built with C++ exceptions enabled, and
`BuilderBudget.hpp` fails to compile otherwise.

`endTable` throws the derived `TableTooWide` before a table reaches 64 KiB of
inline fields. FlatBuffers only asserts this, and its 16-bit positions would
wrap in a release build. The low-level functions promise not to touch the
caller's builder on failure. If the schema declares a table that could be too
wide, they build once in scratch storage first. The final position can change
a table's padding by less than the widest alignment, so the trial leaves that
much room.

For edits and copies, lowering `maxOutputBytes` activates a default limit of eight
times the output cap with a 4 KiB floor. This leaves room for simultaneous
patch buffers, geometric growth and the initial 1 KiB builder blocks.
Set `maxBuilderBytes` explicitly to override this policy, including zero
to prohibit allocation. A shrinking edit can drop a field larger than
either cap. A patch that first copies that field may need a larger capacity
limit. The default `Limits{}` leaves construction capacity unrestricted.

Descriptions use the same automatic rule with `maxDescriptionBytes`
in place of `maxOutputBytes`. The text limit counts the exact formatted
spelling. The builder allowance covers the JSON parser's FlatBuffer
builder, both normalized copies and their offset arrays together.
Either cap can bind first. For example, one empty table shared 995 times
in a vector, with that parent shared 1,000 times, produced 2,994,014
bytes of text on MSVC x64. The 32 MiB automatic allowance under
`Limits::external()` refused the round trip. Raising only
`maxBuilderBytes` to 48 MiB allowed it. Capacity depends on the builder
growth strategy and schema, so no fixed ratio guarantees a fit.

With a capacity limit, `editInto` builds privately and copies verified
bytes to the caller's builder on success. Its allocator and retained
capacity stay under caller control. Final destination storage (including
an owned result), input, parser tokens and other non-builder parser storage,
verifier allocations, description strings, aligned payloads,
struct images, string pool indexes and other bookkeeping are outside this
budget. Bound input sizes and concurrency separately. Use an isolated
worker if you require a hard process memory ceiling.

## Layout

```
include/fbrequest/   public headers (FlatbufferRequest.hpp)
src/                 parsing, planning, reflection, editing and execution
schemas/fbrequest/   the Request schema
test/                GoogleTest suite + vendored reflection matchers
test/matchers/       schema-aware FlatBuffer/Flexbuffer equality matchers
```

The build uses the [`targets`](https://github.com/alexames/targets) CMake helper
library (`flatbuffer_cpp_library`, `cpp_library`, `cpp_test`).

## Copy ownership

Use `copyBuffer` for a finished, owned copy. `tryCopyTable` builds an
unfinished root in a separate caller-owned builder. Both verify the source
and refuse layouts that would drop fields.
