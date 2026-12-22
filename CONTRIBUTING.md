# Contributing

Thanks for your interest in `flatbuffers-request`.

## Building and testing

Requires a C++23 compiler, CMake ≥ 3.21, and vcpkg (with `VCPKG_ROOT` set).

```bash
cmake --preset default
cmake --build build
cmake --build build --target targets_audit
ctest --test-dir build --output-on-failure
```

Targets 0.15 checks declared inputs and dependencies. Register new source
and header files on their owning rule. Public headers and generated schema
headers install from those declarations. The audit also runs in CI.
Use `FBREQUEST_BUILD_TESTS=OFF` or `BUILD_TESTING=OFF` to omit tests.
The library, command-line tool and test suite share a C++23 default.

**Run the asserting build too, and run its binary directly.** Much of this
library's contract with FlatBuffers is enforced by `assert`, which a Release
build compiles out -- a request that trips one passes the Release suite and
aborts in a consumer's debug build. GoogleTest discovery defaults to
`PRE_TEST`. Select the configuration with `ctest -C Debug` on a multi-config
generator or run the matching binary directly.

```bash
cmake --build build --config Debug
./build/_tests/FlatbufferRequestTest/Debug/FlatbufferRequestTest.exe
```

The test executable loads `test_schema.bfbs` from the configured build tree,
so you can run it from any working directory. Rebuild the `TestSchemas`
target if the fixture is missing.

**CMake 3.31.0 can duplicate CTest entries.** Its GoogleTestAddTests
module can write a buffered chunk twice when the generated test script
crosses 50,000 characters. This also affects non-parameterized tests.
Use a patched CMake such as 3.31.10 and reconfigure and relink the test
executable to refresh discovery. Alternatively, run the binary directly
and run the CLI cases with `ctest -R fbrequest_cli_golden`.

To audit discovery, compare the executable's `--gtest_list_tests` with
`ctest --show-only=json-v1` for the same configuration. Each GoogleTest
case should have exactly one matching `--gtest_filter=` command. The
three CLI tests are separate when tools are enabled.

New behaviour needs tests; bug fixes need a reproducing test. The suite lives in
[test/FlatbufferRequestTest.cpp](test/FlatbufferRequestTest.cpp) and is mostly
parameterized `(initial, request, expected)` triples — adding a case is usually
a one-line `TestArgs(...)`.

### Cross-compiling with vcpkg

The source manifest and example port both declare Targets for the **target**
triplet. Its CMake modules run on the host, but `find_package(Targets CONFIG)`
looks under the target's package prefix. With Targets 0.15.0, changing just
that dependency to `"host": true` made configuration fail to find
`TargetsConfig.cmake` in the cross-build below.

Python and `flatc` must run on the
host. For a source build, put Python 3 on PATH or set `TARGETS_PYTHON` to the
interpreter path. The port acquires Python through vcpkg.

To reproduce the tested x64 Windows host and x86 Windows target, run this
in a PowerShell session configured for the MSVC x86 compiler and Ninja.

```powershell
cmake -G Ninja -S . -B build-x86 `
  "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_HOST_TRIPLET=x64-windows -DVCPKG_TARGET_TRIPLET=x86-windows `
  -DFBREQUEST_BUILD_TESTS=OFF -DFBREQUEST_BUILD_TOOLS=OFF `
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-x86
```

For the example port, use `--host-triplet x64-windows --triplet x86-windows`
with a consumer manifest and the same registry configuration. When testing
an unreleased checkout as an overlay, replace the release download block in
a temporary copy of the portfile with `set(SOURCE_PATH "C:/path/to/checkout")`.
The checked-in release hash is a placeholder.

In both builds, check `Targets_DIR` and `TARGETS_PYTHON` in the project's
`CMakeCache.txt` and the schema generation command in `build.ninja`. Targets
should resolve under `x86-windows/share/targets` and the schema compiler
under `x64-windows/tools/flatbuffers`.

## Style

- Format with `clang-format` 19.1.5 (`.clang-format` is checked in) before
  committing. CI pins that version, because formatting differs between
  releases; get the same one from PyPI rather than relying on whichever
  `clang-format` a toolchain bundles (Visual Studio's bundled copy changes
  with Visual Studio updates). From a POSIX shell (Git Bash on Windows):

  ```bash
  python -m venv ~/.venvs/clang-format-19
  ~/.venvs/clang-format-19/bin/pip install clang-format==19.1.5
  find include src test fuzz tools \
    \( -name '*.hpp' -o -name '*.cpp' -o -name '*.h' \) -print0 \
    | xargs -0 ~/.venvs/clang-format-19/bin/clang-format --dry-run --Werror
  ```

  On Windows the venv's executables are under `Scripts\` rather than `bin/`.
  `pipx run --spec clang-format==19.1.5 clang-format <args>` runs the same
  version without a venv.

  Pass `-i` instead of `--dry-run --Werror` to reformat in place.
- Fix `clang-tidy` warnings (`.clang-tidy` is checked in).
- Keep to ASCII in source files.
- Follow the surrounding code's naming and comment density.

## Commits and pull requests

- Work on a branch; do not commit to `main`.
- Write clear commit summaries starting with a capital letter; do not use
  conventional-commit prefixes (`feat:`, `fix:`, …).
- Open a PR with a short summary, the specific changes, and how you tested them.
  CI (build + tests, format check, sanitizers) must be green.

## Scope

This library deliberately depends on FlatBuffers reflection internals; see
[docs/design.md](docs/design.md) before proposing changes that touch the
apply/parse core, and note the FlatBuffers-version coupling described there.

The RequestProperties suite replays a fixed sequence of scalar updates through
the typed builder, text parser and serialized request view. Compare results
with the generated schema verifier and sequential edits. Keep the seed fixed
so failures can be reproduced in the sanitizer job. Exercise each patch
optimization and its refusal cases through comparePatch. It compares
the optimized path with PatchMode::Sequential on the same request,
including error details and the contents of caller-owned builders.
