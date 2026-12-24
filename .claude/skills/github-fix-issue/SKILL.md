---
name: github-fix-issue
description: Take a GitHub issue from open to resolved end to end - read it, implement the fix on a branch, open a PR, review it, wait for CI, merge it, and close the issue with a resolution note. Use ONLY when the user explicitly asks to implement, fix or resolve a specific issue end to end. FULL AUTO - this skill merges without waiting for the owner's review.
---

# github-fix-issue

Resolve one GitHub issue: claim it, implement it, review it, **merge** it, and close it. Use
the `gh` CLI.

> AUTHORIZED AUTO-MERGE (scoped): the owner opted this one skill into merging without their
> review, once every gate in step 9 passes. It covers only the PR for the issue you were
> given. Do not carry it over to other PRs, tasks or skills.

## Input

`$ARGUMENTS`: the issue number, such as `313`. If it is missing, ask.

## Status and claim

Several agents may share this tracker and one GitHub identity, so a comment's author says
nothing about which agent wrote it. Two signals show that an issue is taken:

- **Status**: the issue's native GitHub status, separate from its labels and open/closed state.
- **Claim**: an issue comment whose first line is `<!-- claim -->`.

Read the status and the IDs this procedure needs:

```sh
gh api graphql -F n=<N> -f query='query($n:Int!) {
  repository(owner:"alexames",name:"flatbuffers-request") {
    issue(number:$n) { id state status { id name } }
    planningStatuses(first:20) { nodes { id name } }
  }
}'
```

Set a status:

```sh
gh api graphql -f issue=<ISSUE_ID> -f status=<STATUS_ID> -f query='
mutation($issue:ID!,$status:ID!) {
  updateIssue(input:{id:$issue,statusId:$status}) { issue { number status { name } } }
}'
```

To restore an unset status, pass `statusId:null` and drop the `$status` variable.

1. **Claim before any work.** Post this comment and save its ID. The session is the URL in
   the `Claude-Session:` commit trailer, or a short token you make up and reuse.

   ```
   <!-- claim -->
   **Claimed** by `<session>` on <date and time, with zone>.
   Previous status: <name and ID, or unset>.
   ```

   Then read the comments again. If another unreleased claim is earlier (lower comment ID on
   a tie), delete yours and stop.
2. **In progress** once the claim holds. **In review** once the draft PR opens. Closing the
   issue sets the final status.
3. **Release on every exit**, successful or not: rewrite your claim to `<!-- claim -->`
   followed by `**Released** by <session> on <date>: <PR and outcome, or why you stopped>`.
   If the issue stays open with no open PR, also restore the previous status, unless someone
   else has changed it since.

Edit your own comments by saved ID, never with `--edit-last`:
`gh api -X PATCH "repos/{owner}/{repo}/issues/comments/<ID>" -F body=@<file>`.

A claim is stale only when it is over 24 hours old and no branch or PR for the issue has
moved in that time. Then post your own claim naming the one it supersedes, and leave theirs
as it is. If a status read or write fails, say so in the claim and the report, and carry on
with the claim alone.

## Running long steps

- Builds and test runs can outlast a foreground call. Run them with
  `run_in_background: true`, write the output to a file outside the repository, and wait for
  the completion notice, which carries the exit code.
- Do not merge, or report the outcome, while a build, test, review or CI run is pending.
- Write commit messages, PR bodies and comments to files outside the repository, and pass
  them with `git commit -F` and `--body-file`.

## Surviving a crash

Keep state where a restart cannot destroy it.

- Commit each logical step and push every commit.
- Open the PR as a draft after the first real commit.
- Keep a progress log on the draft PR: one comment whose first line is
  `<!-- progress-log -->`. Update it by ID at each milestone. Record the session, current
  step, decisions with reasons, test results with the commit they ran at, dead ends, and every
  review finding marked pending, applied, or declined with the reason.

**Resuming a stopped run:** read the progress log, then `git log origin/main..HEAD`. Look for
uncommitted work in the old worktree and commit it, marked unverified, before anything else.
Continue from the recorded step. Repeat a review pass that has no recorded result.

## Procedure

### 1. Read the issue and check that it is free

`gh issue view <N> --comments`. Restate the problem and scope in a sentence or two. Read the
issues it links to or depends on. Issues here often leave design choices open: when the issue
recommends an answer, follow it. Otherwise pick one, and record the choice and reason in the
PR. Stop and ask only when the issue asks the owner to decide, or the choice would break the
wire format or existing callers in a way the issue does not mention.

Stop and report, without starting work, if any of these holds:

- The issue is closed, is an epic, or depends on another open issue.
- Its status is **In progress** or **In review**, or it has an unreleased claim that is
  neither yours nor stale.
- A PR or branch for it exists:

  ```sh
  gh pr list --state all --search "<N>" --json number,title,state,headRefName
  git ls-remote --heads origin | grep -E "/<N>-"
  ```

  Search matches the bare number anywhere, so open each hit to see whether it is about this
  issue. A merged PR that only did part of the work does not block you.

If you were told to resume this issue's stopped run, its branch, PR and claim are yours.

