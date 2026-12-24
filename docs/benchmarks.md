# Benchmarks

Use a separate build directory for measurements. Enabling
`FBREQUEST_BUILD_BENCHMARKS` compiles a thread-local verification counter
into the library for `DocumentBenchmark`. Installing that configuration
would carry the counter into consumers. Disable install rules in this
build and use the default `FBREQUEST_BUILD_BENCHMARKS=OFF` for distribution.
Only `PatchBenchmark` and `SubtreeBenchmark` link the allocation tracker.

## Wide tables

Run `DocumentBenchmark` with the benchmark build described above. The
Windows x64 MSVC Release measurements below compare `1a34016` (with
this benchmark file copied back) to the indexed implementation on the
same base. Each run reports the median of seven batches of 100 calls
after warmup. Each cell shows the median of six runs in microseconds
per call, alternating the order of the builds. The machine was shared
and busy, so compare cells within a row rather than across tables.
Eight-field tables, which never use an index, changed by less than the
run-to-run noise.

Dense tables store every integer field. Sparse tables store both ends.
Copies and edits reuse a verified view. Each edit puts the first field.

| Fields | Dense copy | Dense edit | Sparse copy | Sparse edit |
| ---: | ---: | ---: | ---: | ---: |
| 8 | 0.64 → 0.57 | 1.14 → 1.10 | 0.44 → 0.41 | 0.75 → 0.74 |
| 64 | 8.10 → 2.72 | 10.36 → 5.01 | 1.30 → 0.99 | 2.88 → 2.45 |
| 128 | 24.50 → 5.41 | 28.98 → 10.32 | 2.03 → 1.44 | 5.00 → 4.12 |
| 256 | 84.27 → 10.51 | 94.00 → 19.33 | 3.70 → 2.51 | 9.75 → 7.89 |
| 512 | 308.01 → 22.53 | 332.61 → 42.82 | 7.47 → 5.01 | 19.13 → 15.47 |
| 1024 | 1243.44 → 50.46 | 1264.70 → 87.30 | 14.59 → 10.13 | 37.99 → 30.90 |

The second workload uses a prepared patch of 64 distinct scalar puts
spread across 1,024 stored fields. The names are `x0` through `x1023`
in numeric or reverse numeric order. Neither order matches name sorting.
In-place timings include document verification. The nested row
describes a flat patch whose puts alternate between a 1,024-field root
and a 1,024-field child, as in `put x17 1; put c.x32 2`.

| Declaration order | Describe | In-place edit |
| --- | ---: | ---: |
| Unpadded | 110.69 → 24.82 | 1340.30 → 69.71 |
| Reversed | 111.30 → 24.87 | 1348.58 → 71.39 |
| Nested, alternating | 118.50 → 29.66 | |

The copy check compares populated slots with present declared fields.
Distinct field offsets in a trusted schema make the comparison exact.
Both passes are linear and need constant extra space.

Path lookup checks the field at the position implied by a table offset.
For a table with at least 32 fields a second miss on the same table
builds an index by field ID, while that table is among the last four
tables that missed. Repeated lookups check object identity and the full
offset. Each traversal retains at most four table indexes, with one
pointer per field. Validation and execution share them for a patch,
as do validation and description. One-off lookups, small tables, struct
byte offsets and schemas with more than 32,766 fields, whose offsets no
longer fit a vtable, keep the scan. No cache outlives the operation.

## Table parser reuse

An MSVC Release comparison on Windows x64 used three tables
(`A{x:int}`, `B{y:int}`, `R{a:A,b:B,rows:[A]}`) and a larger version
with 100 additional tables containing an integer, string and double
vector. Each sample warmed up once and averaged 40 calls. The rows
below give microseconds per call before and after preparing a private
parser once per request. Formatting includes `describe` and `format`.
Execution applies a prepared request to an empty document.

