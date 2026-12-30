# API guide

Use C++23 and include fbrequest/FlatbufferRequest.hpp for the complete API.
The [installed example](../examples/installed/main.cpp) runs without project
sources or test utilities. Configure examples/installed separately with
CMAKE_PREFIX_PATH pointing at the installation and FlatBuffers.

## Choose a header

Include individual headers under `fbrequest/` for new code. For example,
`#include <fbrequest/Edit.hpp>` provides checked text and request edits.

| Header | API |
| --- | --- |
| `RequestTypes.hpp` | Owned requests, borrowed views, replay envelopes and wire types |
| `SchemaBuffer.hpp` | Owning binary reflection schema loader |
| `Error.hpp` | Error codes and diagnostics |
| `Describe.hpp` | Schema-aware request inspection and formatting |
| `Limits.hpp` | Shared request and edit budgets, including the external preset |
| `Parse.hpp` | Parsing and splitting |
| `Edit.hpp` | Checked edits and edit options |
| `Diff.hpp` | Requests built from two documents |
| `Buffer.hpp` | Buffer verification, faithful copying, copy options and finishing |
| `Builder.hpp` | Typed values, puts, inserts, removes and patch construction |
| `Path.hpp`, `Inspect.hpp` | Path resolution and checked reads |
| `Tokens.hpp` | Tokenization |
| `Apply.hpp` | Low-level application with trusted pointers |

`tryApplyRequest` requires a trusted schema, a verified source table and a
verified request. Use checked span APIs for external buffers. Keep the
schema alive throughout all operations and borrows.

### Build and compatibility boundary

The supported CMake targets are static archives. Link
`FlatbuffersRequest::FlatbuffersRequest` to receive the generated request
schema and FlatBuffers dependencies. The manifest requires FlatBuffers
25.12.19 or later and Targets 0.16.1 or later. Use matching `flatc` and
FlatBuffers headers. Generated wire types appear in public signatures.
Rebuild consumers with compatible compiler, standard library and generated
headers when upgrading. Wire compatibility is a separate contract.

Use the installed headers as the API boundary. For example, MSVC
`dumpbin /linkermember:1` on the Release archive lists both `editInto`
overloads and private functions such as
`fbrequest::detail::tryApplyRequestGrowingWithin`.
That helper needs external linkage across translation units and for
internal budget tests. Its declaration in `src/RequestApply.hpp` stays
private. Archive membership gives no shared-library ABI guarantee.

`Parse.hpp` and `Edit.hpp` both expose `Limits`. Code using `parse` or
`split` through a transitive include of `Edit.hpp` should include
`Parse.hpp` directly. The umbrella header still provides all three.
`Inspect.hpp` forward-declares the edit types so only the verified-view
overload of `editInto` can construct a result without repeating input
checks. A general view factory would widen that access. Keep the checks
on temporary storage and schema-instance identity when wrapping views.

## Choose an entry point

| Input | Function | Result |
| --- | --- | --- |
| Incomplete editor text | tokenize | Borrowed words and exact value suffix |
| Complete text without a schema | split | Borrowed operation parts or Error |
| Text and a schema | parse | Owned Request or Error |
| Verified wire envelope | RequestView::fromBytes | View borrowing aligned bytes or Error |
| Serialized bytes to retain | Request::fromBytes | Owned request or Error |
| Schema and typed values | put, insert, remove, PatchBuilder | Owned request or construction error |
| Schema and request view | validate | Success or Error without a source document |
| Source span and text or view | edit | Finished byte vector or Error |
| Reusable independent builder and view | editInto | Verified DocumentView of the destination or Error |
| Two documents of one schema | diff | Owned request that turns the first into the second, or Error |
| Trusted raw pointers | tryApplyRequest | ApplyResult with unfinished root on success |
| Schema, source span and text path | get, exists | ReadResult or presence flag, or Error |

## Checked API conventions

Pass an existing schema by reference and finished source bytes by
`std::span<const uint8_t>`. Use `RequestView` for a verified envelope
whose storage you retain, and `Request` when transferring ownership.
`verifyBuffer(schema, source)` checks a span. Check nullable pointers
before passing a schema by reference. Low-level
`tryApplyRequest(builder, schema, table, view)` accepts a trusted table
reference. A verified request cannot establish the validity or lifetime of
that source. Use `edit` to perform both checks.

Use `EditOptions` for string pooling and edit limits. Individual copy and
low-level builder calls take a single pooling flag, defaulting to false.
Pooling can change sharing and serialized size. A low-level `Applied`
result means the builder holds an unfinished root. Finish it before
reading it. Checked edits also enforce the configured limits and verify
the finished result, including applicable key ordering checks. A valid
request envelope alone guarantees neither schema compatibility nor success.
Use `tokenize` for incomplete input and `split` for complete boundaries.
Both borrow their text and serve different stages of an editor.

### Choosing a result type

- Predicates such as `verifyBuffer` return `bool`.
- Checked operations such as `edit`, `get` and `copyBuffer` return
  `std::expected<T, Error>` when failures call for different actions.
- Builder operations use FlatBuffers offsets or an application outcome.
  Both `tryCopyTable` overloads return a null offset if the caller cannot
  attach the result to a parent. The span overload verifies input first
  and keeps that same builder contract. To distinguish malformed input
  from a fidelity refusal, call `DocumentView::fromBytes` first and pass
  the verified view to `tryCopyTable`, or use `copyBuffer` for an owned copy.

For wrapper diagnostics, pass an explicit `ErrorCode`
and an owned message, for example
`Error{ErrorCode::InvalidArgument, std::string("Unknown field ") + name}`
where `name` is a string. Use `std::optional<Error>` for no failure.

- `tokenize` preserves partial editor input. `split` requires operation,
  path and value boundaries appropriate for a complete request.
- `resolvePath` and `Path::append` return `std::expected<Path, Error>`. String paths
  require a table root (`InvalidSchema`) before
  resolving names (`InvalidPath`). Free `get` and `exists` resolve the path
  before checking source bytes (`InvalidSource`). Text `edit` likewise
  parses the request first. With a `RequestView`, `edit` verifies the
  source before checking the operation paths.
  A successful `exists` reports storage. Use `get` for the effective value
  and its storage flag together.
