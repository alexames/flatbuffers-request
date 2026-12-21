# Benchmarks

Use a separate build directory for measurements. Enabling
`FBREQUEST_BUILD_BENCHMARKS` compiles a thread-local verification counter
into the library for `DocumentBenchmark`. Installing that configuration
would carry the counter into consumers. Disable install rules in this
build and use the default `FBREQUEST_BUILD_BENCHMARKS=OFF` for distribution.
The allocation tracker is linked only into `PatchBenchmark`.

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

A patch with 2 to 32 distinct root scalar puts now validates all payloads
before building the root once. Overlapping fields, nested paths and deletes
retain ordered execution. In a follow-up run on the same Windows host, the
1 MiB case averaged 615 microseconds for two independent puts and 641 for
four. Destination allocations stayed unchanged. Treat this as a local
observation since the benchmark also measures allocator and machine load.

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