| Schema | 16 values | Parse | Format | Execute |
| --- | --- | ---: | ---: | ---: |
| Small | Repeated put of A | 139 → 24 | 148 → 38 | 8.5 → 8.6 |
| Small | Alternating A and B | 134 → 24 | 150 → 30 | 12 → 9.7 |
| Small | One list of A | 26 → 20 | 157 → 26 | 4.5 → 3.7 |
| Large | Repeated put of A | 3433 → 264 | 3099 → 274 | 8.5 → 7.3 |
| Large | Alternating A and B | 3115 → 253 | 2890 → 293 | 12 → 12 |
| Large | One list of A | 210 → 351* | 2750 → 367 | 3.5 → 3.9 |

Creating a parser and deserializing the schema alone cost about 6–7 µs
and 247–286 µs respectively in this comparison. Wall times vary with
machine load.

\* A later comparison did not reproduce this slowdown. It built the
library at cbeed4a, the commit before parser preparation, and at a5bab17,
a later main that also includes other parser changes (such as #249's
numeric handling), so it does not isolate parser preparation alone. Each
run took the median of 41 samples of 40 `parse` calls with the same
schemas, three runs per revision. The large list parse took 377–404 µs at
cbeed4a and 380–399 µs at a5bab17, mostly the schema load that both do
once per request. The small list parse took 28.5–29.2 µs and 31.7–34.9 µs.
Skipping the per-element root selection when the root is unchanged did
not measurably change either list case at a5bab17, so the parser still
selects the root for every element. Repeated puts took 196–201 → 36–39 µs
(small) and 5.6 ms → 363–373 µs (large).

The main savings
come from avoiding 15 redundant schema loads for separate puts and
list formatting. Execution does no parser setup. Keeping the parser
local to one call also bounds the lifetime of retained builder storage
and avoids shared mutable state or a persistent schema cache.

## Patch benchmark

