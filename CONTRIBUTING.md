# Contributing

Thanks for your interest in `flatbuffers-request`.

## Building and testing

Requires a C++23 compiler, CMake ≥ 3.21, and vcpkg (with `VCPKG_ROOT` set).

```bash
cmake --preset default
cmake --build build
ctest --test-dir build --output-on-failure
```

**Run the asserting build too, and run its binary directly.** Much of this
library's contract with FlatBuffers is enforced by `assert`, which a Release
build compiles out -- a request that trips one passes the Release suite and
aborts in a consumer's debug build. With a multi-config generator, test
discovery records the exe path of whichever configuration was built last, so
`ctest -C Debug` can silently re-run the Release binary and report green:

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
so failures can be reproduced in the sanitizer job.
