# Patch benchmark

Configure with `-DFBREQUEST_BUILD_BENCHMARKS=ON`, build the `PatchBenchmark`
target in Release and run it without arguments. Capture stdout as CSV.
Each row averages 20 applications of one pre-parsed patch, including
builder construction and finishing. The counting allocator measures the
destination builder only. Temporary builders and parser storage are excluded
from the allocation count. Compare multiple runs on the same machine.

## Baseline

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