Run the Release benchmark three times on the same machine. Supply the
usual dependency prefix or toolchain when configuring CMake.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DFBREQUEST_BUILD_BENCHMARKS=ON -DFBREQUEST_BUILD_TOOLS=OFF -DFBREQUEST_BUILD_TESTS=OFF -DFBREQUEST_INSTALL=OFF
cmake --build build --target PatchBenchmark DocumentBenchmark
for run in 1 2 3; do build/PatchBenchmark > "run-$run.csv"; done
```

Each document contains a 4 KiB or 1 MiB byte vector and a child table.
Patches contain one, two or four distinct root scalar writes, distinct
child writes, vector element writes, writes to a single field, or deletes
at index zero. Each phase has a warm-up, a separate memory sample and
20 timed iterations. Parsing includes creating and destroying the owned
request. Application uses a pre-parsed request and trusted root and
includes constructing, finishing and destroying a destination builder.

## Ordered subtree edits

Build the `SubtreeBenchmark` target in the same configuration and run it
three times. Each row measures 20 applications of pre-parsed requests
after a correctness check and a separate allocation sample. Time includes
producing and destroying owned output. All allocations, including output,
use the ordinary heap counter. Compare the four strategies within a row
group. The shared input is a small group beside a byte vector of the
specified size.

- Sequential checked edits supply the expected result.
- Ordered execution uses a root patch with each child path spelled out.
- The current executor receives one scoped patch.
- The prototype copies the group into its own builder, applies a local
  patch, then writes the finished table back once. The group is known to
  be present in this fixture. Timing includes extraction and building the
  replacement request. A general implementation would also need to find
  eligible subtrees and translate paths.

The benchmark checks verified output in a common traversal order and
compares output size with the sequential result for both pooling modes.
It writes one string four times, replaces two distinct child tables,
alternates deletion and indexed writes, and switches a union A to B to A.
The last two cases depend on the order of operations.

The initial comparison below predates the scoped optimization. Windows
x64 MSVC Release, median of three run means in microseconds,
pooling disabled. Peaks count requested bytes live simultaneously.

| Sibling | Work | Sequential | Current | Grouped | Sequential peak | Current peak | Grouped peak |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 64 B | Repeated | 6.51 | 6.12 | 7.63 | 1,392 | 2,104 | 3,116 |
| 4 KiB | Repeated | 7.38 | 6.60 | 7.15 | 14,654 | 16,416 | 11,659 |
| 4 KiB | Disjoint | 3.45 | 3.83 | 5.28 | 14,654 | 16,396 | 11,671 |
| 1 MiB | Repeated | 2,933 | 2,952 | 756 | 3,670,334 | 4,194,336 | 2,622,859 |
| 1 MiB | Disjoint | 1,557 | 1,852 | 804 | 3,670,334 | 4,194,316 | 2,622,871 |
| 1 MiB | Shift | 2,977 | 2,597 | 737 | 3,670,318 | 4,194,328 | 2,622,835 |
| 1 MiB | Union | 2,216 | 2,292 | 795 | 3,670,382 | 4,194,352 | 2,622,943 |

For four repeated writes beside 1 MiB of data, one patch used about
512 KiB more peak memory than four separate edits. Separate calls check
each intermediate document. To preserve atomicity, callers must retain
the original input and publish only the last successful result after
every edit has passed.

The original patch executor beat the prototype on time for both smaller
sizes in every scenario. At 1 MiB, grouping saved repeated copies.
Pooling retained the same direction, with repeated writes at 2,763
versus 787 microseconds for the large case. These samples bracket a
crossover for this fixture. They do not establish a universal threshold.

**Prototype limitations.** A missing delete followed by growing an
integer vector to ten elements under a 39-byte limit correctly reports
`ResourceLimit` at child 1, `items[9]`, for both patch strategies. Growth
at 40 bytes succeeds. But with `maxVectorBytes` zero, a string write
succeeds in the current executor while writing the group back charges
the unchanged integer vector and fails. A production optimization would
need to carry the original growth ledger through the group, preserve
failure precedence, and defer document-wide checks until completion.
It must also account for the enclosing path and live intermediates.

### Scoped string and scalar edits

The executor can now run a patch under one existing table child with
an untouched scalar vector sibling. It requires a string edit and only
allows string or scalar puts and deletes through existing tables. Each
operation still classifies the running child in order. The executor
reattaches the child once without charging inherited vectors as new
payloads. The general path handles shifts, composite writes, union
selectors, missing ancestors, additional root table references and
nested patches. Scalar-only batches retain their existing paths.

For four repeated string writes, the median of three MSVC Release runs
on Windows x64 with pooling disabled gave the following results.
Peaks count live requested bytes including the owned result.

| Sibling | Ordered µs | Scoped µs | Ordered peak | Scoped peak |
| --- | ---: | ---: | ---: | ---: |
| 64 B | 6.83 | 5.54 | 2,100 | 2,092 |
| 4 KiB | 6.73 | 5.17 | 16,412 | 11,264 |
| 1 MiB | 2,714 | 722 | 4,194,332 | 2,622,464 |

Small cases can lose. In a separate run the 64-byte case took 8.90 µs
scoped and 6.33 µs ordered. The savings for large siblings come from
avoiding intermediate copies. They depend on document shape and reuse.

## Memory counters

Only the benchmark executable replaces ordinary C++ scalar and array
allocation functions. During a sample it tracks requested sizes by
address on this thread, including standard containers, temporary builders
and parser allocations using those functions. A custom allocator tracks
destination builder storage separately. The parse result counts as
temporary because parsing has no destination builder. The collector aborts
on more than 4,096 simultaneous blocks or outstanding sampled allocations
at phase end. A startup check uses known overlapping allocations.

Each group reports counts, cumulative bytes and maximum live bytes.
Combined peak measures simultaneous live storage across both groups.
Timing disables tracking but retains allocator replacements. Prebuilt
inputs, stack, allocator overhead, over-aligned allocations, direct C
allocations and modules using separate heaps are outside the counts.
These figures do not measure process working set.

## Four-operation baseline before extending batching

Windows x64, Intel Core i9-14900HX, MSVC 19.44, Ninja Release
(`/O2 /Ob2 /DNDEBUG`), FlatBuffers 25.12.19. Times are medians of three
run means in microseconds. All three runs agreed on counts and bytes.
Parsing uses the same text at both sizes.

| Vector | Scenario | Phase | Mean us | Temp count | Temp bytes | Dest count | Dest bytes | Total bytes | Peak live bytes |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| 4 KiB | independent | parse | 2.84 | 33 | 2838 | 0 | 0 | 2838 | 1503 |
| 4 KiB | independent | apply | 1.50 | 6 | 300 | 2 | 6144 | 6444 | 6420 |
| 4 KiB | nested | parse | 3.25 | 37 | 2918 | 0 | 0 | 2918 | 1535 |
| 4 KiB | nested | apply | 4.05 | 23 | 24952 | 2 | 6144 | 31096 | 11288 |
| 4 KiB | vector | parse | 2.94 | 37 | 2918 | 0 | 0 | 2918 | 1535 |
| 4 KiB | vector | apply | 3.88 | 27 | 25016 | 2 | 6144 | 31160 | 11288 |
| 4 KiB | overlap | parse | 2.88 | 33 | 2838 | 0 | 0 | 2838 | 1503 |
| 4 KiB | overlap | apply | 4.21 | 30 | 25024 | 2 | 6144 | 31168 | 11288 |
| 4 KiB | sequential | parse | 1.77 | 21 | 1430 | 0 | 0 | 1430 | 1332 |
| 4 KiB | sequential | apply | 3.85 | 27 | 25016 | 2 | 6144 | 31160 | 11288 |
| 1 MiB | independent | apply | 218.76 | 6 | 300 | 2 | 1050624 | 1050924 | 1050900 |
| 1 MiB | nested | apply | 1191.14 | 23 | 4202872 | 2 | 1050624 | 5253496 | 2100248 |
| 1 MiB | vector | apply | 1131.22 | 27 | 4202936 | 2 | 1050624 | 5253560 | 2100248 |
| 1 MiB | overlap | apply | 1129.86 | 30 | 4202944 | 2 | 1050624 | 5253568 | 2100248 |
| 1 MiB | sequential | apply | 1106.22 | 27 | 4202936 | 2 | 1050624 | 5253560 | 2100248 |

With 1 MiB of data, nested writes allocate about 4 MiB outside the
destination, while distinct root writes allocate just 300 bytes there.
Measuring the destination alone would hide this difference.

## Batching writes to stored siblings

Four distinct scalar fields on the same child table or elements of the
same scalar vector can share one private intermediate. All targets must be
stored. The first put builds the intermediate. Later puts validate against
its current contents before overwriting their fixed-width slots. The final
copy still overlaps that buffer, so peak live memory stays flat.

The table compares the original four-operation baseline with three reruns
of the same benchmark after batching on the same host. Times are medians
of run means. The memory columns count temporary allocation bytes and the
combined live peak.

| Vector | Scenario | Before us | After us | Temp before | Temp after | Peak both |
|---|---|---:|---:|---:|---:|---:|
| 4 KiB | nested | 4.05 | 2.29 | 24952 | 6484 | 11288 |
| 4 KiB | vector | 3.88 | 2.01 | 25016 | 6500 | 11288 |
| 4 KiB | overlap | 4.21 | 4.21 | 25024 | 25024 | 11288 |
| 4 KiB | sequential | 3.85 | 3.42 | 25016 | 25016 | 11288 |
| 1 MiB | nested | 1191.14 | 465.81 | 4202872 | 1050964 | 2100248 |
| 1 MiB | vector | 1131.22 | 446.89 | 4202936 | 1050980 | 2100248 |
| 1 MiB | overlap | 1129.86 | 1091.30 | 4202944 | 4202944 | 2100248 |
| 1 MiB | sequential | 1106.22 | 1126.07 | 4202936 | 4202936 | 2100248 |

At the time of this comparison, repeated writes to one target and
sequential deletes stayed on the ordered path. Their allocation counts
and bytes were unchanged. See the later
[repeated delete measurements](#repeated-scalar-vector-deletes).

## Final writes in ordered patches

The last scalar write or deletion at the root, or an edit of one scalar
vector element there, can build directly into the caller's destination.
This requires successful classification of every operation, including
the last one. An earlier missing delete prevents publication. Nested
lists, composite final values and roots with union discriminators keep
the final deep copy to preserve field order and pooling. Stored sibling
batches keep their private intermediate through the final copy.

For the baseline, build commit `496589e` with the same options as above.
It includes the counters before enabling direct final writes. The
`scratch_written` column counts the finished size of each newly built
intermediate once. `output_written` counts the finished destination size.
Their sum measures serialized document bytes written. It excludes builder
reallocation copies, in-place scalar stores, and reads. The scratch counter
is compiled into the library only in benchmark builds.

These are medians of three runs on the same Windows x64 Release setup.
Peak is combined live allocation bytes. Overlap writes the same scalar
repeatedly. Sequential deletes repeatedly remove element zero.

| Vector | Scenario | Edits | Written before | Written after | Peak before | Peak after | Before us | After us |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| 4 KiB | overlap | 1 | 8336 | 4168 | 11288 | 6160 | 1.48 | 1.04 |
| 4 KiB | overlap | 4 | 20840 | 16672 | 11288 | 11280 | 5.42 | 4.23 |
| 4 KiB | sequential | 1 | 8328 | 4164 | 11288 | 6156 | 1.37 | 0.94 |
| 4 KiB | sequential | 4 | 20812 | 16652 | 11288 | 11276 | 4.38 | 3.88 |
| 1 MiB | overlap | 1 | 2097296 | 1048648 | 2100248 | 1050640 | 476.96 | 237.18 |
| 1 MiB | overlap | 4 | 5243240 | 4194592 | 2100248 | 2100240 | 1108.87 | 949.11 |
| 1 MiB | sequential | 1 | 2097288 | 1048644 | 2100248 | 1050636 | 443.95 | 240.88 |
| 1 MiB | sequential | 4 | 5243212 | 4194572 | 2100248 | 2100236 | 1223.13 | 1012.69 |

One-child patches avoid the entire intermediate. Longer lists save one
full document write but still keep consecutive intermediate buffers alive
together, so their peak changes little. Reusing scratch capacity could
reduce allocations further, but would still require separate live storage
for the current input and next result. Sharing subtrees across buffers
would require changing the self-contained output representation.

## Historical baseline

The original fixture below had no child table and tracked only the
destination. Keep these timings separate from the current workload.

On Windows x64 with MSVC in Release, before batching, one sample with a
1 MiB byte vector gave the following mean microseconds per patch.

| Edits | Independent scalar puts | Repeated writes to one field | Sequential deletes at index zero |
|---|---:|---:|---:|
| 1 | 1041 | 863 | 451 |
| 2 | 1342 | 1291 | 638 |
| 4 | 2232 | 2460 | 1529 |

All scalar cases allocated 2,621,440 destination bytes. The growth in elapsed
time with constant destination allocation makes the repeated intermediate
copies worth investigating. Timings are observations, not test thresholds.
The 4 KiB cases also emitted by the benchmark expose overhead on small inputs.

## Independent scalar writes

A patch with 2 to 32 distinct root scalar puts validates all payloads
before building the root once. At the time of this measurement,
overlapping fields, nested paths and deletes retained ordered execution. In a follow-up run on the same Windows host, the
1 MiB case averaged 615 microseconds for two independent puts and 641 for
four. Destination allocations stayed unchanged. Treat this as a local
observation since the benchmark also measures allocator and machine load.

## In-place scalar writes

`InPlaceBenchmark` times one `put i32 7` on a root holding a vector of
keyed tables as a checked `edit`, as `editInPlace`, and as verification
alone. Each cell is the median of three runs, each the median of 15
batches, on a Windows x64 MSVC Release build:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DFBREQUEST_BUILD_BENCHMARKS=ON -DFBREQUEST_BUILD_TOOLS=OFF -DFBREQUEST_BUILD_TESTS=OFF -DFBREQUEST_INSTALL=OFF
cmake --build build --target InPlaceBenchmark
for run in 1 2 3; do build/InPlaceBenchmark > "in-place-$run.csv"; done
```