- `split`, `RequestView::fromBytes` and `Request::fromBytes` return
  `std::expected<T, Error>`. Replace explicit optional result types when
  migrating. Success tests and dereferencing still work. Use `error()`
  for token boundary positions or `InvalidRequest` details on unusable bytes.
  Callers must provide aligned, live storage to a borrowed loader.
  For schema identity diagnostics use a bound envelope and `readBound`.
- `copyBuffer` returns `InvalidSchema` for a missing table root,
  `InvalidSource` for invalid bytes and `Refused` for a layout that cannot
  be copied faithfully.

### Diagnose a path

Use `resolvePath` to distinguish an invalid schema from an unresolved segment. For
`list[2].unknown.n`, the error path is `list[2].unknown` and the
zero-based byte position is 8. A malformed index points to its opening
bracket. Resolution does not require a stored value.
`Path::append` reports the path and byte position relative to its argument.
For example, appending `[1].bad` to `list` points at byte 4.

An empty argument gives `InvalidPath` at byte zero. If a valid path is
followed by unexpected text, the error retains the whole input and points
to the first extra byte. For example, `list.append("[1]x")` reports
`[1]x` at byte 3. See [Migrating from 0.6](#migrating-from-06).

Checked string reads and writes use the same lookup. A scoped builder
reports the child's relative spelling and position. In a parsed patch
the path is still local to the operation and the byte position is
relative to the complete request.

## Typed values

For repeated typed writes, resolve once and use `put(*path, value)` or
`remove(*path)` after checking the result of `resolvePath`. These overloads
reuse the offsets and the exact schema instance borrowed by the path.
Keep that schema alive and unchanged through construction. Each write
still validates the operation and value. The resulting request owns its
bytes and requires a compatible schema for replay.

Pass values directly to `put` or `PatchBuilder::put`. Persist the resulting
request's `bytes()` or transfer ownership with `std::move(request).release()`.

Both `put` and `PatchBuilder::put` accept actual booleans, numbers and
narrow strings. A non-null `const char*` is a null-terminated string.
Use `std::string_view` for a specific length. Other pointers, including
wide and `char8_t` string literals, cannot implicitly become booleans.

Individual character values, including `char`, signed and unsigned
characters, `wchar_t` and the Unicode character types, retain their
integral code unit value. This keeps byte-sized integers usable on
platforms where they alias character types. Use `"a"` for a string and
`'a'` for a numeric code unit.

Enum values and spans of enums supply their underlying integers, including
for generated scoped enums. The builder checks numeric compatibility and
range. It cannot match a C++ enum type to a particular schema enum or
require a declared ordinal. Indexed inserts accept enum values too.

### Insert an element

`fbrequest::insert(schema, "scores[1]", 20)` inserts before the current
second score. Resolve the indexed path once for `insert(*path, 20)`.
`PatchBuilder(schema, "player").insert("scores[1]", 20)` uses a relative
path. With a resolved path, pass the full root-relative path, including
the scope. For a table or a table member of a union, pass `Value::table(bytes)`.
For a struct, pass a complete `Value::structure`. The insertion index is checked when
applying the request. [Wire tag 4](insertion.md) requires a compatible reader.

### Replace vectors and tables

A `std::span` of booleans, integers, floating-point values, `std::string`
or `std::string_view` replaces a whole scalar or string vector. Pass an
empty span to store an empty vector. The usual element range and type
checks apply. A byte span means a vector of numbers.

For fixed scalar arrays a span writes a nonempty prefix, preserving
remaining elements. Empty and oversized spans fail with `InvalidValue`.

```cpp
int scores[] = {1, 3, 5};
std::string_view labels[] = {"north", "south"};
auto request = fbrequest::PatchBuilder(schema, "player")
    .put("scores", std::span{scores})
    .put("labels", std::span{labels})
    .put("profile", fbrequest::Value::table(profileBytes))
    .finish();
```

`Value::table` takes a finished FlatBuffer rooted at the replacement
table, including a selected union table or one indexed table. Both
constructors copy their inputs immediately. At `put`, the builder verifies
the table against the target and rejects layouts it cannot copy faithfully.
Wire bytes carry no type identity. Choose the correct schema explicitly.
The replacement preserves stored defaults and removes previous fields
omitted from the new table. Use a scoped patch for partial edits.

Use `Value::tables(buffers)` for a whole vector of tables. Pass a
`std::span<const ByteBuffer>` or a vector of finished buffers in the
desired order. Each buffer is copied immediately and checked against
the element type at construction. One invalid element fails the entire
write. An empty list stores an empty vector. The checked editor applies
vector limits and checks final key order, allowing duplicate keys.
The wire representation matches a parsed table list.

### Write a struct or a vector of structs

`Value::structure` owns its name and value pairs. Pass nested structures
and spans for fixed scalar arrays. A put merges only the supplied members,
including a nonempty prefix of an array. Insertion and whole-vector
replacement require every member and the full length of each array.

```cpp
using fbrequest::Value;
auto point = Value::structure({{"x", 2}, {"y", 3}});
auto change = fbrequest::PatchBuilder(schema)
    .put("points", Value::structures({point}))
    .put("points[0]", Value::structure({{"y", 4}}))
    .insert("points[0]", point)
    .finish();
```

`Value::structures({})` stores an empty vector. Schema checking happens
at the write, including duplicate names, unknown fields and numeric ranges.
Arrays of structs are unsupported. See the [drawing example](../examples/installed/structs.cpp)
for nested structures and fixed arrays.

Typed floating-point values retain double precision in the request. Text
numbers are read at the destination width. For a float field the two
requests may have different bytes even when editing and formatting give
the same result. Near the overflow boundary, a decimal can round to the
largest finite float while the nearest double rounds to infinity as a
float. In that case the typed write is rejected.

## Validate a request without a document

Use `validate` from `fbrequest/Parse.hpp` to check a loaded or bound request
against a trusted reflection schema before storing or queuing it.

```cpp
auto check = fbrequest::validate(schema, request.view(),
                                 fbrequest::Limits::external());
if (!check) std::cerr << fbrequest::toString(check.error()) << '\n';
```

Validation checks the schema root, request structure, paths, write permissions
and payload types. It checks all paths before payloads. The verifier depth
check on a path counts tables along that path only. Validation verifies
each table payload separately. Only `edit` checks the depth of the combined
output, which can exceed the limit even when both parts pass.

Malformed FlexBuffers report `InvalidValue`. A well-formed value incompatible
with the destination reports `Refused`, as it does for editing. Errors include
the failing operation's relative path when available and zero-based child
indices. Only `maxRequestBytes`, `maxOperations`, `maxPathDepth` and
`maxPatchDepth` apply. A legacy put replacing its enclosing patch can pass
even when it has no text spelling.

A valid request can still fail on a given document. Checked editing checks
presence, insertion positions, vector growth, final key order and output
verification. Calling `validate` before every edit is unnecessary.

## Inspect and format a request

`describe(schema, request.view())` returns an owned `RequestDescription`
tree. Each node has an operation and a path relative to its enclosing
patch. Puts and inserts have a formatted value. Patch children retain
execution order.

```cpp
auto description = fbrequest::describe(schema, request.view());
if (description) {
  for (const auto& child : description->children)
    std::cout << child.path << '\n';
  auto text = description->format();
  auto replay = fbrequest::parse(schema, text);
}
```

For example, `patch {put items[01].id 0xF; insert nums[0] 0xA}` becomes
`patch {put items[1].id 15; insert nums[0] 10}`. Fields and union alternatives
use schema names. Indices and integers use decimal spelling. FlexBuffer
strings escape quotes and backslashes and use `\xHH` for bytes outside
printable ASCII. Floating-point values use round-trip precision, including
signed zero. NaNs retain their sign but have no textual payload bits.

Tables use compact FlatBuffers JSON. The formatter reparses the JSON and
compares normalized tables, including field presence. A lossy conversion
or invalid payload returns `InvalidValue`.
A wire put with no path has no text spelling and returns `InvalidPath`.
Inspection uses the default request limits. Pass a third `Limits`
argument to `describe` to constrain request bytes, operation count,
path depth and patch nesting. `maxDescriptionBytes` caps the exact number
of bytes in `format()`, including escapes, paths and patch separators.
The formatter charges text as it expands shared values. Table round trips
share a `maxBuilderBytes` allowance across the JSON parser's FlatBuffer
builder, both normalized copies and their offset arrays. The automatic
allowance uses the description cap in place of the binary output cap.
Parser tokens, strings and other heap allocations remain outside this
allowance. Either limit returns `ResourceLimit` on exhaustion.
Inspection cannot predict whether an
operation will succeed on a particular document. Keep the original request
bytes for exact replay.

## Compose a patch

Use `PatchBuilder::append` to combine existing operations without joining
request strings. The builder takes an immediate copy. It preserves an
appended patch as one child, including its nested order and scope.

```cpp
auto replacement = fbrequest::parse(schema, "put item {n:1}");
auto numbers = fbrequest::parse(schema, "put item.nums [2,3]");
if (replacement && numbers) {
  fbrequest::PatchBuilder child(schema, "item");
  child.append(numbers->view()).put("nums[1]", 5);
  fbrequest::PatchBuilder root(schema);
  auto request = root.append(replacement->view()).append(child).finish();
  // Check request before applying it. It owns all operation bytes.
}
```

String paths passed to `put` and `remove` are relative to the builder.
A resolved `Path` always starts at the root. The builder checks schema
identity and compares numeric offsets, including indices and union
selectors. For a builder scoped to `items[1]`, resolve `items[1].n` once
and pass `*path` to `put` or `remove`. A sibling or the scope itself
gives `InvalidPath`. Errors preserve the spelling supplied by the caller.
For example, a failed write to that field reports `n` for `put("n", value)`
and `items[1].n` for `put(*path, value)`.
The finished request owns its data and does not retain the `Path`.

Pass `PatchBuilder(schema, scope, limits)` to apply `Limits` while building.
Use `{}` for the root scope. The root patch counts as one operation and one
patch level. Nested patches share the operation budget, and path depth
includes the scope once. Without a policy the existing verifier limits apply.
The builder follows binary replay for nesting. Both honor the configured
patch depth within the FlatBuffers verifier envelope. Text parsing also caps
recursion at 60 levels to bound the parser stack, even with a higher policy.

Construction uses a conservative lower bound on serialized bytes before
retaining children. It counts payloads and minimum per-operation overhead,
then checks the exact serialized size at `finish()`. Appended builders and
views are inspected before retaining their contents. Appending a builder with
its own reduced byte limit also serializes it once as scratch to check its
exact size, even if the parent has a larger limit or none. Values already own their
inputs. Path resolution, payload encoding and final serialization can allocate
scratch space before the exact byte count is known. Output, vector growth,
builder capacity and description budgets apply during editing, copying or
description, outside request construction.

Appended
requests and builders already have root-relative paths. Their outer
path must start with the destination scope. That prefix is removed once.
A put or delete must target a descendant. Replace or delete the scope
itself from its parent. Only a patch can target the same scope, written
as `patch { ... }`. Append a root patch to a root builder. Older wire
requests containing a put with an empty relative path still replay,
though that operation has no text spelling. Appending such bytes fails
even when the operation is nested. The indices identify the child with
the empty path. A direct attempt to replace or delete the builder scope
reports its root-relative scope name because the relative path is empty.

Two builders must reference the same live schema instance. Wire requests
carry no schema identity. Use `readBound` first when loading versioned
data. Append checks operation shape and path permissions. Payload and
source compatibility are checked at application. An invalid child poisons
the builder and `finish()` returns the first construction error with the
child index. On application failure the original buffer stays unchanged.

Pass an enum directly, for example `Status::Ready`. Typed strings remain
literal strings, so a name never silently selects an enum ordinal. Request
text, which has no C++ enum to pass, accepts declared names instead.

## Lifetime and validation

### Own a reflection schema

Use `SchemaBuffer::fromBytes` to keep a binary reflection schema alive.
It checks the BFBS identifier, FlatBuffers structure and presence of a
non-struct root table. It also checks the type references the library
follows: the object or enum index of every field type and vector or array
element, of every union member and of every enum's underlying type; that
the root table is one of the schema's objects; and that struct members
are scalars, scalar arrays or structs without cycles. These give
`InvalidSchema` instead of an out-of-bounds read. Other metadata, such as
field offsets and IDs, sizes, alignment, defaults and sort order, is not
rechecked, so still supply schemas from a trusted producer such as
`flatc`. Functions that take a `reflection::Schema&` directly assume a
schema loaded this way or produced by `flatc`.

```cpp
auto owner = fbrequest::SchemaBuffer::fromBytes(std::move(schemaBytes));
if (owner) {
  const auto& schema = owner->schema();
  auto health = fbrequest::resolvePath(schema, "health");
  auto change = fbrequest::PatchBuilder(schema).put("health", 100).finish();
}
```

Passing a named byte vector copies it. Moving the vector transfers storage.
The owner is move-only. Existing references, paths and builders continue to
borrow the same allocation after a move. Keep the destination alive.
Destroying or overwriting an owner invalidates references to its old storage.
Only assign to or destroy a moved-from owner.

If you manage schema storage yourself, verify it with
`reflection::VerifySchemaBuffer` before calling `reflection::GetSchema`.
Keep it alive and unchanged for all borrows.

### Validate document buffers

Supply aligned, finished, ordinary
FlatBuffers without a size prefix. Checked source APIs reject base
addresses that are not four-byte aligned. Eight-byte alignment is
required for stored 64-bit scalars, offsets and lengths, and for inline
struct data with alignment of eight or more. Absent fields and empty
vector element storage impose no additional alignment. The trusted
raw-pointer APIs require callers to provide this alignment.

verifyBuffer checks reflected structure
and required fields. It does not authenticate the schema or enforce an
input file identifier. finishBuffer uses the declared identifier on output.

RequestView checks the Request envelope. It borrows unchanged bytes and
application checks the schema-specific paths and payloads. Store raw requests
only with a compatible schema. Use bindSchema and readBound when replay
must check an application version. See [replay](design.md#replay-across-schema-revisions).

Keep source and destination separate. editInto may clear its scratch builder.
Only consume or swap the destination on success. tryApplyRequest leaves the
builder untouched on refusal or absence. Finish only an Applied root.
A delete of a missing field returns NotStored and cancels its entire patch.

### Ignore an absent standalone delete

Keep this policy in the caller so it can reuse the original storage and
avoid a copy, a builder swap or a file replacement. Check the operation
itself. A failed patch can report the same error code.

```cpp
auto result = fbrequest::edit(schema, source, request.view(), options);
if (result) {
  writeOutput(*result);
} else if (request.operation() == fbrequest::Operation::Delete &&
           result.error().code == fbrequest::ErrorCode::NotStored &&
           source.size() <= options.limits.maxOutputBytes) {
  writeOutput(source);
} else {
  // Report the edit failure or ResourceLimit if passthrough exceeds the cap.
}
```

For an in-place operation, skip writing in the missing-target branch.
For `editInto`, retain the input and discard the failed scratch result.
Preserving bytes also preserves the original identifier and any unknown
fields. Never turn a failed patch into success, even a one-child patch.
Deleting a vector element shifts later indices. Repeating that delete
can remove a different element if the same index remains in range.

### Select a replay schema

If you already know the expected ID, use `readBound(bytes, expectedId)`.
When a registry must select the schema first, inspect the envelope.

```cpp
auto bound = fbrequest::BoundRequestView::fromBytes(bytes);
if (bound) {
  if (const auto* schema = registry.lookup(bound->schemaId())) {
    auto updated = fbrequest::edit(*schema, source, bound->request());
  }
}
```

The factory checks the FBRQ envelope, a nonempty stored ID and the
embedded wire request. Both results borrow the same unchanged envelope
storage. A raw request keeps its original wire format and has no ID.
The ID is an application-supplied label. Verification cannot authenticate
its sender or prove compatibility. Use a trusted registry, reject unknown
IDs and check the result of the edit. Schema-specific path and payload
validation still happens during application.

To keep a verified request after releasing its envelope, use the explicit
constructor from a view. It copies the verified wire bytes once.
Only the embedded request is retained. Keep the ID separately if you need
it for routing or persistence.

```cpp
auto replay = fbrequest::readBound(bytes, "matcher/1");
if (replay) {
  fbrequest::Request retained(*replay);
  bytes.clear();
  auto edited = fbrequest::edit(schema, input, retained.view());
}
```

Use `Request::fromBytes` for unchecked bytes. See also the
[CLI file modes](cli.md#request-files).

### Keep the owners alive

`get` can return a view of a string, table, struct or vector in the source.
`split` and `tokenize` return views into their input text. Keep the owners in scope and avoid
mutating them while using their views. In this example the caller keeps
the verified schema storage alive through the last use of `path`.

```cpp
auto bytes = loadPlayerBytes();  // Returns a ByteBuffer.
auto path = fbrequest::resolvePath(schema, "name");
if (path) {
  auto name = fbrequest::get(*path, bytes);
  if (name && name->stored)
    std::cout << std::get<std::string_view>(name->value);
}
std::string line = "put health 100";
auto tokens = fbrequest::tokenize(line);
auto parts = fbrequest::split(line);
```

Temporary owning ranges are rejected by these borrowing functions,
`RequestView::fromBytes`, `BoundRequestView::fromBytes` and `readBound`. String literals, named containers,
and temporary `string_view` and `span` wrappers are accepted. Explicit
views leave the backing lifetime to the caller. Keep a named `Path`
while borrowing its `text()` or `offsets()`. Calls that return independent
results, including `exists` and `Request::fromBytes`, can take temporary
owners.

#### Name the result before borrowing

A temporary result can hide a temporary owner.
For example, `auto view = parse(schema, text)->view();` skips the success
check and, even on success, destroys the request at the semicolon. The same
hazard applies to `SchemaBuffer::fromBytes(bytes)->schema()` and
`resolvePath(schema, "health")->offsets()`.

```cpp
auto owner = fbrequest::SchemaBuffer::fromBytes(std::move(schemaBytes));
if (owner) {
  const auto& schema = owner->schema();
  auto request = fbrequest::parse(schema, "put health 100");
  auto path = fbrequest::resolvePath(schema, "health");
  if (request && path) {
    auto view = request->view();
    auto bytes = request->bytes();
    auto spelling = path->text();
    auto offsets = path->offsets();
    // Use these borrows here, while all three results are alive.
  }
}
```

The deleted rvalue overloads reject direct borrows from temporary owners.
The wrapper's `operator->` exposes an lvalue, so those overloads cannot
detect the temporary wrapper. Compiler lifetime warnings depend on the
compiler and standard library tracking that indirection. Keep the checked
results alive even if the compiler stays silent. A request's `serialized()`
reference also borrows its bytes. To retain bytes independently, move the
request into `release()` or copy its bytes.

### Populate a reflected editor

The [installed editor example](../examples/installed/editor.cpp) enumerates
stored fields and finds every row with a given integer key in one verified
document. Its [design notes](editors.md) cover missing parents, duplicate
keys, selection lifetimes and union alternatives.

### Read a document repeatedly

`DocumentView::fromBytes` in `fbrequest/Inspect.hpp` verifies the entire
document once, including alignment. Subsequent reads walk just the path.
Resolve a path once to reuse it with the same schema instance.

```cpp
auto view = fbrequest::DocumentView::fromBytes(schema, bytes);
auto health = fbrequest::resolvePath(schema, "health");
if (view && health) {
  auto value = view->get(*health);  // Can include an omitted scalar default.
  auto present = view->exists("name");
  if (value && present && *present) {
    auto name = view->get("name");
    // String values borrow bytes. Check name before using it.
  }
}
```

Keep the schema and bytes alive and unchanged. A path resolved against a
separate copy of the schema fails with `SchemaMismatch`. Recreate the view
after any mutation, reallocation, builder reuse or buffer swap. The view
cannot detect changes to the backing memory. Temporary owning containers
are rejected. Use the free `get` and `exists` functions to check the source
on every call.

### Reuse verified edits and copies

Pass a `DocumentView` to `edit`, `editInto`, `copyBuffer` or `tryCopyTable`
to reuse input verification. Copies still check fidelity. Edits still
validate the request, enforce limits and check the finished output.
Each overload of `editInto` returns a verified borrow of the finished
destination. Alternate independent builders to reuse each checked result.

```cpp
flatbuffers::FlatBufferBuilder scratch[2];
auto current = fbrequest::DocumentView::fromBytes(schema, bytes);
if (current) {
  size_t index = 0;
  for (const auto& request : requests) {
    auto next = fbrequest::editInto(scratch[index], *current, request.view());
    if (!next) break;  // Handle next.error(). The input is unchanged.
    current = *next;
    index ^= 1;
  }
  auto saved = fbrequest::copyBuffer(*current);
}
```

Release old borrows, including strings, before reusing their builder.
A view has no owner tracking. An attempt to edit directly into the same
finished builder fails with `InvalidArgument`. This check cannot detect
arbitrary aliasing or stale views. Keep schema, request, source and
scratch storage independent and recreate any view after a storage swap.

### Overwrite stored scalars in place

`editInPlace` writes puts of stored scalars and structs straight into a
mutable document, skipping the rebuild. It returns `true` once it has
applied the whole request and `false` when any operation needs a rebuild.
In that case the document is untouched, so call `edit` next:

```cpp
auto applied = fbrequest::editInPlace(schema, bytes, request.view());
if (!applied) return applied.error();  // bytes are unchanged.
if (!*applied) {
  auto rebuilt = fbrequest::edit(schema, bytes, request.view());
  // ...
}
```

A request applies in place when it is made of puts and patches that each
name a stored scalar, enum, struct, struct member, array element or
element of a vector of scalars or structs. The path may pass through
stored child tables, matching union members and elements of vectors of
tables. Everything else returns `false`: deletes, inserts, absent fields,
parents or elements, strings, tables, whole vectors, other union members,
bytes inside `nested_flatbuffer` or `flexbuffer` vectors, key fields, and
any table or vector on the path that the document references more than
once. A rebuild copies each reference to a shared table separately and
changes only the named one, so overwriting the shared bytes would change
the result. A verified buffer can also overlap objects, so a write that
touches any other stored field, offset, vtable, string or vector also
returns `false`. So does a document a rebuild could not copy faithfully,
such as one storing fields the schema does not declare or an unknown union
member, which `edit` refuses, or a union type stored without its value,
which a rebuild drops. After `true`, the document reads the same as the
output of `edit` would and still verifies.

The document must be one complete verified buffer. The call verifies it
and checks request structure and paths. When it decodes a put for a
stored scalar or struct, malformed FlexBuffers return `InvalidValue`,
including maps whose key and value counts differ. An operation requiring
a rebuild can return `false` before later payloads are checked.
Output and builder limits do not apply: nothing is built, and the
document keeps its size. Where the limits matter, compare the document's
size with `maxOutputBytes` yourself, or call `edit`, whose rebuilt output
can be larger or smaller than its input. The call scans every table, so a
large document still costs time proportional to its size, but no builder
or allocation per field. The [benchmarks](benchmarks.md#in-place-scalar-writes) show
2.3× to 2.7× less time than `edit` for one put on a 640 KB document, and little
difference on a tiny one.

## Diagnostics and budgets

Use `Error::code` for control flow. `toString(ErrorCode)` and
`toString(ApplyOutcome)` return stable enum names such as `NotStored`.
Use `toString(error)` for the CLI diagnostic without the program name
or trailing newline. The formatted operation indices run from the outermost
patch to the innermost child. Missing fields are omitted. The formatted message is
for people and can change. Malformed FlexBuffers in replayed puts report
`InvalidValue` separately from a fidelity refusal.
The optional position is a byte offset into text. During parsing and
application, `operations` holds zero-based child indices from the outermost
patch and `path` is relative to the innermost patch. Application reconstructs
names from wire offsets, so indices use decimal spelling and the original
text location may be unavailable. Invalid offsets can give partial paths.
Output-wide failures have no single child to blame.

For example, if `patch {put x 1; patch child {delete nums[2]}}` fails
because the element is missing, the indices are [1, 0] and the path is
`nums[2]`. A later refusal takes precedence over an earlier missing delete.
The patch remains atomic.

FlexBuffers in request payloads and in `(flexbuffer)` fields of documents
and table payloads are verified in time linear in their size. Maps and
untyped vectors may hold at most one entry per encoded byte in total,
counting every use of a shared child, and each map needs one key per
value. Every key, whether a value or in a key vector, must end with a
zero byte inside the buffer. Uses of keys may also total at most one per
encoded byte, and a key that begins with a run of zero bytes counts once
more for each of them the first time it is used, with an allowance of
65,536 more. As in FlatBuffers, at most 64 vectors, maps, strings or
blobs may nest. These limits reject cycles. Builder output with the
default flags stays within them, including output that shares strings,
keys or key vectors. Without shared keys, each empty key adds a zero byte
to any run before it, so hundreds of empty keys written in a row can
exceed the key limit. Verification uses up to six temporary bytes per encoded
byte.

`Limits::external()` is an opt-in starting point for small edits from
external callers. Tune it to the largest document and edit you expect.
`Limits{}` retains the larger default allowances.

```cpp
auto limits = fbrequest::Limits::external();
limits.maxOperations = 16;
fbrequest::EditOptions options{.limits = limits};
auto result = fbrequest::edit(schema, input, text, options);
```

| Allowance | Preset | When checked |
| --- | ---: | --- |
| `maxRequestBytes` | 64 KiB for text and a separate 64 KiB for the serialized request | Text before copying, lower bound during typed patch construction, exact wire size at serialization, when appending a limited builder and before checked replay |
| `maxDescriptionBytes` | 4 MiB | While generating a description, before formatting it. The CLI also applies it to `--get` output |
| `maxOperations` | 64 | Includes patch containers, during parsing, typed patch construction and before checked execution |
| `maxPatchDepth` | 8 | Nested patches, during parsing, typed patch construction and before checked execution |
| `maxPathDepth` | 32 | Composed offsets during typed patch construction, after parsing and before checked execution |
| `maxVectorBytes` | 1 MiB | Element storage per new, replaced or grown vector before rebuilding that put |
| `maxOutputBytes` | 4 MiB | Cumulative new vector storage during execution and finished size after building |
| `maxBuilderBytes` | 32 MiB automatic | Live builder capacity and offset arrays before each allocation |

Small requests can still cause substantial copying or vector growth.
The preset leaves room for existing document data alongside new vectors.
Limit source and envelope sizes before loading them. Pass the limits to
`parse` when parsing separately, and pass options again on replay.
For a bounded copy, pass `copyBuffer(view, {.limits = limits})` or
`copyBuffer(schema, bytes, {.limits = limits})`. To pool equal strings,
pass `CopyOptions{.useStringPooling = true, .limits = limits}` to either
form. Only the output and builder caps apply to copies.
Low-level `tryApplyRequest` and `tryCopyTable` bypass this policy.

One limit is part of the FlatBuffers format and always applies. A table
holds less than 64 KiB of inline data: its scalars, structs, offsets and
padding. Edits and copies past that return `ResourceLimit`. A patch can
fail if any intermediate step does not fit, so delete a large struct before
adding its replacement.

An edit rewrites every table it copies, with fields in name order. That can
add padding, so a table just below the limit can fail an edit elsewhere in the
document. The message names the table and the path names the operation. If
only the final rebuild of a patch overflows, that is the last operation.
Table JSON is checked before it is built, allowing for padding around structs.
Both `parse` and `describe` can therefore refuse a table slightly below the
limit. The margin is about 14 bytes, plus up to its alignment and 2 bytes for
each struct. With `original_order` it is up to one alignment for each field. That
attribute is only visible in schemas written with `flatc --bfbs-builtins`.
The low-level functions return `Refused` or a null offset within 32 bytes of
the limit, and leave the builder unchanged.

Descriptions check request limits, formatted text and builder capacity.
For shared tables the builder allowance can run out before the text cap.
See [budget accounting](design.md#edit-budgets) and
[measured memory use](benchmarks.md#checked-edit-limits) for scratch costs.

An empty schema identity passed to `bindSchema` or `readBound` gives
`InvalidArgument`. A different identity gives `SchemaMismatch`. A verified
request envelope can still omit required operation data such as an offsets
vector or a put payload. Checked edits report `InvalidRequest` for these
cases and include the child indices for nested operations.

`maxPathDepth` counts composed wire offsets, including vector indices and
union selectors. Independently, source and output verification use the
FlatBuffers defaults of 64 nested tables (root included) and 1,000,000 table
visits. Parsing, typed construction, composition and description can all
represent a path deeper than the document verifier allows. A successful
construction checks the path against the schema, but cannot certify the
resulting document without its source. Application checks put depth including
every enclosing patch scope. The low-level builder returns `Refused` when
that path is too deep, even without diagnostic storage.

A source that fails verification gives `InvalidSource`. Checked edits
report `ResourceLimit` before building a put whose path alone would exceed
the table depth. A payload can add deeper tables and the total visit count
depends on the resulting document. These limits are checked again on the
finished output. Exceeding either gives `ResourceLimit`. Other output
verification failures give `Refused`. Discard scratch contents on any error.

## Inspecting and copying

A resolved Path borrows the schema and owns its text. get returns stored
and a variant containing the value: a scalar, a string view, an `Object`, a
`Sequence` or monostate. An omitted scalar can carry its declared default
while stored is false. A missing ancestor or element has no effective scalar
value. exists reports physical storage.

### Read tables, structs and vectors

A table or struct reads as an `Object`, and a vector or fixed array as a
`Sequence`. Both are views of the stored contents, so you can keep reading
from them without resolving a path from the root again.

```cpp
auto view = fbrequest::DocumentView::fromBytes(schema, bytes);
if (!view) return;
auto inventory = view->get("player.inventory");
if (!inventory || !inventory->stored) return;
const auto& items = std::get<fbrequest::Sequence>(inventory->value);
for (uint64_t i = 0; i < items.size; ++i) {
  auto item = items.get(i);
  if (auto* object = std::get_if<fbrequest::Object>(&item.value)) {
    auto name = object->get("name");       // A path relative to the item.
    auto owner = object->get("owner.id");  // Checked like any other path.
  }
}
```

- `Object::get(path)` gives the same result as reading the full path,
  including `stored`, scalar defaults and `activeMember`.
- `Object::getField(index)` reads `definition->fields()->Get(index)`. Use it
  to visit every field without looking up names.
- `Sequence::get(index)` reads one element. An index past `size` has no
  stored value. `type()` gives the declared type, including the element
  kind and the index of its object or enum.
- `DocumentView::root()` gives the root table as an `Object`.

An empty table or vector is stored. A missing one reads as monostate.

Like strings, these views borrow the source and the schema. Keep both alive
and unchanged. Free `get` verifies the source on every call, so use a
`DocumentView` for repeated reads. `Object` and `Sequence` cannot be
constructed directly.

To keep a table, copy it into its own buffer. `copyBuffer(object)` returns a
finished buffer with that table at the root, which `Value::table` accepts.
The usual copy rules and `CopyOptions` limits apply. Shared subtrees are
expanded, so set limits for untrusted documents. A struct cannot be the root
of a FlatBuffer and gives `InvalidArgument`. Copy struct and vector contents
by reading their members or elements.

### Scalar defaults

Table JSON preserves storage for every supplied scalar, including an
explicit default. An omitted field uses the default recorded in the
reflection schema. Generated readers instead use the compiled schema.
With `flatc` 25.12.19 we observed that `ulong = 18446744073709551615`
produced zero in the BFBS and `UINT64_MAX` in generated C++. The BFBS
alone cannot recover the original default.

When generating schemas, compare generated getters and `get` on a table
with omitted fields, especially for defaults above `INT64_MAX`. If they
disagree, write the intended value explicitly in every producer and avoid
deleting that field. Validate existing data before relying on omitted values.

For example, add this check to the producer's schema generation tests.
Use an empty root table constructed with the generated builder, and load
the BFBS emitted by the same build. Fail the build if the defaults differ.

```cpp
auto field = fbrequest::get(schema, emptyRootBytes, "maximum");
if (!field || field->stored) return false;
auto reflected = std::get_if<uint64_t>(&field->value);
return reflected && *reflected == GetRoot(emptyRootBytes.data())->maximum();
```

### Union identity

For `u.Second`, `Path::field()` describes `u`, `type()` is `Union`, and
`object()` describes the selected table. `selectedMember()` identifies
the exact enum entry for `Second`, even if another alternative uses that
table. Its `union_type()` describes the selected type. For `us[0].Second`,
the field is the vector and the type is its union element type. The selector
is null for an unqualified union or a path ending deeper in a member.
For inspection, `u.Text` selects a string and `us[0].Point.x` reads
a struct member. A string ends the path. Reading the unqualified union
also returns its active value. Only table alternatives support edits
through a selector.

Read `u` or `us[0]` to discover the actual alternative without naming one.
`ReadResult::activeMember` points to its enum entry, including `NONE` for
a reachable empty union. A selector mismatch reports the actual entry
with `stored == false`. A missing ancestor, an out-of-range index or a
non-union endpoint has a null active member. Both descriptors borrow the
schema. String values separately borrow the source buffer. When upgrading,
recompile callers and update two-element structured bindings of `ReadResult`
to include the new member or use named fields.

### Copies

`copyBuffer` returns a finished faithful copy and accepts `CopyOptions`.
`tryCopyTable` appends an unfinished root to a caller-owned builder.
The caller controls its allocator and final size, so `tryCopyTable`
takes only a pooling flag and cannot enforce the limits in `CopyOptions`.
Both functions refuse layouts that would lose data.

## Diffing two documents

`diff(before, after)` builds a patch that turns `before` into `after`. The
result is an ordinary `Request`, so you can serialize it, bind it to a schema
version, describe it or apply it with `edit`.

```cpp
auto before = fbrequest::DocumentView::fromBytes(schema, oldBytes);
auto after = fbrequest::DocumentView::fromBytes(schema, newBytes);
if (!before || !after) return;
auto delta = fbrequest::diff(*before, *after);
if (!delta) return report(delta.error());
auto result = fbrequest::edit(*before, delta->view());  // Equal to after.
```

Another overload takes a schema and two byte spans. Views of different schema
instances give `SchemaMismatch`.

**A delta only makes sense for the document it was built from.** Applying it
to another document is not a merge. It can fail, or succeed with a result that
matches neither input.

### What counts as equal

Two documents are equal when they store the same fields with the same values,
union members, and vector lengths and order. Equal documents give a patch
with no operations.

- A stored default differs from an omitted field. The exception is a union
  stored as `NONE`, which equals an omitted union.
- `0.0` differs from `-0.0`. NaNs compare by sign and payload, except that a
  signaling `float` NaN equals its quiet form.
- Layout, sharing, struct padding and the file identifier are ignored.

### What a delta contains

Tables are compared field by field, and a changed struct writes only its
changed members. A table below the root is replaced whole if everything it
stores changed.

A changed vector is edited by element or replaced whole, whichever makes the
smaller request:

- Elements of a sorted keyed vector are matched by key. Equal keys match in
  order. Other vectors are matched by content, and elements between matches
  by position.
- A matched table is edited in place, so `put rows[3].score 5` can be the
  whole delta. An element that moved becomes a delete and an insert.
- A vector that needs more than 32 operations is replaced whole. So are
  further vectors once a delta holds 128 operations inside vectors.
- A union vector cannot be put whole, so it is always edited by element. It
  can use all of the 128 operations that remain, unless it is inside another
  vector. So can a vector that is too large to replace within the limits. A
  union vector that needs more, or that is new and has no elements, makes the
  delta replace the enclosing table.

Deltas can contain `insert`, which readers older than 0.7 refuse. Appending
uses `put` instead.

Some changes have to repeat values that did not change:

- Requests cannot write a string or struct member of a union, a `vector64`
  or an array of structs on its own. When one of these changes, the delta
  replaces the nearest table that contains it.
- When edits exceed a limit, such as the operation count, the delta replaces
  a larger part of the document instead.

If the table to replace is the root, the delta is a single put with an empty
path. It is valid, but it has no text form, so `describe` gives `InvalidPath`.

### When a diff fails

`diff` applies any operations to `before` and compares the result with
`after` before returning. It returns an error instead of a delta that gives
anything else.

- `Refused`: either document stores content that a faithful copy refuses, such
  as fields the schema does not declare. This also applies where that content
  is unchanged or removed.
- `Refused`: `after` has a keyed vector whose keys an edit would refuse. Keys
  must be in order, or a subsequence of the keys at the same path in `before`.
- `ResourceLimit`: even replacing the whole document exceeds
  `DiffOptions::limits`. Applying the delta under stricter limits can also
  fail.

`path` names the table, vector or field at fault. It is empty for the root.

An edit can rebuild the document for each operation. A delta with hundreds of
scattered changes to a large document is therefore slow to build and apply.
Set `maxOperations` to get a replacement instead.

## Migrating from 0.8

Request version 0.9 in CMake. The C++ interfaces and the serialized formats are
unchanged. Building the library needs Targets 0.16.1.

## Migrating from 0.7

Rebuild dependents and request version 0.8 in CMake. `Object` and `Sequence`
can no longer be constructed by callers. `fbrequest --get` prints the contents
of tables, structs, vectors and arrays instead of their type or size. The
serialized request and replay envelope formats are unchanged.

## Migrating from 0.6

Version 0.7 changes C++ interfaces. Rebuild dependents and request version
0.7 in CMake. The serialized request and replay envelope formats are unchanged.

| Previous use | 0.7 replacement |
| --- | --- |
| `Legacy.hpp`, `Request.hpp` | Include the relevant headers above or `fbrequest/FlatbufferRequest.hpp` |
| `serialized::` | `fbrequest::wire::` |
| `FBREQUEST_WARN_DEPRECATED`, `FBREQUEST_NO_LEGACY_NAMES` | Remove these definitions |
| `optional<RequestParts>` from `split` | Use `expected<RequestParts, Error>` and inspect `error().position` for malformed text |
| `optional<Request>` or `optional<RequestView>` from `fromBytes` | Use `expected<Request, Error>` or `expected<RequestView, Error>` and check for `InvalidRequest` |
| `Value::encode()` | Build a typed request and persist its bytes |
| `verifyBuffer(pointer, bytes)` | Check the pointer and pass `*pointer` |
| `expected<void, Error>` from span-based `editInto` | Check the returned `expected<DocumentView, Error>` and release any borrows before builder reuse |
| `copyBuffer(schema, bytes, true)` | `copyBuffer(schema, bytes, {.useStringPooling = true})` |
| `optional<Path>` from `resolvePath` or `Path::append` | Use `expected<Path, Error>` and inspect `error()` on failure |
| `optional<ByteBuffer>` from `copyBuffer` | Check the returned `expected<ByteBuffer, Error>` and use `error().code` on failure |

For path lookup, `split` and raw request loading, use `auto` or
`std::expected<T, Error>` with the corresponding result type. Initialize
the result at the call site. For example, `expected<RequestView, Error>`
cannot be default constructed. An existing optional cannot accept the
whole result. Boolean checks, `has_value()`, `value_or()`, `*` and `->`
still work with the same value types. Compare paths
after checking both results, for example `a && b && *a == *b`. Direct
result equality requires equality for `Error`, which it does not supply.
Replace `result == std::nullopt` with `!result`. If a cache needs an empty
state, keep a separate optional and assign it a successful path. An
expected result has no `reset()` and cannot be assigned `std::nullopt`. Calling
`value()` on failure throws `std::bad_expected_access<Error>` in place
of `std::bad_optional_access`.

### Parse and edit finished bytes

Replace `parseFlatbufferRequest(&schema, text)` with `parse(schema, text)`.
The returned request owns its bytes. Keep it alive while using its view.
Given a reflection schema reference and an aligned source span, this
function replaces the old parse and apply sequence.

```cpp
std::expected<fbrequest::ByteBuffer, fbrequest::Error> update(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    std::string_view text) {
  auto request = fbrequest::parse(schema, text);
  if (!request) return std::unexpected(request.error());
  return fbrequest::edit(schema, source, request->view());
}
```

For a single use, `edit(schema, source, text)` combines these steps. Check
the result before consuming the finished bytes. A missing delete gives
`ErrorCode::NotStored`. The source stays unchanged on failure.

### Apply to a trusted table

Replace `applyRequest` with `tryApplyRequest` to distinguish a missing
delete from refusal. Here `sourceTable` points into a verified source,
`request` is an owning `Request`, and `builder` is independent scratch space.

```cpp
auto result = fbrequest::tryApplyRequest(
    builder, &schema, sourceTable, &request.serialized());
if (result.outcome == fbrequest::ApplyOutcome::Applied)
  fbrequest::finishBuffer(builder, schema, result.root);
```

On `NotStored` or `Refused` the builder is unchanged. Only finish an
applied root. The checked `edit` API handles verification and finishing.

### Copy without losing fields

The removed `copyTable` finished the builder itself and could drop data. For
owned finished bytes use `copyBuffer(schema, source)` and check the
result before accessing its bytes. To supply a builder, finish the successful copy once.

```cpp
flatbuffers::FlatBufferBuilder copy;
auto root = fbrequest::tryCopyTable(copy, schema, source);
if (!root.IsNull()) fbrequest::finishBuffer(copy, schema, root);
```

A null root leaves the builder unchanged. In either checked copy API,
failure means the source failed verification, could not be copied faithfully
or holds a table too wide to copy.
