# Release Process

Follow these steps to cut and verify a release of Mcode.

## 1. Commit and push any pending changes

Check for uncommitted changes (staged, unstaged, or untracked):

```sh
git status --porcelain
```

If there are any changes, stage everything, commit, and push before running `release.sh` (which requires a clean working tree):

```sh
git add -A
git commit -m "<summary of changes>"
git push origin HEAD
```

## 2. Run `./release.sh`

```sh
./release.sh
```

`release.sh` auto-increments the patch version in `CMakeLists.txt` (or pass an explicit `MAJOR.MINOR.PATCH`), syncs macOS signing secrets if `~/.macos-codesign` is present, commits `Release v<version>`, creates annotated tag `v<version>`, and pushes the branch and tag atomically to trigger `.github/workflows/ci.yml` (`Release CI`).

## 3. Monitor GitHub CI every 5 minutes until released

Find the workflow run for the new tag (`TAG=v<version>`):

```sh
gh run list --workflow=ci.yml --branch "$TAG" --limit 1 --json databaseId,status,conclusion,url
```

Check job status every 5 minutes until `status` is `completed`:

```sh
gh run view <run-id> --json status,conclusion,attempt,jobs \
  --jq '{status, conclusion, attempt, jobs: [.jobs[] | {name, databaseId, status, conclusion, steps: (.steps | length)}]}'
```

When `conclusion` is `success`, confirm the GitHub Release and its assets (Linux, macOS, Windows, `mcode-relay`, `SHA256SUMS.txt`) are published:

```sh
gh release view "$TAG" --json tagName,url,assets --jq '{tagName, url, assets: [.assets[].name]}'
```

## 4. Handle failures

### Case A: macOS runner queue timeout (~15 min)

GitHub's `macos-latest` runner occasionally stays queued for ~15 minutes and gets cancelled with `steps: 0` while `build (ubuntu-latest)` and `build (windows-latest)` succeed (causing `release` to be skipped and the run to end in `failure`).

Do **not** create a new tag for a queue timeout. Re-run only the failed jobs so the passing Linux/Windows jobs and their artifacts are reused:

```sh
gh run rerun <run-id> --failed
```

If `--failed` does not re-queue a cancelled job, re-run the macOS job directly using its `databaseId` from step 3:

```sh
gh run rerun <run-id> --job <macos-job-id>
```

Keep checking every 5 minutes (repeating the failed-only rerun if macOS times out in the queue again) until all jobs and the `release` job succeed.

### Case B: Actual build, test, signing, or packaging error

1. Inspect the failed logs:
   ```sh
   gh run view <run-id> --log-failed
   ```
2. Identify the root cause, fix it locally, and verify with `cmake --build build --config Release --parallel && ctest --test-dir build -C Release --output-on-failure`.
3. Stage all changes, commit, and push (`git add -A && git commit -m "<fix>" && git push origin HEAD`).
4. Run `./release.sh` again to cut the next patch tag and return to step 3 until Release CI succeeds.