Then claim it. Repeat these checks before opening the draft PR and again just before merging.
If someone else got there first, stop and report both changes. Do not race them.

### 2. Branch in a worktree

Work in a git worktree, not the main checkout. If you are already in one of your own, use it.
Otherwise use the `EnterWorktree` tool, or
`git worktree add .claude/worktrees/<name> -b <branch> origin/main`.

Branch from an up-to-date `origin/main` and name the branch `<type>/<N>-<short-topic>`, such
as `fix/308-verification-cost`. Types: `fix`, `feature`, `api`, `perf`, `refactor`, `docs`,
`test`, `ci`.

### 3. Implement

- Read [docs/design.md](../../../docs/design.md) before touching parse or apply.
- Read [CONTRIBUTING.md](../../../CONTRIBUTING.md) for style. Keep source files ASCII.
- Every behavior change needs a test. A bug fix needs a test that fails without the fix: run
  it against the old code and see it fail.
- Before fixing a bug, look for the same mistake elsewhere: the text parser, the typed
  builder, serialized replay, `describe`, in-place edits and the CLI often share a rule. Fix
  the shared cause when that is in scope. Otherwise file an issue and link it.
- Declare new source and header files on their owning rule in `CMakeLists.txt`.
- Keep serialized requests compatible in both directions as
  [docs/insertion.md](../../../docs/insertion.md) and [docs/api.md](../../../docs/api.md)
  describe. Never regenerate a file in
  `test/golden` to make a test pass. Its README says when regeneration is right.
- For a user-visible change, add an entry under `[Unreleased]` in `CHANGELOG.md` and update
  the affected docs: `docs/api.md`, `docs/grammar.md`, `docs/cli.md`, the README, and
  `examples/installed` for a new workflow.
- Do not bump versions or edit `ports/`. Releases do that.

### 4. Validate

Record each command, its result and the commit it ran at. Set `VCPKG_ROOT` first if it is
unset.

**Configure.** A fresh worktree has no build tree.

```sh
cmake --preset vs        # Windows
cmake --preset default   # elsewhere: Ninja, Release only
```

**Build and audit.** The library relies on FlatBuffers asserts that Release compiles out, so
build and test Debug too. With Ninja, configure a second tree with
`-B build-debug -DCMAKE_BUILD_TYPE=Debug`.

```sh
cmake --build build --config Release --parallel
cmake --build build --config Debug --parallel
cmake --build build --config Release --target targets_audit
```

**Test.** Run the whole suite in both configurations. Run the GoogleTest binary directly,
since CMake 3.31.0 can register its tests twice, and the CLI cases through CTest.

```sh
./build/_tests/FlatbufferRequestTest/Release/FlatbufferRequestTest.exe --gtest_brief=1
./build/_tests/FlatbufferRequestTest/Debug/FlatbufferRequestTest.exe --gtest_brief=1
ctest --test-dir build -C Release -R fbrequest_cli_golden --no-tests=error --output-on-failure
ctest --test-dir build -C Debug -R fbrequest_cli_golden --no-tests=error --output-on-failure
```

Keep `--no-tests=error`: without it, a filter that matches nothing exits 0. Confirm that your
new test ran by naming it in `--gtest_filter` and checking the count.

**Format** with clang-format 19.1.5, the version CI pins. CONTRIBUTING.md says how to install
it. Other versions format differently.

```sh
CF=~/.venvs/clang-format-19/Scripts/clang-format   # bin/ instead of Scripts/ off Windows
find include src test fuzz tools \( -name '*.hpp' -o -name '*.cpp' -o -name '*.h' \) \
  -print0 | xargs -0 "$CF" --dry-run --Werror
```

**clang-tidy.** CI does not run it, so this is the only check. Existing code does not follow
several style checks in `.clang-tidy`, so run the ones that find bugs, on each changed `.cpp`
file and on one that includes each changed header:

```sh
clang-tidy --quiet \
  --checks='-*,bugprone-*,clang-analyzer-*,performance-*,-bugprone-easily-swappable-parameters' \
  --header-filter='(fbrequest|src)[/\\][A-Za-z]+\.hpp' <file.cpp> -- -std=c++23 \
  -Iinclude -Isrc -Itest -Itest/matchers \
  -isystem build/_flatbuffer_cpp_library/RequestSchemas \
  -isystem build/_flatbuffer_cpp_library/TestSchemas \
  -isystem build/vcpkg_installed/<triplet>/include
```

Build first, since it needs the generated headers. Fix every finding on a line you added or
changed, and leave older ones alone. Judge by the findings, not the exit code, which is
nonzero for older findings too. A `file not found` error means the file was not checked.

**Performance.** For a change to a hot path or a `perf` issue, measure before and after with
the benchmarks described in [docs/benchmarks.md](../../../docs/benchmarks.md).

CI also covers GCC, Clang, macOS, sanitizers, fuzzing, replay with the v0.6.0 reader and the
installed example. When one fails, reproduce it if you can. Do not dismiss it as flaky without
evidence.

### 5. Open the draft PR

