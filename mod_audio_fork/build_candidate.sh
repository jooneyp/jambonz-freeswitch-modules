#!/bin/sh
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo_root"

expected_base=30f21899869fe445776078ddbc3e70dcb0ae6309
head_sha=$(git rev-parse HEAD)
if ! git merge-base --is-ancestor "$expected_base" "$head_sha"; then
  echo "HEAD is not based on required base $expected_base" >&2
  exit 1
fi
if ! git diff --quiet || ! git diff --cached --quiet; then
  echo "tracked worktree must be clean before candidate build" >&2
  exit 1
fi

source_date_epoch=$(git show -s --format=%ct "$head_sha")
output_dir=${1:-"$repo_root/.hermes/artifacts/w1-module/$head_sha"}
mkdir -p "$output_dir"

build_context=$(mktemp -d "${TMPDIR:-/tmp}/mod-audio-fork-build.XXXXXX")
cleanup() {
  rm -rf -- "$build_context"
}
trap cleanup EXIT HUP INT TERM
mkdir -p "$build_context/dialplan" "$build_context/sip_profiles"
cp -R "$repo_root/mod_audio_fork" "$build_context/mod_audio_fork"

docker build \
  --no-cache \
  --platform linux/amd64 \
  --file mod_audio_fork/Dockerfile.candidate \
  --target artifact \
  --build-arg "SOURCE_DATE_EPOCH=$source_date_epoch" \
  --output "type=local,dest=$output_dir" \
  "$build_context"

actual_sha=$(sha256sum "$output_dir/mod_audio_fork.so" | awk '{print $1}')
recorded_sha=$(awk '{print $1}' "$output_dir/mod_audio_fork.so.sha256")
if [ "$actual_sha" != "$recorded_sha" ]; then
  echo "candidate hash mismatch" >&2
  exit 1
fi

printf '%s\n' "$actual_sha"
