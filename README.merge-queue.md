## Merge queue CI
# dummy change
`.github/workflows/merge-queue.yml` reuses `bazel.yml`
on `merge_group` events for `master`. The stable `Bazel merge queue`
check passes immediately on PRs, so the existing PR Bazel checks remain
optional. On queue commits it requires every reused Bazel workflow to succeed;
failure, cancellation, skipped jobs or missing results do not pass.
The existing Bazel targets, architecture coverage and artifacts are retained.

After merging this change, a repository administrator must:

1. Keep **all existing required PR checks and their app bindings**. Add
   `Bazel merge queue` with GitHub Actions as its source; do not require the
   individual optional PR Bazel jobs instead.
2. Enable **Require merge queue** for `master` in the same branch protection
   or ruleset. Choose a status-check timeout of **120 minutes**, allowing
   time for Bazel execution and runner startup.
3. Ensure Azure uses the YAML CI trigger for
   `gh-readonly-queue/master/*`. On those refs Azure acknowledges the queue
   without running the legacy builds/tests. Ordinary PR and branch validation
   is unchanged.

The required Semgrep job reports skipped on merge groups; its ordinary PR
and branch scans are unchanged.

Approve EasyCLA's merge-queue read permission if the installed GitHub App has
a pending permission request. See the
[EasyCLA merge queue guide](https://docs.linuxfoundation.org/lfx/easycla/v2-current/configuring-merge-queue-on-github-for-branch-protection).

The branch-creation ruleset must allow GitHub to create
`refs/heads/gh-readonly-queue/master/**`, using an exclusion or suitable bypass.

Before broad rollout, enqueue a small PR and confirm Bazel validates the combined
merge-group SHA, the existing required acknowledgements report non-failing
results, and legacy test/scan jobs do not execute on the queue ref. This PR
does not change repository settings or deploy/update any external app.
