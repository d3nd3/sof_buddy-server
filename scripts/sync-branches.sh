#!/usr/bin/env bash
# Keep the three deployment branches on one commit: fast-forward unstable and
# experimental to master, push all three, and verify origin.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

PUSH=1
for arg in "$@"; do
  case "$arg" in
    --no-push) PUSH=0 ;;
    -h|--help)
      cat <<'EOF'
Usage: scripts/sync-branches.sh [--no-push]

Fast-forwards local unstable and experimental to master (refusing a
non-fast-forward move), then pushes master, unstable, and experimental to
origin and verifies all three origin refs. Use --no-push for local-only sync.
EOF
      exit 0
      ;;
    *)
      echo "error: unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

die() {
  echo "error: $*" >&2
  exit 1
}

current_branch="$(git symbolic-ref --short -q HEAD || true)"
if [[ "$current_branch" != "master" ]]; then
  die "check out master first (current: ${current_branch:-detached HEAD})"
fi
git show-ref --verify --quiet refs/heads/master \
  || die "local master branch does not exist"
target="$(git rev-parse --verify refs/heads/master^{commit})"

for branch in unstable experimental; do
  if git show-ref --verify --quiet "refs/heads/$branch" &&
     ! git merge-base --is-ancestor "refs/heads/$branch" "$target"; then
    die "$branch has commits not in master; refusing non-fast-forward sync"
  fi
done

for branch in unstable experimental; do
  git branch -f "$branch" "$target"
done

for branch in master unstable experimental; do
  commit="$(git rev-parse --verify "refs/heads/$branch^{commit}")"
  [[ "$commit" == "$target" ]] || die "$branch did not sync to $target"
done
printf 'local branches synced to %.12s: master unstable experimental\n' "$target"

if (( PUSH )); then
  git push origin master unstable experimental
  remote_refs="$(git ls-remote origin \
    refs/heads/master refs/heads/unstable refs/heads/experimental)"
  for branch in master unstable experimental; do
    remote="$(printf '%s\n' "$remote_refs" |
      awk -v ref="refs/heads/$branch" '$2 == ref { print $1 }')"
    [[ "$remote" == "$target" ]] \
      || die "origin/$branch is ${remote:-missing}, expected $target"
  done
  printf 'origin branches verified at %.12s\n' "$target"
fi
