#!/bin/bash
# Buduje obraz zadania (rdb-eval-t1, rdb-eval-t2): migawka z make-snapshot.sh + claude.
# T1 kopiuje claude z hosta; kolejne zadania biora binarke zapisana przez T1, zeby wszystkie
# przebiegi mialy te sama wersje. Katalog roboczy: WORK z task.sh.
#
# Uzycie: [TASK=T1|T2] scripts/agent-eval/build-image.sh
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
. "$here/task.sh"

rm -rf "$WORK/snapshot"
mkdir -p "$WORK"
if [[ $TASK == T1 ]]; then
  rm -rf "$WORK/claudebin"
  mkdir -p "$WORK/claudebin"
  cp "$(readlink -f "$(command -v claude)")" "$WORK/claudebin/claude"
fi
claudebin=$root/build/agent-eval/claudebin
"$here/make-snapshot.sh" "$WORK/snapshot"
"$claudebin/claude" --version | tee "$WORK/claude-version.txt"

docker build -f "$here/Dockerfile" --build-context claudebin="$claudebin" \
  -t "$IMAGE" "$WORK/snapshot"
docker image inspect "$IMAGE" --format '{{.Id}}' | tee "$WORK/image-id.txt"