With a Visual Studio generator, drop `-G Ninja`, build with
`--config Release` and run `build/Release/InPlaceBenchmark.exe`.

| Rows   | Bytes   | `edit` µs | `editInPlace` µs | Verify only µs |
| ------ | ------- | --------- | ---------------- | -------------- |
| 0      | 28      | 0.82      | 0.74             | 0.09           |
| 1,000  | 16,032  | 282.3     | 103.2            | 31.4           |
| 40,000 | 640,032 | 10,441.0  | 3,871.4          | 1,271.2        |

Beyond verification, `editInPlace` walks the whole document once to
refuse shared or overlapping targets and anything a copy could not keep.
That walk costs about twice as much as verification.

## Verification reuse

Build the `DocumentBenchmark` target with `FBREQUEST_BUILD_BENCHMARKS=ON`
and run it without arguments. It measures 16 reads through resolved paths,
16 finished copies or 16 edits alternating two builders. The source is a
vector of tables, each holding a scalar. Each edit puts a root scalar.
View timings include the initial verification. A benchmark-only counter
in `verifyTableStructure` checks the expected number of passes. It excludes
copy fidelity checks, request validation and path traversal.

Windows x64, Core i9-14900HX, MSVC 19.44 Release, FlatBuffers 25.12.19.
Times are median microseconds per 16-operation loop over three runs of
ten loops each, following one warm-up loop.