Push, repeat the step 1 checks, and run `gh pr create --draft`. Follow the commit rules in
CONTRIBUTING.md: a capitalized summary with no `feat:` or `fix:` prefix. End commit messages
and the PR body with the attribution lines the harness gives you. The body has:

- `Closes #<N>.` on the first line
- What changed and why, including behavior changes and design choices
- `## Verification`: what you ran and the results

Set the status to **In review** and post the progress log.

### 6. Review the diff

Run all three passes on the pushed branch, in this order. Log each result before acting on it,
then commit and push the fixes before the next pass.

**Correctness.** Spawn a fresh subagent. This skill merges without human review, so this is
the main defense against a wrong change. Give it the issue text, the output of
`git diff origin/main...HEAD` or a file containing it, and the worktree path. Leave out your
reasoning, so that it judges the code and not your explanation. Tell it not to edit files, and
ask it to look for:

- Behavior that misses what the issue asks, or handles only the obvious case
- Text, typed, serialized and in-place routes that disagree
- Reads outside verified bytes, integer overflow, and misaligned access
- Work or memory that grows faster than the input, or escapes `Limits`
- Dropped or misreported errors, and a failed edit that leaves a builder or document changed
- Borrowed views that outlive their storage
- Lost field presence, union tags, unknown fields or key order
- Tests that cannot fail or do not reach the changed line

It should return findings ranked by severity, each with `file:line` and a concrete input that
gives a wrong result, or "no findings" and what it checked.

**Public API.** Skip when nothing under `include/`, no schema and no CLI option changed. For
each new or changed declaration, check that:

- Failures return `std::expected<T, Error>` with a fitting `ErrorCode`
- Ownership, lifetime, defaults and failure conditions are stated on the declaration
- Functions that return views reject temporary owners
- Results that must not be ignored are `[[nodiscard]]`, and one-argument constructors are
  `explicit` unless conversion is the point
- The header includes what it uses and exposes no private helper or test hook

Fix problems in declarations this change adds. If a fix would break an existing declaration
beyond what the issue asks for, file an issue instead.

**Comments and docs.** Check only what this change touched. Comments should be true, describe
the present code, and say why rather than what. Remove history, narration and issue numbers.
Check that the docs and changelog match the final behavior.

Fix every finding or decline it with a reason, nits included. An unanswered finding blocks the
merge.

### 7. Validate again

If anything changed since the last step 4 run, including by merging `origin/main`, run step 4
again on the final commit. For a change to Markdown alone, CI is enough.

### 8. Mark ready and wait for CI

`gh pr ready <PR>`, then run `gh pr checks <PR> --watch` in the background. Every check must
pass on the head commit. No checks reported is not a pass. After any further push, wait again.

Then read all PR reviews and comments, inline ones included
(`gh api "repos/{owner}/{repo}/pulls/<PR>/comments" --paginate`). Fix or answer every point,
nits included.

### 9. Merge

Add this list to the PR body and fill in every line from real output. When editing the body,
keep the rest of it, including `Closes #<N>`.

```
## Pre-merge gates
- [ ] Head commit: <sha>
- [ ] Build and audit: Release <result>, Debug <result>, targets_audit <result>
- [ ] Tests: Release <passed/failed/skipped>, Debug <passed/failed/skipped>, CLI <result>
- [ ] Covering test: <name>, <fails without the change | new behavior>
- [ ] clang-format: <result>
- [ ] clang-tidy: <result>
- [ ] Reviews: correctness <result>; API <result or n/a: reason>; comments <result>
- [ ] CI: <N of N checks passed>
- [ ] Review comments: <none | all fixed or answered>
- [ ] Scope: only changes for #<N>
```

If the change contains no C++, CMake or schema edits, the build, test, covering test and
clang lines may say `n/a: no code changed`. Nothing else may be skipped. **Stop and report
instead of merging** if a line cannot be filled honestly, a test fails or none ran, or a finding
or comment is unresolved. `main` has no branch protection, so nothing else will stop a bad
merge.

Repeat the step 1 checks and confirm that `origin/main` has not changed in a way that affects
yours. Then merge with a merge commit, pinned to the commit you checked:

```sh
gh pr merge <PR> --merge --match-head-commit <sha>
```

Never use `--squash`, `--auto`, `--admin` or `--delete-branch`.

### 10. Close out

1. Confirm that the PR merged and the issue closed. Close the issue if it did not.
2. Comment on the issue with the PR number and a short account of how it was resolved.
3. Tick it off in its epic, if it has one. Release your claim.
4. Delete the remote branch with `git push origin --delete <branch>`. Remove your worktree
   with `ExitWorktree`, or with `git worktree remove` from outside it, then delete the local
   branch. Remove only a worktree you created, and only after the merge. If the run stopped
   before merging, leave the branch and worktree alone.

### 11. Report

Give the PR link, merge status, what changed, and the filled gate list. Name any design choice
you made, finding you declined, issue you filed, and test that was skipped, with the reason.

## Limits on this skill

- Never push to `main`. Never tag or publish a release.
- If the branch holds changes outside the issue's scope, stop and ask before merging.
