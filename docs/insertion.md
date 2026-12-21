# Proposed indexed vector insertion

This is a design for [#171](https://github.com/alexames/flatbuffers-request/issues/171).
Implementation and the compatibility matrix are tracked in
[#196](https://github.com/alexames/flatbuffers-request/issues/196). Review the semantics and the
reader compatibility tests before changing the wire schema.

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

Provide `insert(schema, path, value)`, `insert(resolvedPath, value)` and
`PatchBuilder::insert` for the same typed element kinds as `put`. Use
the same path rules as other builder writes. Parsing, typed construction
and description must agree on the element, selector and index. Reject a
partial typed or textual element identically. Formatting must reparse to
the same effect.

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
whole patch, including edits to other fields. A failed child reports its
relative path and zero-based operation stack. A final document failure
has no synthetic child index. Never publish a partial result.

## Wire decision and rollout

Append `Insert` as union tag 4 after `Put` (1), `Patch` (2) and
`Delete` (3). Give it its own table with `offsets:[uint32]` and
`payload:[ubyte]`, both required. Keep the existing root, old fields,
and `FBRQ` envelope. Executing an insert as an overwrite would silently
lose an element. Never encode insertion as a flag on Put.

The schema ID identifies the document schema. It does not negotiate
request features. Send insertions only after the reader advertises support
for tag 4. Otherwise report an unsupported operation to the sender.
Existing readers reject unknown root tags during request loading.
A generated verifier or envelope loader can accept an unfamiliar nested
tag. Checked application must still refuse the entire patch before any
write. Do not rely on generated verification alone for compatibility.

Before enabling writers, run this matrix in both directions using a
frozen pre-insertion reader and the new reader.

- Replay the existing `WireCompatibility` fixture as raw bytes and as a
  bound envelope. Preserve old indexed overwrite and delete behavior.
- Freeze new fixtures for a standalone insertion, nested insertion after
  a valid write and a union insertion. Verify old-reader rejection with
  untouched input, destination and output file. Test identity mismatch.
- Compare typed, text, described and replayed results with a sequential
  vector model at every boundary above. Verify generated readers, key
  lookup, alignment and pooling. Exercise limit equality and one past,
  malformed offsets, missing payloads, failed children and rollback.