| Tables | Operation | Span passes | View passes | Span us | View us |
|---:|---|---:|---:|---:|---:|
| 32 | Read | 16 | 1 | 7.42 | 1.02 |
| 32 | Copy | 16 | 1 | 48.92 | 41.24 |
| 32 | Edit | 32 | 17 | 58.96 | 49.88 |
| 2048 | Read | 16 | 1 | 397.01 | 24.06 |
| 2048 | Copy | 16 | 1 | 3059.44 | 2561.88 |
| 2048 | Edit | 32 | 17 | 3329.20 | 2804.79 |

The largest gain was in repeated reads. Edits still rebuild the document
and verify each output. The 2,048-table edit times overlapped across runs.
The pass counts are deterministic. Timings depend on the machine and load.

## Checked edit limits

`PatchBenchmark` also runs `editInto` with `Limits::external()` on the
nested scalar and sequential delete scenarios. The `checked` phase
includes source verification. The `late-limit` phase lowers `maxOutputBytes`
to one byte below the finished size. The `builder-limit` phase leaves
the output allowance unchanged and sets `maxBuilderBytes` to 2 KiB.
Both refusal phases require `ResourceLimit` and an empty destination.

Here are the measured peaks in bytes for four operations. Counts matched
across three Windows x64 MSVC Release runs. The live peak includes the
destination. Scratch writes sum finished patch intermediates and exclude
the private final builder.

