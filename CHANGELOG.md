# Changelog

All notable changes to this project are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project
adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.9.0] - 2026-12-30

### Changed

- Build with Targets 0.16.1. CTest registers each GoogleTest case once with
  CMake 3.31.0, too.
- The installed package includes the license, in `share/FlatbuffersRequest`.

## [0.8.0] - 2026-12-23

### Added

- `get` returns the contents of tables, structs, vectors and fixed arrays.
  `Object` and `Sequence` are now views with `get` members for reading
  fields, relative paths and elements. `DocumentView::root()` gives the root
  table. See [the API guide](docs/api.md#read-tables-structs-and-vectors).

- `diff(before, after)` builds a request that turns one document into another
  of the same schema. Vectors are edited by element where that is smaller.
  See [the API guide](docs/api.md#diffing-two-documents).

- `fbrequest --diff BEFORE AFTER` writes the request that turns one document
  into another, as text or as a bound envelope with `--bind`. See
  [the CLI guide](docs/cli.md#compare-two-documents).

- `copyBuffer(object)` copies any table into its own finished buffer.

### Changed

- **Breaking:** `fbrequest --get` prints the contents of tables, structs,
  vectors and arrays as JSON. It previously printed `{"object":"Type"}` or
  `{"size":N}`. Reading a vector of unions also prints `activeMembers`.
  `--max-description-bytes` now also limits `--get` output.

- `Object` and `Sequence` can no longer be constructed by callers. Their
  `definition` and `size` members are unchanged.

### Fixed

- Request text and `describe` accept table values in schemas that contain a
  `vector64` of structs. They previously rejected every table value, or
  crashed on a value for that field.

- A `vector64` inside a table value keeps its elements. Request text stored
  wrong values unless the elements took a multiple of 8 bytes.

## [0.7.0] - 2026-12-22

### Added

- `validate(schema, request, limits)` checks request paths and payloads
  [without a source document](docs/api.md#validate-a-request-without-a-document)
  or formatting request text.

- `editInPlace` overwrites stored scalars, enums and structs in a mutable
  document without rebuilding it, and returns `false` with the document
  unchanged when the request needs `edit`.
  See [the API guide](docs/api.md#overwrite-stored-scalars-in-place).

- Request text accepts declared enum names, quoted or bare, wherever an
  enum value is written directly: `put color Green`, vector elements and
  struct members. A name is stored as its value. Bit-flag enums take one
  flag name, as in table JSON; combine flags with a numeric mask.

- An optional `Limits` argument to `PatchBuilder(schema, scope, limits)`
  checks operation count, nesting, composed path depth and request bytes
  as patches are built and combined.

- `Value::structure` and `Value::structures` build owned struct updates,
  complete inserted elements and vector replacements from named members.

- `PatchBuilder::put(const Path&, const Value&)` and `PatchBuilder::remove(const Path&)`
  reuse root-relative paths in scoped patches.

- `toString(const Error&)` formats checked errors with the same context
  and operation indices as the CLI.

- Retain a verified request with `Request(view)`. The CLI accepts a
  single text request with `--request-file` or a bound envelope with
  `--replay ID`. Stdin remains available for the document.
  Use `--bind ID` to save an envelope or `--describe ID` to format
  one. Both modes run without a document.

- `describe` limits formatted bytes with `maxDescriptionBytes` and
  table round-trip builders with `maxBuilderBytes`. The CLI accepts
  `--max-description-bytes` with `--describe`.

- Insert one vector element with `insert`, `PatchBuilder::insert` or
  `insert scores[1] 20`. Send [tag 4](docs/insertion.md) only to readers
  that support it. Existing requests remain readable.

- `CopyOptions` selects string pooling and resource limits for both
  `copyBuffer` source forms.

- `Limits::external()` provides opt-in budgets for small external edits.
  See [diagnostics and budgets](docs/api.md#diagnostics-and-budgets).
  The CLI supports `--external-limits` and separate file, document,
  request, builder and binary output caps. `describe` accepts request limits.
  Checked edits and copies take limits through `EditOptions` and
  `CopyOptions`, respectively. Both support `maxBuilderBytes`
  for live builder capacity and offset arrays. A reduced `maxOutputBytes`
  activates an automatic [construction budget](docs/design.md#edit-budgets).

### Removed

- Removed `parseFlatbufferRequest`, `applyRequest`, `copyTable`, `Value::encode()`,
  `Legacy.hpp`, `Request.hpp`, the global `serialized` alias and migration macros.
  Pass a schema reference to `verifyBuffer`. The [migration guide](docs/api.md#migrating-from-06)
  lists replacements. Rebuild C++ callers. Existing operation tags are unchanged.

### Changed

- When a wire path resolves but the operation is forbidden, editing and
  description now report the full relative path. This identifies the
  selected union member or indexed element even if its parent disallows
  the operation.

- **Breaking:** `split`, `Request::fromBytes` and `RequestView::fromBytes`
  return `std::expected<T, Error>` with diagnostics on failure.
  Check the result before borrowing text or request storage.

- **Breaking:** `resolvePath` and `Path::append` return
  `std::expected<Path, Error>`. Append diagnostics are relative to the
  argument. `append("")` reports "empty relative path" at byte zero.
  Failed lookups now build diagnostics, including the failing path when
  available, so unsuccessful probes may allocate.

- The CLI honors explicit false values for `--in-place`, `--ignore-missing`,
  `--get`, `--exists`, `--help`, `--request-file` and `--external-limits`.
  In particular, `--in-place=false` now leaves the input file unchanged.
  Repeated boolean flags give usage status 2 before any files are written.

- `SchemaBuffer::fromBytes` refuses a `.bfbs` whose type or enum indices
  name missing definitions, or whose structs hold non-struct objects or
  contain themselves, with `InvalidSchema`. Such schemas previously passed
  and could be read out of bounds.

- `Limits` now has a dedicated `fbrequest/Limits.hpp` header. Both
  `Parse.hpp` and `Edit.hpp` include it. Include `Parse.hpp` directly
  if you relied on `Edit.hpp` to declare `parse` or `split`.

- Invalid string paths in checked reads and writes now report a shorter
  failing prefix and a segment-specific message. Use `Error::code` for
  control flow.

- With a valid target, `put` and `insert` now report `InvalidValue` for
  a missing value and point to the end of input or the patch delimiter.
  A bare `put` target previously reported `InvalidPath`.

- Typed `put` operations now accept scalar and string spans for whole
  vectors and `Value::table` for a finished replacement table.

- `tokenize` now separates words on tabs, CR and LF as well as spaces.
  A patch opening brace begins the value even when adjacent to a word.
  Editor integrations can use `valueOffset` to preserve the exact suffix.

- Targeting the builder's own scope by string, as in
  `PatchBuilder(s, "a").remove("")`, still returns `InvalidPath`. The message
  changed from "invalid edit path" to "edit must target a descendant of the
  patch scope".

- Both `editInto` forms now return a verified `DocumentView` of the destination.
  `copyBuffer` returns `std::expected<ByteBuffer, Error>` with verification or
  fidelity diagnostics. Its optional last argument is now `CopyOptions`.
  Replace the old pooling boolean with `{.useStringPooling = true}` or
  omit it for the default. Retaining the boolean overload would let
  `{}` select the boolean and bypass `CopyOptions`.

- Replay refuses struct maps naming the same member twice, including
  nested maps in raw and bound requests. Previously a partial edit could
  store the last value and describe the map as text that failed to parse.

- Request limit diagnostics now identify the specific operation count,
  path depth, patch depth or byte limit across parsing, typed patches and replay.

- A malformed FlexBuffers payload in a replayed put can now return
  `InvalidValue` from checked edits. Callers handling `Refused` should
  handle this code too. Low-level `tryApplyRequest` still returns `Refused`.

- The CLI now replaces an in-place file after successfully closing a
  temporary sibling. A symlink destination for `--in-place` or an
  `--output` alias of the input now fails. Pass the target path directly.
  See [in-place replacement](docs/cli.md#in-place-replacement) for metadata
  and hard link behavior.

- Typed and wire integer writes to float32 now round once. Previously,
  conversion through double could change the stored bits. For example,
  `9007199791611905LL` now stores `0x5a000001` instead of `0x5a000000`.
  Request descriptions print the resulting float32 at its own precision.
  For example, `1.1f` formats as `1.1` and `UINT64_MAX` as `1.8446744e+19`.

- Direct float32 writes round decimal text once at the field width.
  Floating fields preserve the sign of `-0` and reject hexadecimal
  integers, consistent with table JSON.

- Table JSON rejects a non-`NONE` union tag without its value or a
  nonempty tag vector without matching values. Text requests now report
  `InvalidValue` during parsing, including nested and listed tables.

- Table JSON now rejects lossy scalar conversions, including quoted
  numbers, out-of-range integers and finite floats that overflow. It
  retains declared enum names, explicit infinities and the sign of NaNs.

- Table JSON now stores every supplied scalar, including defaults and
  `-0.0`. Omitted fields stay absent. This changes serialized bytes and
  `exists` for explicit defaults, which `describe` can now round-trip.
  With `flatc` 25.12.19 the BFBS can lose large `ulong` defaults for
  omitted fields. See [producer checks](docs/api.md#scalar-defaults).

- In table JSON, supply `nested_flatbuffer` and `flexbuffer` as serialized
  byte arrays. Object shorthand is no longer accepted. With `--bfbs-builtins`,
  invalid embedded bytes fail construction. Description preserves the bytes.

- The CLI rejects extra positional arguments with exit status 2 before
  opening any files. Scripts that supplied multiple input files previously
  operated only on the first. Invoke the CLI once per file.

- The CLI now prefixes edit failures on stderr with the error code
  (`fbrequest: <Code>: <message>`) and includes available path and
  patch operation details. Update scripts that parse these messages.

- `ReadResult` adds `activeMember` as a third field. Rebuild consumers
  and update two-element structured bindings to bind all three fields
  or access members by name.

- Read paths can now select string and struct union alternatives and
  descend into struct members. Writes through these selectors are refused.

- `PatchBuilder::append` now accepts deep put paths at construction, like
  `put` and the parser. At application, `tryApplyRequest` returns `Refused`
  without writing if the path exceeds the verifier limit of 64 tables
  including the root. Checked edits report `ResourceLimit`.

- Borrowed results from `get`, `split`, `tokenize`, `RequestView::fromBytes`
  and `readBound` now reject temporary owning containers. For example,
  save `auto bytes = loadBytes();` before calling `get(path, bytes)`.
  This also affects scalar reads. Keep a named `Path` when borrowing its
  text or offsets.

### Fixed

- Adding inline fields past 64 KiB in one table silently corrupted others in
  release builds: the 16-bit field positions wrapped, and the output still
  verified. Edits, copies, table JSON and `describe` now return
  `ResourceLimit` instead. An edit can also fail because of a wide table it
  only copies, since rebuilding can add padding.
  `tryApplyRequest` returns `Refused` and `tryCopyTable` a null offset.

- Verify FlexBuffers in linear time. Request payloads, embedded
  `(flexbuffer)` fields in documents and table payloads, and builder
  output share one verifier. A shared child counts each time it is used
  towards a limit of one map or vector entry per encoded byte, so payloads
  that share wide vectors many times now fail with `InvalidValue`, or fail
  `verifyBuffer` for documents. Keys must end inside the buffer, and the
  key work the verifier would spend is bounded in the same way. Builder
  output with the default flags still verifies, including output sharing
  strings, keys or key vectors. Without shared keys, hundreds of empty
  keys in a row can now fail. The 64-level nesting limit is unchanged.

- `PatchBuilder::append` accepted a child builder over its own
  `maxRequestBytes`, though the child's `finish()` would fail. It now fails
  with `ResourceLimit`.

- Reject malformed FlexBuffers maps with unequal key and value counts.
  Describing them could crash and edits could silently drop values.
  `editInPlace` now returns `InvalidValue` for malformed payloads it decodes,
  including mismatched maps that could previously return `true` and
  undecodable bytes that previously returned `false`.

## [0.6.0] - 2026-12-20

### Added

- Checked edits and faithful copies, diagnostics, typed construction and scoped patches.
- Owning and borrowed requests, lossless token inspection, resolved paths,
  presence queries, optional schema identities and configurable limits.
- Installed consumer example, deterministic replay tests and an optional benchmark.

### Changed

- Generated declarations now use fbrequest::wire. Rebuild downstream C++
  libraries. The umbrella header retains legacy names unless disabled.
- Reject ambiguous tokens, absent required fields and invalid roots.
  Finished copies and CLI output carry the schema file identifier.
- Batch independent root scalar puts and preserve ordered semantics elsewhere.
- Build with Targets 0.15.0. The C++ API requires C++23 including std::expected.

## [0.5.0] - 2026-11-06

An apply now answers whether it made the edit a request names, and builds
nothing where it did not; the parser and the apply refuse what they served
wrongly; and puts and patches reach into vectors of structs.

Breaking changes, each described below:
- The serialized `Request`'s offset paths are `[uint32]`, not `[uint16]`. A
  request serialized by an earlier release does not apply; re-parse its text.
  Code building or reading requests through the generated API reads and
  writes `uint32_t` paths.
- `applyRequest` returns a null offset, building nothing, for a request that
  does not make the edit it names, a delete of something absent included.
  Check it before passing it to `Finish`, or use `tryApplyRequest`. Both are
  `[[nodiscard]]`, and the `fbrequest` tool exits with status 1 for such a
  request.
- The parser refuses requests it accepted: values the library's own JSON
  value reader does not take, or of the wrong kind or out of range for what
  they are written as (see `docs/grammar.md`); struct puts that write
  nothing or drop part of their value; deletes inside a struct; paths that
  do not name what their text says -- union `NONE` members, `_type`
  discriminators, malformed or negative indices, an index into what is not
  a vector or an array or past a fixed-length array's end, a path past a
  whole vector, a patch at a path a put could not take; and text after the
  operation.
- A request that would copy, unedited, what no copy keeps as it was -- a
  union payload with no declared member, a vector of unions whose
  discriminants do not pair with its elements, a discriminant without its
  union, a field the schema does not declare -- is `Refused`.
- `Put.payload` carries no `flexbuffer` attribute, so code generated from the
  installed schema has no `Put::payload_flexbuffer_root()`, and a `Request`
  written as JSON spells its payload as a byte array.

### Added
- `tryApplyRequest`, which answers what applying a request came to as an
  `ApplyOutcome` beside the new root: `Applied`, `NotStored` (a delete names
  something the buffer does not store) or `Refused` (no buffer could serve the
  request). Nothing is built into the caller's builder for an outcome other
  than `Applied`. A patch is all or nothing: it answers `Refused` where any of
  its operations is refused, otherwise `NotStored` where any is.
- `verifyBuffer`, which verifies a buffer against a schema reading each field
  as its type declares it, where FlatBuffers' reflection `Verify` reads a
  string or vector held through a 64-bit offset through 32 bits, asserts in a
  debug build on a `vector64`, and looks a union member up by its position
  among the union's values rather than its value. The `fbrequest` tool
  verifies its input with it.
- Puts and patches on a vector of structs, which were refused. Each rebuilds
  the vector at its struct's alignment, or what `force_align` asks, and
  copies the rest of the table as any edit does:
  - `put struct_vector[1].i8 5` writes one member of an element, through
    nested structs and into one element of a fixed-length array in one
    (`put holder_vector[1].inner.arr[2] 7`). A nested struct or an array in
    the element takes a map or a list, as a struct field's does.
  - `put struct_vector[1] {"i8": 5}` writes the members a map names and
    keeps the rest of the stored element, as a struct field's put does. An
    empty map names the element alone: `put struct_vector[n] {}`, with `n`
    the vector's length, appends a zeroed element, and starts a vector the
    buffer does not store.
  - An index past the end grows the vector to reach it, as every other
    vector grows, the elements between zeroed. A vector grows, and a whole
    put builds one, only as far as its struct's size per element lets it fit
    in a flatbuffer.
  - `put struct_vector [{...}, ...]` replaces every element, starting the
    vector where it is not stored. Each element names every member of its
    struct exactly once: a nested struct by a map of the same form, and a
    fixed-length array of scalars by a list of exactly its length. A member
    missing, undeclared or named twice is refused, since there is no stored
    element for it to keep. `[]` stores the vector empty.
  - `patch struct_vector[1] { put i8 5 ; put i16 6 }` patches an element.
  - A struct holding a fixed-length array of structs is written around it:
    no element of that array is written, so a whole put of a vector of such
    structs takes only `[]`.

  Values are checked as every other value is (see `docs/grammar.md`). A
  delete of an element (`delete struct_vector[1]`) was already served, and
  a delete inside one is refused.
- `delete <union>` (`delete number`) and `delete <union vector>[i]` parse,
  and clear the union or remove the element, whichever member it holds. A
  path stopping at a union is still refused for a `put` and a `patch`, where
  nothing says which member the payload is.
- An apply fuzz target, `fbrequest_fuzz_apply`, which applies hand-built
  requests, both raw bytes that pass the Request verifier and requests built
  from the test schema's field offsets, member values and payloads, to buffers
  of that schema, in a builder that may already hold data. It checks that an
  apply does not crash, that an `Applied` result verifies, and that any other
  builds nothing; not that an `Applied` one made its edit. CI runs it beside
  the parse target. The parse target checks that every request it parses
  passes the Request verifier, and the apply target every request it builds
  from a recipe.

### Changed
- **Breaking:** the serialized `Request`'s offset paths (`Put.offsets`,
  `Patch.offsets`, `Delete.offsets`) are `[uint32]` rather than `[uint16]`,
  so that any element index a vector can hold is carried whole. A request
  serialized by an earlier release does not apply with this one; re-parse
  its text. Code building requests through the generated API passes
  `uint32_t` paths.
- **Breaking:** `applyRequest` returns a null offset, and builds nothing, for
  a request that does not make the edit it names. It returned a rebuilt copy
  of the source, indistinguishable from a request that was applied. A caller
  passing its result straight to `Finish` must now check it first. Both
  functions are `[[nodiscard]]`. A caller that treats a delete of something
  absent as success uses `tryApplyRequest` and keeps its source on
  `NotStored`. The `fbrequest` tool exits with status 1 for such a request.
- A `delete` of something the buffer does not store is `NotStored` rather than
  a reported success: a field it does not store, an element past the end of a
  vector, an element of a vector it does not store, anything inside a table or
  union it does not store (`delete object.i8` with no `object` built an empty
  `object`), and a union member other than the one it holds, or a field of
  one (`delete number.Fraction` over a stored `Integer` removed the
  `Integer`).
- **Breaking:** a request that would copy, unedited, a union payload stored
  under NONE or under a member its union does not declare is `Refused`: the
  schema gives no layout to copy it by, and it was written as an empty table.
  So is one that would copy a vector of unions whose discriminants do not
  pair one to one with its elements, which was truncated to the shorter; one
  that would copy a discriminant stored without its union, which was
  dropped; and one that would copy a field the schema does not declare,
  which was dropped. A request that removes such a union, union element or
  whole vector of unions, or switches the union to another member, does not
  copy it and is still applied. A put whose value holds one at any depth is
  refused too.
- A hand-built request naming a union member that holds no table (`NONE` or
  a value the union does not declare), or a member value past a
  discriminant's 255, is `Refused`. A put of such a member wrote an empty
  element into a vector of unions, and a value past 255 was truncated to a
  declared one.
- **Breaking:** the parser refuses a `delete` naming a member of a struct, an
  element of an array in one, or a member of an element of a vector of
  structs (`delete scalars.i8`, `delete struct_vector[0].i8`,
  `delete nested.structs[1]`). A struct cannot lose a member: each was a
  no-op reported applied, except `delete struct_vector[0].i8`, which removed
  the whole element. A hand-built request carrying one is `Refused`.
- **Breaking:** the parser refuses a struct `put` whose value writes nothing
  or drops part of itself: a map naming no member (`put scalars {}`), a map
  naming any member the struct does not declare, which was silently dropped
  (`put scalars {"i8": 1, "zzz": 2}`), an empty array or one longer than its
  declared length, and any of these as the value of a member a map names
  (`put nested {"inner": {}, "tail": 77}`), which wrote the members beside it.
  A hand-built request carrying one is `Refused`.
- **Breaking:** a value for a scalar, a string, a struct, or a vector or
  array of scalars is read by the library's own JSON value reader, and
  checked against what it is written as (see `docs/grammar.md`). Values that
  were accepted and are now refused: `null`, which wrote 0; a bool for an
  integer (`put i32 true` wrote 1); a fraction or exponent for an integer
  (`put i32 1.5` wrote 1); an integer out of its field's range; a hex float
  (`0x1p3`); a comment; and a string holding a control character or text
  that is not UTF-8.
- **Breaking:** `Put.payload` in the installed Request schema carries no
  `flexbuffer` attribute (see `### Fixed`); its binary format is unchanged.
  Code generated from the schema loses what the attribute gave it: the C++
  `Put::payload_flexbuffer_root()` accessor, which misread a table payload,
  and the JSON form of a `payload` as a flexbuffer value; a `Request` written
  as JSON for `flatc` or the FlatBuffers parser spells it as a byte array,
  as it prints.

### Fixed

Parsing:
- `parseFlatbufferRequest` read past the end of the `std::string_view` it was
  given. The FlatBuffers JSON and flexbuffer parsers it hands the payload to
  read to a NUL terminator, which a view need not have, so the bytes after the
  view were parsed as part of the request: a view of `put i32 1` cut from
  `put i32 12` wrote 12, one cut short of a closing brace was accepted, and a
  view at the end of an allocation read beyond it. The request is now copied
  into a terminated string before it is parsed.
- The generated Request verifier, `serialized::VerifyRequestBuffer`, which
  `tryApplyRequest` takes as its precondition, refused a parsed `put` of a
  table, a union member or an element of a vector of tables
  (`put object {"i8": 3}`, `put number.Integer {"value": 1}`), and any patch
  holding one. The schema declared every put's payload a flexbuffer, but
  those payloads are flatbuffers of the table written. Every request the
  parser writes now passes it; the apply verifies each payload as the
  flatbuffer or flexbuffer its path calls for before reading it.
- An element index above 65535 was truncated to the 16 bits a path carried,
  so `put i32_vector[70000] 5` wrote element 4464 and
  `delete i32_vector[65537]` removed element 1. Paths are now 32 bits wide.
  A `put` (or `patch`) whose index would grow one vector past half of what a
  flatbuffer can hold is refused by the parser, and a hand-built one is
  `Refused`, so the growth an index asks for leaves room for the table
  around it.
- A negative index (`put i32_vector[-1] 5`) wrapped to the top of the path's
  range, and a bracket holding no whole index (`delete i32_vector[x]`,
  `delete i32_vector[1`) was read as the vector itself, removing all of it.
  Both are refused.
- An index past the end of a fixed-length array (`put scalars.i32_array[99] 1`)
  parsed and wrote nothing. It is refused.
- An index into something that is not a vector or an array (`put i8[0] 1`), or
  a second index into an element (`put i32_vector[0][1] 5`), was left for the
  payload parser, which read the bracket as the value. It is refused, and so
  is any text after the operation (`delete i8 i16` deleted only `i8`).
- A path naming a union's `NONE` member (`put number.NONE {}`,
  `delete number.NONE`) read the schema's object list at index -1. NONE holds
  no table, so the parser refuses it, and the apply looks a union member up
  by its discriminant rather than its position.
- A request naming a union's `_type` discriminator (`put number_type 2`,
  `put number_vector_type[0] 2`, `delete number_type`) was reported applied
  while the table was rebuilt with the union as stored. It is refused.
- A `patch` takes only a path a `put` could, since its operations may be
  puts: one stopping at a whole vector, into an array of structs, or naming
  no member of a union, is refused even when it holds only deletes, or
  none.
- A `patch` whose path is a vector or array of structs, or an element of one
  (`patch struct_vector { put i8 1 }`), parsed, and its puts read the patched
  field's offset as an element index or built nothing. One stopping at a
  whole vector, or at an element of an array of structs, is refused; one
  naming an element of a vector of structs patches it (see `### Added`).
- A `patch` whose path is a whole vector of tables
  (`patch object_vector { put i8 1 }`), and a path continuing past one
  (`delete object_vector.i8`, `delete struct_vector.i8`), read the next
  field's offset as an element index: the delete removed element 6, or
  element 1, and the put read its payload as a table. Both are refused.

Values:
- A value of the wrong kind for a scalar was written: `put i8 [5]` wrote the
  list's length, and a list or map given as a vector element or a struct
  member did the same. Each is refused, wherever the scalar is.
- An integer out of range for its field wrapped (`put i8 300` wrote 44,
  `put ui8 -1` wrote 255), a numeral past the signed 64-bit range was written
  as 0, and a finite float past a float32's range was written as infinity.
  Each is refused. A bool takes `true`, `false`, 0 or 1, and no other number;
  an integer takes no fraction or exponent.
- A uint64 above 2^63 - 1 was written as 0 when put as a field, a struct
  member, an element of a vector or an array, or in a whole vector
  (`put ui64_vector [18446744073709551615]`). The whole range, 0 to
  2^64 - 1, is written, and a numeral past it is refused.

Applying:
- A `put` growing a vector to just under the bound on its size was reported
  `Applied` with the vector left as stored. The bound was checked against the
  builder's size before anything was built, and again by the builder after
  the fields before the vector were copied into it, which fell back to the
  stored vector where the second check failed; in a patch the first check
  ignored the caller's builder altogether. The bound is now decided once,
  against the caller's builder as it is on entry, alone or in a patch, and a
  put it accepts grows the vector, for vectors of scalars, strings, tables,
  unions and structs alike. It counts the vectors a request grows together:
  a vector grown inside an element of another (`put
  object_vector[N].i32_vector[M] 7`), and the vectors the puts of one patch
  grow, each of which passed the bound alone.
- A whole-vector `put` of scalars, strings or tables was not bounded at all,
  and a payload whose elements share one string or table builds a copy per
  element, so a small payload could build past what a flatbuffer holds. It
  is bounded as a vector of structs already was.
- A hand-built `patch` whose path stops at a scalar, a string, a whole
  vector, a union with no member named, or anything in an array was applied
  as though each of its operations' paths continued its own: `patch i8
  { put <empty path> 5 }` wrote `i8`, `patch i32_vector { delete [0] }`
  removed an element, and an empty patch at any path, resolved or not, was a
  copy. Each is `Refused`, as the parser refuses its text. So is a request
  missing a member the parser always writes: an operation's path, which was
  read as the empty path (a put without one replaced the whole root, and
  inside `patch object { ... }` a delete without one removed `object`), or a
  patch's operations and their types (a patch without them was a copy).
- A hand-built `put` whose payload was not what its field holds read it
  unchecked: a table payload that was empty, a flexbuffer or truncated read
  out of bounds, and so did a flexbuffer payload that did not verify. The
  apply now verifies a table payload against its table and a flexbuffer
  payload as a flexbuffer, and checks its kind, and a request carrying no
  operation, or no operations for a patch's types, is `Refused`.
- A `put` read the flatbuffer or flexbuffer its payload carries in place,
  even where it did not start on an 8-byte boundary: the request's payload
  vector guarantees 4, and each table of a vector-of-tables payload, stored as
  a flexbuffer blob, as little as 1. That is undefined behaviour (UBSan reports
  it for `put object_vector [{"i8": 9}]`) and faults on targets that trap on
  misaligned loads. Such a payload is now copied to aligned storage first.
- A `put` whose terminal field could not be built shifted every later field's
  offset by one: the table builder read an offset for it that the generate
  pass had not pushed, handing each later field its neighbour's and reading
  past the end of the list. Every operation's path and payload are now
  checked before anything is built, and a request that cannot be built is
  `Refused`.
- A `put` of a vector element faulted wherever the buffer did not store the
  vector's table: `put object.i32_vector[0] 5` with no `object` read the
  vector out of a null table, for every element type. A `put` of an element
  of a vector of strings, tables or unions faulted wherever the buffer did not
  store the vector, even in a stored table (`put string_vector[0] "z"`). Each
  now creates the vector, padded as a stored vector grows past its end.
- A grown vector of unions was padded with discriminant 1, which names no
  member where the union's first member is given another value
  (`union U { A = 2, B }`). Padding is now the first member that holds a
  table, as an empty table.
- A `delete` reaching into a table or union the buffer did not store built
  one, or faulted: `delete number.Integer.value` with no `number` left an
  `Integer` tagged NONE, and faulted inside a table that was itself absent.
  Such a delete builds nothing and is `NotStored`, as is one into an absent
  table (see `### Changed`).

Unions:
- An edit inside a union-vector element, or a delete inside a union, read
  the stored member as the member the path names when the two differed,
  reading its fields at the other member's offsets: a put of a Fraction's
  `denominator` over a stored `Integer` carried the Integer's value into the
  Fraction's numerator. The stored member is now a source only when it is
  the member named.
- A whole-vector `put` of a vector of unions read the union's enum index as an
  object index. No payload carries the members' types, so nothing is built
  for one; the parser already refused it.
- A union member that is a struct (possible in a schema generated for C++
  alone) was read as a table: a path into one, and a stored one copied
  because the request edited something else, read its bytes as a vtable. A
  path into one is refused, and a stored one is copied as its bytes, in a
  union and in a vector of unions.
- Copying a stored union whose discriminant is NONE, or one the schema does
  not declare, faulted on every request that copied it; the verifier accepts
  both. `copyTable` keeps the discriminant and drops the payload, an element
  of a vector of unions becoming an empty table, and the apply refuses a
  request that would copy one (see `### Changed`).

Copying:
- What a request does not edit was copied wrongly, or the copy faulted, for
  several kinds of field. The apply and `copyTable` copied with FlatBuffers'
  `CopyTable`, which reads every union member as a table, copies a vector of
  unions as offsets into the source buffer, reads a string or vector held
  through a 64-bit offset (`offset64`, `vector64`) through 32 bits, lays out
  a vector of structs at 4 bytes whatever the struct's alignment, and aligns
  no vector to what its `force_align`, `nested_flatbuffer` or `flexbuffer`
  attribute asks. They now copy with the library's own reflection-driven
  copy, which reads each field as its type declares it: a union member by
  its discriminant's value, as a table, a struct or a string, in a field and
  in a vector of unions; a 64-bit offset through 64 bits, written back
  through one; a vector of structs at the struct's alignment; and a vector
  at the alignment its attributes ask, where the serialized schema carries
  them (`flatc --bfbs-builtins`). This holds for the tables the request's
  path steps through, for every table below them, and for a put's value. A
  put of a table, or of a vector of tables, is verified the same way rather
  than with FlatBuffers' reflection `Verify`, which refused a union member
  whose value is not its position and asserted in a debug build on a
  `vector64`.
- `copyTable` pooled strings whatever its `useStringPooling` argument said.
  It pools them only where asked.
- A put of a string or a 32-bit-length vector held through a 64-bit offset
  (`put text64 "x"`, `put bytes64 [1, 2]`) wrote a 32-bit offset into the
  field. It is written through a 64-bit offset. An element of such a vector,
  and a `vector64` written whole or by element, are refused; a delete of the
  whole field still removes it.
- A put or delete whose source vector of scalars or of structs asks for an
  alignment (`force_align`) rebuilt the vector at its element's alignment. It
  keeps the alignment asked.

## [0.4.1] - 2026-09-20

### Fixed
- A struct payload naming no member the struct declares still created the
  struct. An unknown key is ignored rather than refusing the whole map, but
  ignoring every key counted as a successful write, so `put scalars {"zzz": 1}`
  against a buffer storing no `scalars` left one of zeroes behind. A map that
  writes nothing -- an empty one included -- now leaves the field as it was,
  which is what the surrounding code already documented. An empty ARRAY
  payload counts the same way: `put scalars.i32_array []` reaches no element,
  so it no longer creates the struct either.
- A member of a struct named in a MAP took a value of the wrong kind. The
  request parser sees only the map and cannot tell which key goes to which
  type, and the writer converts whatever it is given -- so
  `put scalars {"i8": [1,2,3]}` wrote 3, the vector's LENGTH, and
  `{"i8": "hello"}` wrote 0. Both are refused now, as the same value already
  was when named by its own path.

## [0.4.0] - 2026-09-20

### Fixed
- A request whose path ended in an **enum-typed** field was refused as
  malformed. Whether the payload needed parsing against the schema was decided
  from `Type::index()`, which an enum scalar sets too — it names the enum — so
  `put tint 4` was handed to the table parser with no object to parse against.
  The decision now follows the object the path actually resolved to. The same
  mistake made a vector of enums read its element type as an object index, so
  `put tints[0] 5` and `put tints [0, 4]` were refused as well.
- A `put` into a **struct** member did nothing, and one into a struct the
  buffer did not store faulted. The struct branch copied the stored bytes
  unconditionally, ignoring the request, and read a field that was not there
  when the buffer had no struct. A struct is now built as an image — stored
  bytes, or zeroes — with the payload written into it.
- A `put` of a **whole struct** faulted: the payload was read as a flatbuffer
  table root. A struct is now carried as a flexbuffer map and written by
  member name, so a map naming a subset leaves the rest as they were.

- A `put` whose payload was the wrong KIND for its field was served rather
  than refused. A string on a scalar reads as 0, so `put color "Blue"` wrote
  Red; a non-map on a struct wrote a struct of zeroes, creating the field if
  the buffer did not have it. Both are refused now, and a request that writes
  nothing leaves the field as it was.
- `put struct_vector[0].i8 5` emitted a corrupt buffer (and segfaulted where
  the vector was absent): apply builds no offset for an inline struct element
  while the table builder still consumes one. It is refused now, as is a whole
  vector of structs and a whole vector of unions. `delete struct_vector[0]` is
  unaffected.

### Added
- **Fixed-size arrays of scalars** inside a struct take a put, by element
  (`put scalars.i32_array[3] 9`) or whole (`put scalars.i32_array [7, 8]`).
  An array cannot change length, so a payload longer than `N` writes nothing.
  An array of STRUCTS is not written: its elements' stride is the struct's
  byte size, which the scalar path does not answer.

## [0.3.1] - 2026-09-20

### Fixed
- A put into a stored union member kept the member's other fields. They were
  read out of the table HOLDING the union, at the member's own field offsets,
  which mean something else there or nothing: `put number.Fraction.numerator`
  dropped `denominator` to 0. The member is now the source, and only while the
  stored member is the one being written, so switching member carries nothing
  across.

## [0.3.0] - 2026-07-05

### Added
- `fbrequest` command-line tool (behind the `tools` vcpkg feature, or
  `-DFBREQUEST_BUILD_TOOLS=ON`): applies a request to a FlatBuffers binary,
  reading from a file or stdin and writing to stdout, a file, or in place.
  See [docs/cli.md](docs/cli.md).
- Golden-file tests exercising the CLI across all three I/O modes.

## [0.2.0] - 2026-07-05

### Changed
- **Breaking:** `parseFlatbufferRequest` now returns `std::optional<ByteBuffer>`
  (an owned `std::vector<uint8_t>`) instead of `std::optional<TypedBuffer<Request>>`.
  Read the result with `flatbuffers::GetRoot<serialized::Request>(buffer.data())`.

### Removed
- The `TypedBuffer` class template and its header. It was only a thin owned-buffer
  wrapper around the parse result and carried unused machinery; the plain buffer
  is a simpler API surface.

## [0.1.0] - 2026-07-04

Initial release.

### Added
- `put` / `patch` / `delete` request parsing (`parseFlatbufferRequest`) and
  application (`applyRequest`) over arbitrary FlatBuffers reflection schemas.
- Support for scalars, strings, tables, unions, and vectors thereof, including
  vector-element edits with growth/padding, and whole-struct / struct-vector
  handling.
- `copyTable` reflection deep-copy primitive and the `TypedBuffer` helper.
- Standalone CMake build (via the `targets` helpers), install/export with a
  `find_package(FlatbuffersRequest)` config package, and a vcpkg port.
- GoogleTest suite (190 cases) with vendored schema-aware FlatBuffer matchers.

### Known limitations
- Fixed-size arrays (`[T:N]`) are not yet supported.
- Deleting an individual field inside a struct is a no-op (structs are
  indivisible).

  (Both as of 0.1.0; see 0.4.0 for what arrays now accept.)

[Unreleased]: https://github.com/alexames/flatbuffers-request/compare/v0.9.0...HEAD
[0.9.0]: https://github.com/alexames/flatbuffers-request/compare/v0.8.0...v0.9.0
[0.8.0]: https://github.com/alexames/flatbuffers-request/compare/v0.7.0...v0.8.0
[0.7.0]: https://github.com/alexames/flatbuffers-request/compare/v0.6.0...v0.7.0
[0.6.0]: https://github.com/alexames/flatbuffers-request/compare/v0.5.0...v0.6.0
[0.5.0]: https://github.com/alexames/flatbuffers-request/compare/v0.4.1...v0.5.0
[0.4.1]: https://github.com/alexames/flatbuffers-request/compare/v0.4.0...v0.4.1
[0.4.0]: https://github.com/alexames/flatbuffers-request/compare/v0.3.1...v0.4.0
[0.3.1]: https://github.com/alexames/flatbuffers-request/compare/v0.3.0...v0.3.1
[0.3.0]: https://github.com/alexames/flatbuffers-request/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/alexames/flatbuffers-request/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/alexames/flatbuffers-request/releases/tag/v0.1.0
