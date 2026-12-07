#!/bin/bash
# Buduje obraz rdb-eval-t1: migawka z make-snapshot.sh + claude z hosta (ta sama
# wersja we wszystkich przebiegach). Katalog roboczy: build/agent-eval/.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)
work=$root/build/agent-eval
claude_bin=$(readlink -f "$(command -v claude)")

rm -rf "$work/snapshot" "$work/claudebin"
mkdir -p "$work/claudebin"
"$root/scripts/agent-eval/make-snapshot.sh" "$work/snapshot"
cp "$claude_bin" "$work/claudebin/claude"
"$work/claudebin/claude" --version | tee "$work/claude-version.txt"

docker build -f "$root/scripts/agent-eval/Dockerfile" --build-context claudebin="$work/claudebin" \
  -t rdb-eval-t1 "$work/snapshot"
docker image inspect rdb-eval-t1 --format '{{.Id}}' | tee "$work/image-id.txt"