| Vector | Operations | Checked peak | Late-limit peak | Builder-limit peak | Checked scratch writes | Published bytes |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 4 KiB | Nested writes | 11,288 | 11,288 | 1,036 | 4,164 | 4,164 |
| 4 KiB | Sequential deletes | 9,280 | 6,156 | 1,080 | 0 | 4,160 |
| 1 MiB | Nested writes | 2,100,248 | 2,100,248 | 1,036 | 1,048,644 | 1,048,644 |
| 1 MiB | Sequential deletes | 2,098,240 | 1,050,636 | 1,080 | 0 | 1,048,640 |

The one-byte output shortfall allows the private final document to finish
before the size check fails. Nested writes also build an intermediate.
The repeated deletes need none. With the 2 KiB capacity limit, both
scenarios stopped before completing their first buffer.
The destination allocator saw no allocations
on either refusal. These measurements exclude the source and prebuilt
request. See [edit budgets](design.md#edit-budgets) for the distinction
between live construction capacity and total memory.

## Repeated scalar vector deletes

A root patch that repeatedly deletes the same scalar vector index removes
one contiguous range. For example, deleting index 1 twice from `[1,2,3,4]`
leaves `[1,4]`. The executor checks the first delete and sibling fidelity,
checks that the entire range exists and compares every remaining operation
and path before emitting the result once. A short vector, changing indices,
mixed operations, nested patches, wide offsets and roots with union
discriminators keep the ordered path.

Run `PatchBenchmark` as above and select `sequential,4` rows. These are
medians of three runs of 20 iterations on Windows x64, MSVC 19.44 Release,
against `04b1f0c`. The four deletes target index zero. Scratch bytes count
finished intermediate documents. The checked path still stages the final
document under the external builder budget.

| Vector | Phase | Before (us) | After (us) | Scratch before (bytes) | Scratch after (bytes) |
| --- | --- | ---: | ---: | ---: | ---: |
| 4 KiB | apply | 4.13 | 1.45 | 12,492 | 0 |
| 4 KiB | checked | 5.21 | 2.32 | 12,492 | 0 |
| 1 MiB | apply | 1,045.89 | 298.66 | 3,145,932 | 0 |
| 1 MiB | checked | 1,311.26 | 615.16 | 3,145,932 | 0 |

## Diffing vectors

`DiffBenchmark` compares editing a vector by element with replacing it.
Build it as described under [Patch benchmark](#patch-benchmark). Each vector
has 10,000 elements: integers, short strings or keyed three-field tables.
Changes are spread evenly. These are medians of 5 to 101 runs on Windows x64,
MSVC 19.44 Release. Sizes are in bytes and times in milliseconds. A diff
includes one trial edit and the comparison with the result.

| Vector | Elements | Delta | Replacement | Diff | Apply delta | Apply replacement |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| numbers | 1 changed | 112 | 50,112 | 0.76 | 0.05 | 0.49 |
| numbers | 8 changed | 372 | 50,112 | 1.00 | 0.10 | 0.49 |
| numbers | 32 changed | 1,280 | 50,112 | 1.11 | 0.08 | 0.43 |
| numbers | 64 changed | 50,112 | 50,112 | 2.04 | 0.41 | 0.41 |
| numbers | 1 inserted | 112 | 50,120 | 0.57 | 0.01 | 0.42 |
| numbers | 8 inserted | 372 | 50,152 | 0.98 | 0.10 | 0.48 |
| numbers | 32 inserted | 1,280 | 50,272 | 1.26 | 0.22 | 0.41 |
| numbers | 64 inserted | 50,432 | 50,432 | 1.69 | 0.39 | 0.40 |
| names | 1 changed | 124 | 167,336 | 1.67 | 0.49 | 1.23 |
| names | 8 changed | 464 | 167,336 | 3.83 | 2.11 | 1.22 |
| names | 32 changed | 1,640 | 167,336 | 10.25 | 7.53 | 1.23 |
| names | 64 changed | 167,336 | 167,336 | 4.46 | 1.23 | 1.24 |
| names | 1 inserted | 124 | 167,356 | 1.27 | 0.46 | 1.27 |
| names | 8 inserted | 464 | 167,468 | 4.12 | 2.31 | 1.21 |
| names | 32 inserted | 1,640 | 167,872 | 9.37 | 7.49 | 1.28 |
| names | 64 inserted | 168,404 | 168,404 | 3.18 | 1.15 | 1.23 |
| rows | 1 changed | 116 | 700,104 | 11.50 | 6.02 | 7.57 |
| rows | 8 changed | 404 | 700,104 | 30.58 | 22.43 | 7.53 |
| rows | 32 changed | 1,408 | 700,104 | 88.70 | 83.68 | 7.37 |
| rows | 64 changed | 700,104 | 700,104 | 19.69 | 7.66 | 8.26 |
| rows | 1 inserted | 172 | 700,180 | 10.62 | 5.91 | 7.84 |
| rows | 8 inserted | 848 | 700,664 | 30.53 | 21.86 | 7.55 |
| rows | 32 inserted | 3,176 | 702,344 | 89.01 | 86.21 | 7.60 |
| rows | 64 inserted | 704,584 | 704,584 | 15.90 | 7.38 | 7.64 |

Element edits make far smaller requests. Past the first few changes to
strings or tables they are slower to apply, because each operation rebuilds
the document. The limit of 32 operations for each vector caps that cost at
about 11 times a replacement in these runs. With 64 changes, the delta is
the replacement. A document with several changed vectors can use up to 128
operations, for about four times that cost.
