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
