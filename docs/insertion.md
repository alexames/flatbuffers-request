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

`test/InsertCompatibility.cpp` runs against either the current library or
the pre-insertion reader at `54119d5`. To reproduce the latter, add the
test source to that checkout's test target and copy the three
`test/golden/insert*.fbrq` files into its golden directory.

| Fixture | Pre-insertion reader | Current reader |
| --- | --- | --- |
| Legacy put, overwrite and delete | Applies | Applies |
| Standalone and union insertion | Rejects root tag | Applies |
| Insertion nested after a valid write | Loads, then refuses the patch atomically | Applies in order |
| Different envelope identity | `SchemaMismatch` | `SchemaMismatch` |

Check raw request bytes and bound replay. For CLI compatibility, run the
older `fbrequest` with `--replay matcher/1` and `-i` against a copy of
`test/golden/input.bin` for each new fixture. Expect exit 1 and identical
input bytes. The stored envelopes are independent of the current writer.
