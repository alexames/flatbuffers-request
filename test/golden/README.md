# CLI golden fixture

These files drive `test/run_cli_golden.cmake` (registered as the
`fbrequest_cli_golden_{file,stdin,inplace}` ctest cases). Each mode applies the
same request to `input.bin` and byte-compares the tool's output to `expected.bin`.

| File | What it is |
|------|-----------|
| `input.json` | Human-readable source for `input.bin` (documentation only). |
| `input.bin` | The input flatbuffer: `{"i32": 10, "string": "hi"}` (schema `test/test_schema.fbs`). |
| `expected.bin` | Golden output of `fbrequest 'put i8 99' input.bin`, i.e. `{"i8": 99, "i32": 10, "string": "hi"}`. |

The goldens are byte-exact and therefore pinned to the FlatBuffers version the
library builds against (the `tryApplyRequest` layout is deterministic per version).
If FlatBuffers is bumped and the layout changes, regenerate them:

```bash
# input.bin from input.json (text schema)
flatc -b -o test/golden test/test_schema.fbs test/golden/input.json

# expected.bin from the built tool (binary reflection schema)
fbrequest -s <build>/flatbuffers/test_schema.bfbs 'put i8 99' \
    test/golden/input.bin -o test/golden/expected.bin
```

`put-i8.fbrq` contains `bindSchema(request.view(), "matcher/1")` for
`put i8 99` parsed against `test/test_schema.fbs` with FlatBuffers 25.12.19.
The CLI replay test compares its effect on `input.bin` with `expected.bin`.

The insertion envelopes use the same schema and identity. The frozen
fixtures exercise [old and new readers](../../docs/insertion.md).

| File | Request |
| --- | --- |
| `insert.fbrq` | `insert i32_vector[0] 7` |
| `insert-patch.fbrq` | `patch {put i32 21; patch {insert i32_vector[0] 9}}` |
| `insert-union.fbrq` | `insert number_vector[0].Integer {value:11}` |

`shared.fbrq` is a `matcher/1` envelope for a typed `put object` against
the same schema. To reproduce, create one string of 2,048 ASCII `a` bytes
and use its offset 2,304 times in the child TestSchema's `string_vector`.
Finish that table without an identifier, pass it to `Value::table`, and
bind the resulting request. The request fits in 64 KiB and the formatted
text exceeds the 4 MiB external description limit.

`put-nan-payload.fbrq` is a `matcher/1` envelope for a put of `f64` with the
bits `0x7ff8000000001234`. Text cannot spell this payload, so the diff tests
use it to check that `--diff` reports the field.
