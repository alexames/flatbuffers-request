# flatbuffers-request

Reflection-driven **put / insert / patch / delete** requests for [FlatBuffers](https://github.com/google/flatbuffers) binaries.

Given a FlatBuffers reflection schema (`.bfbs`) and an existing buffer, `flatbuffers-request` parses a small textual request language and applies it — producing a **new, valid buffer** with a field set, a subtree merged, or an element removed. It works entirely through the FlatBuffers reflection API, so it operates on reflected tables without generated per-type code. See the [grammar and supported types](docs/grammar.md) for restrictions.

```text
put player.stats.health 100
patch player { put name "Aria" ; delete title }
delete inventory[3]
```

> Status: **0.7.0 development**, extracted from the [Composer](https://github.com/alexames) engine's editor. Tables, vectors, unions, strings, scalars, enums and structs are supported, including fixed-size arrays of scalars inside a struct and vectors of structs, edited by member, by element or whole (see [CHANGELOG.md](CHANGELOG.md)).

## Migrating from 0.6

The 0.7 C++ API removes deprecated entry points and the global
`serialized` alias. Rebuild callers and use `fbrequest::wire` for generated
types. The request and replay wire formats are unchanged. See the
[migration guide](docs/api.md#migrating-from-06) for replacements and
the new checked path, text splitting, request loading, copy and edit results.

## Install (vcpkg)

`flatbuffers-request` is published through the [`alexames/vcpkg-registry`](https://github.com/alexames/vcpkg-registry). Add it to your registry configuration and manifest:

`vcpkg-configuration.json`
```json
{
  "registries": [
    {
      "kind": "git",
      "repository": "https://github.com/alexames/vcpkg-registry",
      "baseline": "<latest-baseline>",
      "packages": ["flatbuffers-request", "targets"]
    }
  ]
}
```

`vcpkg.json`
```json
{ "dependencies": ["flatbuffers-request"] }
```

Then, in CMake:
```cmake
find_package(FlatbuffersRequest CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE FlatbuffersRequest::FlatbuffersRequest)
```

## Usage

Include `fbrequest/FlatbufferRequest.hpp`. The [complete C++ example](examples/installed/main.cpp)
creates a schema and buffer, checks replay identity, then edits and reads the result.
See the [API guide](docs/api.md) for ownership, failures and limits and
the [benchmark notes](docs/benchmarks.md) for performance measurements.

For an owned, finished buffer use the checked C++23 API.

~~~cpp
auto result = fbrequest::edit(schema, inputBytes, "put player.health 100");
if (!result) {
  report(result.error().message);
  return;
}
save(*result);
~~~

Here schema is a verified reflection schema reference and inputBytes is an
aligned byte span. To reuse a request, call fbrequest::parse once and pass
its view to edit. For double buffering, editInto accepts an independent
scratch builder. Swap buffers only on success.

### Untrusted documents and requests

The default `Limits{}` leaves construction capacity unrestricted, and its
request caps are sized for trusted input. A small document can reference
one subtree many times, so even `put x 1` can expand it into a far larger
copy. For documents or requests you do not control, pass
`Limits::external()` to every `parse`, `edit`, `editInto`, `copyBuffer` and `describe`
call. To tune it, bound both halves: the request caps (`maxRequestBytes`,
`maxOperations`, `maxPathDepth`, `maxPatchDepth`) apply when parsing and
replaying. `maxOutputBytes` and `maxBuilderBytes` apply to checked edits
and copies. `maxVectorBytes` additionally limits each new, replaced or
grown vector during editing. For `describe`, `maxDescriptionBytes` caps
formatted text. Its separate builder allowance can run out first when
many table values share the same storage.

~~~cpp
const auto limits = fbrequest::Limits::external();
auto request = fbrequest::parse(schema, text, limits);
if (!request) {
  report(request.error().message);
  return;
}
auto result =
    fbrequest::edit(schema, inputBytes, request->view(), {.limits = limits});
~~~

For a faithful copy, use
`fbrequest::copyBuffer(schema, inputBytes, {.limits = limits})`.
The same options work with a verified document view.

An edit that would exceed a cap fails with `ResourceLimit` instead of
growing without bound. These limits do not cover the source document or
general parser storage. Cap the bytes you read before calling in. The CLI
equivalent is `--external-limits`. See
[diagnostics and budgets](docs/api.md#diagnostics-and-budgets) for each cap.

### Programmatic requests

Call `fbrequest::put`, `fbrequest::insert` or `fbrequest::remove` with a
schema and path. Typed writes support scalars, strings and finished tables.
A put can also replace a whole scalar or string vector from a span. PatchBuilder accepts an optional scope and records
the first construction error so finish cannot return a partial patch.

~~~cpp
auto request = fbrequest::PatchBuilder(schema, "player")
    .put("health", 100)
    .put("name", "Alex")
    .remove("poisoned")
    .finish();
~~~

### Low-level builder API

```cpp
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/reflection.h"

// `schema` is a reflection::Schema* (load a .bfbs via reflection::GetSchema).
// `current` is an existing FlatBuffers binary that matches that schema.
void bump_health(const reflection::Schema* schema,
                 const std::vector<uint8_t>& current) {
  auto request = fbrequest::parse(*schema, "put player.health 100");
  if (!request) return;  // malformed request

  flatbuffers::FlatBufferBuilder fbb;
  const auto applied = fbrequest::tryApplyRequest(
      fbb, *schema, *flatbuffers::GetAnyRoot(current.data()), request->view());
  if (applied.outcome != fbrequest::ApplyOutcome::Applied) return;
  fbrequest::finishBuffer(fbb, *schema, applied.root);

  // fbb.GetBufferPointer() / fbb.GetSize() now hold the updated buffer.
}
```

The public API is in namespace `fbrequest` ([include/fbrequest/FlatbufferRequest.hpp](include/fbrequest/FlatbufferRequest.hpp)):

| Function | Purpose |
|----------|---------|
| parse, split, tokenize | Parse an owning request, inspect tokens or preserve partial text. |
| edit, editInto | Verify and finish an edit into owned bytes or reusable scratch storage. |
| put, insert, remove, PatchBuilder | Build typed requests and ordered patches. |
| resolvePath, get, exists | Inspect a reflected path, value and storage presence. |
| verifyBuffer, tryCopyTable, copyBuffer | Verify or faithfully copy reflected data. |
| bindSchema, readBound | Carry an application version with saved requests. |
| `tryApplyRequest(fbb, schema, source, request)` | Apply a parsed request to `source`, building the result into `fbb` only where every operation makes the edit it names. Answers `Applied`, `NotStored` (missing delete target or insertion parent) or `Refused`. |
| `finishBuffer(fbb, schema, root)` | Finish a successful edit with the identifier declared by the schema, even for an untagged input. |

## Request language

See [docs/grammar.md](docs/grammar.md) for the full grammar. In brief:

- **`put <path> <value>`** — set a scalar, string, table, union member, struct, vector, or vector element, or a member of a struct or of an element of a vector of structs. Missing intermediate objects/elements are created; vectors grow (zero/empty-padded) as needed.
- **`insert <path> <value>`** — [insert one vector element](docs/insertion.md) at an index from zero through the current length. Requires a reader supporting operation tag 4.
- **`delete <path>`** — remove a field, a whole vector, or one vector element. Deleting something the buffer does not store builds nothing and answers `NotStored`.
- **`patch <path> { <op> ; <op> ; ... }`** — apply a sequence of operations relative to the object at `<path>` (empty path patches the target directly). Patches nest.

Paths are dotted field names with `[i]` for vector indices and `.MemberName` for union members, e.g. `number.Integer.value`, `object_vector[2].name`.

## Command-line tool

The `tools` feature builds `fbrequest`, a Unix-style CLI that applies one request
to a FlatBuffers binary — reading from a file or stdin, writing to stdout, a
file, or in place:

```bash
fbrequest -s player.bfbs 'put stats.health 100' < player.bin > player2.bin
fbrequest -s player.bfbs -i 'delete title' player.bin        # edit in place
```

It takes the binary reflection schema (`.bfbs`) as `--schema`. Add
`--external-limits` for untrusted input. See
[docs/cli.md](docs/cli.md) for the full reference. Install it via vcpkg with the
`tools` feature, or build from source with `-DFBREQUEST_BUILD_TOOLS=ON`.

## Building from source

Requires a little-endian target, a C++23 compiler with exceptions enabled,
CMake ≥ 3.21, Python 3 for Targets 0.15 input checks, and vcpkg (for the
`flatbuffers` and `targets` dependencies). The library reads request paths as native
32-bit offsets and writes scalar images in native byte order. Builds for
other byte orders fail at compile time.

```bash
cmake --preset default            # Ninja + vcpkg toolchain
cmake --build build
ctest --test-dir build --output-on-failure
```

Or with Visual Studio: `cmake --preset vs && cmake --build build --config Release`.

`VCPKG_ROOT` must point at your vcpkg checkout (the presets read it for the toolchain file).

Top-level builds enable tests and the CLI by default. With the vcpkg
toolchain, CMake requests the corresponding manifest features automatically.
Both presets and manual builds use the same options. For a library-only
build with Ninja, run the following from a shell with `VCPKG_ROOT` set.

```bash
cmake -S . -B build-lib -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DFBREQUEST_BUILD_TESTS=OFF -DFBREQUEST_BUILD_TOOLS=OFF
cmake --build build-lib
```

Set either option to `ON` to include just that component. Explicit
`VCPKG_MANIFEST_FEATURES` entries still request their dependencies.
Without the toolchain, supply GTest for tests and cxxopts for the CLI.
Under `add_subdirectory` both options default to `OFF` and the parent
project manages dependencies.

## Relationship to FlatBuffers versions

This library uses FlatBuffers reflection **internals** (the `Parser` and reflection structs), which upstream does not guarantee stable across releases. It is developed against FlatBuffers `25.12.19`. A major FlatBuffers bump may require a corresponding release here — see [docs/design.md](docs/design.md).

## License

[Apache-2.0](LICENSE). Portions of the test-support matchers are derived from Google LLC code; see [NOTICE](NOTICE).
