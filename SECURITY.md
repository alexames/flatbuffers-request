# Security Policy

## Threat model

`flatbuffers-request` parses **request text** and applies it against a
**reflection schema** and a **source buffer**. Use a trusted schema producer.
`SchemaBuffer::fromBytes` checks structure but cannot establish semantic
validity of all reflected type indices and layouts.

`parse` returns a structured error for malformed request text. Use `edit` or
`editInto` with aligned source bytes for checked application. The low-level
`tryApplyRequest` requires an already verified source and wire request.
See the [API guide](docs/api.md) for lifetimes and resource limits.

The apply path is exercised under AddressSanitizer / UndefinedBehaviorSanitizer
in CI and has a libFuzzer target ([fuzz/](fuzz/)). Reports of crashes,
out-of-bounds access, or memory corruption on any input are in scope and
welcome.

## Reporting a vulnerability

Please report suspected vulnerabilities privately via GitHub's
[private vulnerability reporting](https://github.com/alexames/flatbuffers-request/security/advisories/new)
rather than opening a public issue. Include a minimal reproducer (schema +
source + request) where possible. You can expect an initial response within a
few days.
