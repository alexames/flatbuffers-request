# `fbrequest` command-line tool

The CLI reads a FlatBuffers binary from a file or stdin. Edits produce a
binary document. Read-only commands print one JSON line on stdout. A
[diff](#compare-two-documents) produces a request.

## Read-only commands

```text
fbrequest --schema SCHEMA.bfbs --get PATH [INPUT]
fbrequest --schema SCHEMA.bfbs --exists PATH [INPUT]
```

Omit `INPUT` or pass `-` for stdin. Supply one reflected path, without a
request verb. For example, `fbrequest -s player.bfbs --get health player.bin`
might print `{"stored":false,"value":100}` for an omitted default. With no
reachable parent the same query prints `{"stored":false,"value":null}`.
An explicitly stored default has `"stored":true`. The `--exists` mode
prints only `true` or `false`. Both answers have exit status 0.

Scalar values use JSON booleans, numbers and escaped strings. Enum values
use ordinals. Finite floats use round-trip precision for their declared
width. Use a reader that preserves 64-bit integers. Non-finite
floats use the strings `"inf"`, `"-inf"` and `"nan"`. Union endpoints
include `activeMember` when the discriminator is available. A vector of
unions includes `activeMembers`, with one name for each element.

Tables and structs print their contents as JSON objects, and vectors and
arrays as JSON lists. For example, `--get stats` might print
`{"stored":true,"value":{"health":100,"tags":["a","b"]}}`. Tables list only
the fields they store, in field ID order, so an omitted default does not
appear. Read the field's own path to see its default. A union inside a table
is preceded by its member name, as in `"item_type":"Sword","item":{...}`. A
vector of unions is preceded by a list of names. Fields the schema does not
declare are left out.

Subtrees that the document shares are printed at every reference, so the
output can be much larger than the file. `--max-description-bytes` limits
the printed line, and `--external-limits` sets that limit to 4 MiB. Reaching
it gives exit status 1 and prints nothing.

Invalid paths, malformed buffers and strings that cannot be encoded as
JSON, at any depth, give exit status 1. For example, after
`put name "\xFF"`, `--get name` fails without writing any JSON because the
stored byte is invalid UTF-8.
`--exists name` still prints `true`. Enabling both read modes, requesting
`--output` or enabling `--in-place` or `--ignore-missing` during a read gives
exit status 2. Explicitly disabled flags are allowed.
Extra positional arguments also give status 2 in both read and edit modes.
Supply at most one input file. A valid path with no stored value is a
successful read.

## Edit synopsis

```
fbrequest --schema SCHEMA.bfbs [--output FILE | --in-place] [--ignore-missing] REQUEST [INPUT]
```

## Options

| Option | Description |
|--------|-------------|
| `-s, --schema FILE` | Binary reflection schema (`.bfbs`) describing the buffer. **Required.** |
| `-o, --output FILE` | Write the result to `FILE`. Default: stdout. |
| `-i, --in-place` | Modify the input file in place (requires a file `INPUT`; not valid with `--output` or stdin). |
| `--request-file` | Read the REQUEST argument as a filename containing one text request. |
| `--replay ID` | Read REQUEST as a bound binary request file with the expected schema ID. |
| `--ignore-missing` | Preserve input bytes when a standalone delete finds no target. |
| `--diff` | Write the request that turns the first document into the second. |
| `--bind ID` | Write a binary request envelope with this schema ID. |
| `--describe ID` | Print a bound request file as text. |
| `--get` | Print the presence and value at PATH as JSON. |
| `--exists` | Print whether PATH is stored. |
| `--external-limits` | Apply the external preset and 4 MiB input caps. |
| `-h, --help` | Show usage and exit. |

A boolean flag by itself enables the option. Long forms also accept
`=true`, `=True`, `=t`, `=T` or `=1` to enable it and `=false`, `=False`,
`=f`, `=F` or `=0` to disable it. A disabled flag acts like an omitted
one. For example, `--in-place=false` leaves the input unchanged and sends
output to stdout unless an output path is supplied. Other spellings such
as `--in-place=off`, `--no-in-place` and `-i=false` give status 2.
Repeating a boolean option gives status 2 even when mixing short and
long forms or passing the same value twice.

## Positional arguments

| Argument | Description |
|----------|-------------|
| `REQUEST` | The request to apply, e.g. `put player.health 100`. **Required.** See [grammar.md](grammar.md). |
| `INPUT` | The input flatbuffer file. If omitted or `-`, the buffer is read from **stdin**. |

The output must be independent of the schema file. The CLI checks existing
file identities before writing, including hard links and symlinks. A schema
alias gives usage status 2 and a failed identity check gives status 1.

## Request files

```sh
fbrequest -s game.bfbs --request-file update.txt player.bin -o edited.bin
fbrequest -s game.bfbs --replay game/3 update.fbrq player.bin -o edited.bin
```

Choose one file mode for an edit. The filename takes the place of the
inline request. Stdin is reserved for the document, so `-` cannot name a
request file. Text may span lines. Submit a single `patch` for multiple
edits. A second independent operation is trailing input. Replay accepts
only an `FBRQ` envelope and checks its nonempty ID against the exact ID
you supply. Choose the ID from a trusted mapping for your BFBS. A matching
label alone cannot establish authenticity or schema compatibility.

Both modes read the whole file into memory. Only a successful request
reaches the output step. Parse, identity, verification and patch failures
leave existing files unchanged. The output cannot alias the request file.
The usual in-place replacement and output I/O rules apply.

## Save or inspect a request

```sh
fbrequest -s game.bfbs --bind game/3 'patch {put score 10; insert scores[0] 10}' -o update.fbrq
fbrequest -s game.bfbs --bind game/3 --request-file update.txt > update.fbrq
fbrequest -s game.bfbs --describe game/3 update.fbrq
fbrequest -s game.bfbs --replay game/3 update.fbrq player.bin -o edited.bin
```

`--bind ID` parses one request with the supplied schema and writes a
binary `FBRQ` envelope to stdout or `--output`. An output file cannot
alias the schema or request file. `--describe ID` checks the envelope
and expected identity, then prints a canonical request line on stdout.
Both modes require a nonempty application ID. Neither permits enabled edit
flags or consumes a document, except that `--bind` can save a
[diff](#compare-two-documents). Disabled flags such as `--ignore-missing=false`
are allowed. Use a trusted mapping from IDs to schemas.

Formatting checks the payload against the schema. A legacy put with
an empty relative path or a table that cannot round-trip through JSON
may be replayable but fail to format. Keep the envelope for exact replay.
Binding and formatting cannot check document-dependent constraints such
as the current vector length.

## Compare two documents

```text
fbrequest --schema SCHEMA.bfbs [--bind ID] --diff [--output FILE] BEFORE [AFTER]
```

`--diff` writes the request that turns `BEFORE` into `AFTER`. Without
`--bind` it is one line of text, which `--request-file` accepts. With
`--bind ID` it is a binary envelope for `--replay ID`.

```sh
fbrequest -s game.bfbs --diff old.bin new.bin
# patch {put score 10; delete title}

fbrequest -s game.bfbs --bind game/3 --diff old.bin new.bin -o change.fbrq
fbrequest -s game.bfbs --replay game/3 change.fbrq old.bin -o patched.bin
```

The patched document has the same contents as `AFTER`, but its bytes can
differ. See [what counts as equal](api.md#what-counts-as-equal). Apply the
request only to `BEFORE`. Applying it to another document is not a merge.

One document can come from stdin. Pass `-` for it, or omit `AFTER`. The
output cannot replace the schema or a document named on the command line.

Some changes have no exact text form, such as a NaN payload or a
replacement of the whole document. A limit can also force that replacement,
or be too small for the text. The command then fails with exit status 1,
writes nothing and names the change where it can. Use `--bind` instead, which
can carry every supported change.
The [API guide](api.md#when-a-diff-fails) lists the documents that cannot be
compared.

The exit status is 0 whether or not the documents differ. Equal documents
give `patch {}`. Errors give 1, and invalid options give 2. `--diff` cannot
be combined with the read modes, `--describe`, `--replay`, `--request-file`,
`--in-place` or `--ignore-missing`.

## Byte limits

Use `--external-limits` for the library's small external preset and
4 MiB caps on each file and document. For example,
`fbrequest -s game.bfbs --external-limits --max-document-bytes 524288 --replay game/3 update.fbrq player.bin`
accepts at most 512 KiB of document data. Overrides apply after the
preset, regardless of option order. Each accepts one unsigned decimal
byte count from 0 through 2147483646.

| Flag | Scope |
| --- | --- |
| `--max-file-bytes N` | Each input file, including the schema and any complete replay envelope, and a request written by `--diff` |
| `--max-document-bytes N` | Each document from a file or stdin |
| `--max-request-bytes N` | Request text and serialized operation, excluding envelope metadata |
| `--max-output-bytes N` | Output other than `--describe`, `--get` and `--exists`, including envelopes and an unchanged document under `--ignore-missing` |
| `--max-description-bytes N` | Text printed by `--describe`, `--get` or `--diff`, excluding the final newline |
| `--max-builder-bytes N` | Live edit, diff or description builder capacity and offset arrays, including patch intermediates |

All applicable caps must pass. Reads stop at the first excess byte.
The preset also limits requests to 64 KiB, 64 operations, 32 path
steps and 8 patch levels. Edits use the same preset with a 1 MiB
per-vector budget and a 4 MiB output budget. A reduced output budget
sets the builder allowance to eight times that size (minimum 4 KiB)
unless explicitly overridden. These limits apply to
bound replay too. For `--describe` the preset allows up to 4 MiB of text
and 32 MiB of builder capacity. Either limit can bind first. A smaller
or larger description cap changes the automatic builder allowance by
the same factor, with a 4 KiB minimum. Override `--max-builder-bytes`
independently for [dense tables](design.md#edit-budgets). Limit failures
leave stdout empty. Overall process memory remains uncapped.
Without flags the usual library defaults apply.

Invalid or inapplicable overrides exit with status 2. Limit failures
exit with status 1 before opening an output file or replacing the input.

## Missing deletes

A missing field, ancestor or vector element normally makes a delete fail
with exit code 1. With `--ignore-missing`, a standalone delete that returns
`NotStored` succeeds with exit code 0. For example,
`fbrequest -s player.bfbs --ignore-missing -i 'delete title' player.bin`
leaves the file untouched when the title is absent. File and stdout output
receive the original bytes, subject to normal I/O errors. The CLI uses the
default output limit, which covers every accepted input.

Existing targets are still deleted. All patches remain strict, including
nested and single-delete patches. Invalid paths, required fields and
invalid documents still fail. Repeating a vector index delete can remove
another element after the first one shifts the remaining indices.

## Getting a `.bfbs` schema

The tool needs the *binary* reflection schema, produced from your `.fbs` with
`flatc`:

```bash
flatc -b --schema yourschema.fbs        # writes yourschema.bfbs
```

## Examples

```bash
# Filter: read from stdin, write to stdout
fbrequest -s player.bfbs 'put stats.health 100' < player.bin > player2.bin

# Read a file, write a file
fbrequest -s player.bfbs 'put name "Aria"' player.bin -o player.bin

# Edit in place
fbrequest -s player.bfbs -i 'delete title' player.bin

# A multi-op patch, piped
cat player.bin | fbrequest -s player.bfbs 'patch { put i8 5 ; delete title }' > out.bin
```

## Exit status

| Code | Meaning |
|------|---------|
| `0` | Success. |
| `1` | Runtime failure (I/O error, invalid schema/input, malformed request, or a request that does not make the edit it names, such as a delete of something the input does not store). |
| `2` | Usage error (bad or missing arguments). |

The tool verifies both the schema and the input buffer before applying a
request, and checks the result before opening an output file.

## In-place replacement

For `--in-place` and an explicit output that names the same file as the
input, the CLI creates an exclusive sibling temporary file. It writes,
flushes and closes that file before asking the filesystem to rename it
over the destination. The CLI never removes the original first. Creation,
write, close or replacement failures return 1. The CLI attempts to remove
its temporary file on failure. A crash or cleanup error can leave a
`.fbrequest-*.tmp` file behind.

Use a regular file in a trusted, writable directory. The destination
itself cannot be a symlink. Other hard links keep the old file. POSIX
replacement preserves the ordinary permission bits. The new file belongs
to its creator. On Windows the replacement inherits the directory's
default permissions, and open handles that deny deletion can block a
rename. Ownership, timestamps, custom ACLs, extended attributes and
alternate data streams may change or be lost.

POSIX rename on a local filesystem switches the directory entry atomically.
Windows uses the filesystem's replacement semantics. The CLI does not
lock out concurrent writers or guarantee durability after power loss.
A distinct `--output` file still uses a direct write.

## Installing

Via vcpkg, request the `tools` feature (it pulls in `cxxopts` and installs the
binary under `tools/flatbuffers-request/`):

```json
{ "dependencies": [ { "name": "flatbuffers-request", "features": ["tools"] } ] }
```

Or build from source with `-DFBREQUEST_BUILD_TOOLS=ON`.

The CLI uses the same checked edit path as the C++ API. Parse errors include
a byte offset and the offending path where known. Nested operation indices
start at zero. Failed validation or application returns before opening the
destination for writing, including in-place edits.

### Edit diagnostics

On failure the CLI prints the error code and message to stderr, followed
by the byte position, path and zero-based operation indices when available.
For example, `(nums[2]) in operation[1] in operation[0]` points to the
first child of the second operation. No edited bytes are written.
