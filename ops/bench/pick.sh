#!/usr/bin/env bash
# Decide what to benchmark, from GitHub's API only (the PR's code never runs on the runner).
# A PR must change exactly one submissions/<name>/ folder; no PR = Tidepool on main.
# env: PR (may be empty) GH_TOKEN GITHUB_REPOSITORY GITHUB_SHA; writes to $GITHUB_OUTPUT
set -euo pipefail
if [ -z "${PR:-}" ]; then
  { echo "entry=entry"; echo "sha=$GITHUB_SHA"; } >> "$GITHUB_OUTPUT"
  exit 0
fi
case "$PR" in *[!0-9]*) echo "PR must be a number" >&2; exit 1 ;; esac
info=$(gh pr view "$PR" --repo "$GITHUB_REPOSITORY" --json headRefOid,baseRefName,files)
base=$(jq -r .baseRefName <<<"$info")
[ "$base" = main ] || { echo "PR #$PR targets $base, not main" >&2; exit 1; }
dirs=$(jq -r '.files[].path' <<<"$info" | grep -E '^submissions/[A-Za-z0-9._-]+/' | cut -d/ -f1-2 | sort -u)
n=$(grep -c . <<<"$dirs" || true)
if [ "$n" -ne 1 ]; then
  echo "PR #$PR must change exactly one submissions/<name>/ folder (found $n)" >&2
  echo "error=PR must change exactly one submissions/<name>/ folder (found $n)" >> "$GITHUB_OUTPUT"
  exit 1
fi
sha=$(jq -r .headRefOid <<<"$info")
[[ "$sha" =~ ^[0-9a-f]{40}$ ]] || { echo "bad head sha" >&2; exit 1; }
{ echo "entry=$dirs"; echo "sha=$sha"; } >> "$GITHUB_OUTPUT"
