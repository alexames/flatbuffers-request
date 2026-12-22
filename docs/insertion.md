# Indexed vector insertion

Version 0.7 introduces `insert` for one element at a time. The
[design review](https://github.com/alexames/flatbuffers-request/pull/188)
covers ordering and reader compatibility.

## One element per operation

In a vector of length N, `insert xs[i] value` places the new element
before the old element at i. Evaluate i against the document produced by
all preceding operations. Retain the prefix and shift the suffix up by one.

| Starting vector | Request | Result |
| --- | --- | --- |
| `[10,30]` | `insert xs[0] 5` | `[5,10,30]` |
| `[10,30]` | `insert xs[1] 20` | `[10,20,30]` |
| `[10,30]` | `insert xs[2] 40` | `[10,30,40]` |
| `[10,30]` | `insert xs[3] 40` | `InvalidPath`, unchanged |
| Missing or empty | `insert xs[0] 10` | `[10]` |
| `[10,30]` | `patch {insert xs[1] 20; delete xs[2]}` | `[10,20]` |

An absent vector on a present table has length zero. A missing ancestor or
inactive enclosing union member gives `NotStored`. Never synthesize parents
or padding. A negative or unrepresentable index fails during construction.
The checked application tests the upper bound, since it requires the
current length. Inserting into a fixed array, a wide-offset vector, a
discriminator vector or a path that continues into the element is invalid.

Use the same element payload and conversion rules as an indexed put.
Require a complete struct, including arrays, because no previous image
exists to merge with. For a union vector the member selector follows the
index, as in `insert choices[1].Item {x:3}`. Support table alternatives
with a known nonzero tag. Shift both vectors in lockstep, preserving
untouched members. Reject unsupported new alternatives. Preserve forced
alignment, field presence and the requested string pooling policy.

## Struct values in typed applications

Use a typed member write for a partial edit. For example,
`put("points[0].position.coords[0]", 7)` preserves the rest of the point.
For insertion or vector replacement, parse complete struct values and
append their request views. The [installed drawing example](../examples/installed/structs.cpp)
builds both operations from integer coordinates, combines them with a
member edit, and checks the result against a partial map and formatted
replay. Its text adapter only interpolates integers into a fixed schema.

| Destination | Required value | Effect |
| --- | --- | --- |
| Struct field or existing vector element | Map of selected members | Merge recursively. A nonempty scalar array prefix preserves the suffix. |
| Inserted element | Complete map | Supply every nested field and every element of each fixed scalar array. |
| Whole vector | List of complete maps | Replace in order. An empty list clears the vector. |

Unknown or duplicate names fail at any depth. An empty map is accepted
for an indexed struct put. Arrays of structs cannot be written through
these maps. A complete value containing such an array is unsupported.

### Decision on typed maps

Defer a general struct constructor on `Value`. The smallest candidate
is an owned sequence of name/value pairs. Keep duplicates until validation
so the caller sees an error for a repeated name. Allow nested sequences
and scalar spans. Use the operation and resolved destination to select
the rules above. A single map type could then cover merge and insertion,
but it could not guarantee completeness before the schema is known.
A vector replacement would also need an unambiguous list of maps,
including an empty list distinct from a scalar vector or table list.

That representation adds recursive storage, deep copying and a second
way to construct every nested value. The example only needs typed
member edits and complete points. A schema-specific adapter can check
array lengths at compile time and keep the public interface small.
Revisit an owned map if callers need to assemble arbitrary reflected
members at runtime without generating text.

Any future constructor should copy names and contents immediately,
validate names, ranges, shapes and completeness against the destination
schema, and emit the existing FlexBuffers maps and lists. Raw C++ struct
bytes cannot express omitted members or establish schema identity.
Use reflected offsets and alignment when building the destination.
Native padding and alignment are properties of the caller's type.
Existing requests require no wire changes.

## Construction and execution

Use `insert(schema, path, value)`, `insert(resolvedPath, value)` and
`PatchBuilder::insert` for scalar, string and table elements. Use text
for complete structs. The same path rules apply as for other builder
writes. For example, this request inserts a score, then updates the
element that shifted to the right.

```cpp
auto request = fbrequest::PatchBuilder(schema, "player")
    .insert("scores[1]", 20)
    .put("scores[2]", 31)
    .finish();
```

Check the result of `finish()` before borrowing its view. The stored
request serializes each index exactly as supplied. Replay evaluates
each index against the current document.

Charge one operation, the full composed path and all request bytes.
Check N + 1 for overflow before multiplication. Check the new element
storage against `maxVectorBytes`, including both vectors of a union.
Charge the growth and inserted payload's new vectors against the aggregate
output budget. Check finished size and verifier limits as for put.
Return `ResourceLimit` on a failed budget check.

Insertion is an ordering barrier for batching and cached indices.
For `patch {insert xs[1] 20; put xs[2] 31}` on `[10,30]`, the result
is `[10,20,31]`. A vector changed by insertion must have nondecreasing
keys at checked completion. Allow duplicates and temporary inversions
repaired later in the patch. Never sort. A bad final order fails the
whole patch, including edits to other fields. Use `edit` or `editInto`
to enforce final key order. Low-level `tryApplyRequest` can return
`Applied` for an unsorted result. Its caller must check ordering before
publishing the document. A failed child reports its
relative path and zero-based operation stack. A final document failure
has no synthetic child index. Never publish a partial result.

## Wire decision and rollout

`Insert` uses union tag 4 after `Put` (1), `Patch` (2) and
`Delete` (3). Its table has `offsets:[uint32]` and
`payload:[ubyte]`, both required. The root, older fields and `FBRQ`
envelope retain their layout. Executing an insert as an overwrite would silently
lose an element. Never encode insertion as a flag on Put.

The schema ID identifies the document schema. It does not negotiate
request features. Send insertions only after the reader advertises support
for tag 4. Otherwise report an unsupported operation to the sender.
Existing readers reject unknown root tags during request loading.
A generated verifier or envelope loader can accept an unfamiliar nested
tag. Checked application must still refuse the entire patch before any
write. Do not rely on generated verification alone for compatibility.

### Compatibility checks

Linux GCC CI runs `test/InsertCompatibility.cpp` twice. The normal suite
uses the current reader. A separate build uses the v0.6.0 library and its
own generated wire header. Both builds load the same document schema
and frozen raw and bound requests.

To reproduce after a Linux build with the default vcpkg dependencies,
run from the repository root with the release commit available locally.

```sh
git worktree add --detach build/reader-src 0782d788970df91606dc6cb0a043aa39a8bdc80c
cmake -G Ninja -S test/compatibility -B build/compat \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$PWD/build/vcpkg_installed/x64-linux" \
  -DREADER_SOURCE="$PWD/build/reader-src" \
  -DTEST_SCHEMA="$PWD/build/flatbuffers/test_schema.bfbs"
cmake --build build/compat --target ReplayCompatibility
ctest --test-dir build/compat --no-tests=error --output-on-failure
git worktree remove build/reader-src
```

| Fixture | Pre-insertion reader | Current reader |
| --- | --- | --- |
| Legacy put, overwrite and delete | Applies | Applies |
| Standalone and union insertion | Rejects root tag | Applies |
| Insertion nested after a valid write | Loads, then refuses the patch atomically | Applies in order |
| Different envelope identity | `SchemaMismatch` | `SchemaMismatch` |

The v0.6.0 checked editor reports an unknown nested tag as
`ResourceLimit` during its limits walk. The low-level call refuses the
patch and leaves the builder empty. This release predates CLI replay.

When adding a wire operation, keep the frozen fixtures and pin the last
reader without that operation by full commit in CI and these commands.
Update the release-specific API calls and tag assertions in the shared
test with the corresponding compile definition in the compatibility build.
