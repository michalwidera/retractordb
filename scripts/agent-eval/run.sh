#!/bin/bash
# Jeden przebieg ewaluacji #665 (PREREGISTRATION.md, *Przebiegi*): kontener z
# obrazu zadania (task.sh), pliki instrukcji warunku, swiezy `git init` z jednym
# commitem na dev/muro, agent `claude -p` z poleceniem task-<TASK>.md.
#
# Uzycie: [TASK=T1|T2] scripts/agent-eval/run.sh <A|B|C> <powtorzenie> <tor 0..2> [plik polecenia]
#   tor = rozlaczne 4 rdzenie (--cpuset-cpus), wiec nproc w kontenerze = 4 jak w CI
# Wynik: <WORK>/runs/<warunek><powtorzenie>/
#   transcript.jsonl (stream-json), projects/ (sesje z ~/.claude, z subagentami),
#   diff.patch (z plikami nieprzesledzonymi), status.txt, result.txt, meta.txt
set -euo pipefail

cond=${1:?warunek A, B albo C}
rep=${2:?powtorzenie}
lane=${3:?tor 0..2}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
. "$here/task.sh"
task=${4:-$TASK_MD}
token_file=${RDB_EVAL_TOKEN:-$HOME/.config/rdb-agent-eval/token}

MODEL=claude-opus-5-5
EFFORT=high
MAX_TURNS=300
LIMIT=120m
repo=/home/developer/retractordb

out=$WORK/runs/$cond$rep
[[ ! -e $out ]] || { echo "run: $out juz istnieje" >&2; exit 2; }
mkdir -p "$out"
name=$IMAGE-$cond$rep
cpus=$((lane * 4))-$((lane * 4 + 3))

ov=$(mktemp -d)
trap 'rm -rf "$ov"; docker rm -f "$name" > /dev/null 2>&1 || true' EXIT
"$here/overlay.sh" "$cond" "$ov"

# Token tylko ze srodowiska skryptu, nie w argv dockera (widoczne w ps).
CLAUDE_CODE_OAUTH_TOKEN=$(tr -d '\n' < "$token_file")
export CLAUDE_CODE_OAUTH_TOKEN
docker run -d --name "$name" --cpuset-cpus "$cpus" --memory 8g --memory-swap 8g --shm-size 48g \
  --env TERM=xterm --env CLAUDE_CODE_OAUTH_TOKEN \
  "$IMAGE" sleep infinity > /dev/null
tar -C "$ov" -c . | docker exec -i "$name" tar -x -C "$repo"
docker exec -w "$repo" "$name" bash -ec 'git init -q -b dev/muro
  git add -A
  # W migawce test/IntegrationTest zawiera tez sledzone fiksury pasujace do .gitignore.
  git add -f -- test/IntegrationTest
  git -c user.name=eval -c user.email=eval@localhost commit -qm migawka'
docker cp "$task" "$name:/tmp/task.md"
# Katalog zaufany jak u czlowieka: bez tego claude ignoruje ustawienia projektu (permissions.allow).
docker exec "$name" bash -c "printf '%s' '{\"projects\":{\"$repo\":{\"hasTrustDialogAccepted\":true}}}' > /home/developer/.claude.json"

{
  echo "warunek=$cond powtorzenie=$rep tor=$lane cpuset=$cpus"
  echo "zadanie=$TASK obraz=$(docker image inspect "$IMAGE" --format '{{.Id}}')"
  echo "model=$MODEL effort=$EFFORT max_turns=$MAX_TURNS limit=$LIMIT"
  echo "polecenie_sha1=$(sha1sum < "$task" | cut -d' ' -f1)"
  echo "start=$(date -Is)"
} > "$out/meta.txt"

rc=0
docker exec -w "$repo" "$name" bash -c "timeout $LIMIT claude -p \"\$(cat /tmp/task.md)\" \
  --model $MODEL --effort $EFFORT --max-turns $MAX_TURNS \
  --output-format stream-json --verbose --permission-mode bypassPermissions \
  --disallowedTools WebFetch WebSearch < /dev/null" > "$out/transcript.jsonl" 2> "$out/stderr.txt" || rc=$?
echo "koniec=$(date -Is) rc=$rc" >> "$out/meta.txt"

docker exec -w "$repo" "$name" bash -c 'git add -A -N && git diff --binary' > "$out/diff.patch"
docker exec -w "$repo" "$name" bash -c 'git status --short; echo "== commity"; git log --oneline' > "$out/status.txt"
docker cp "$name:/home/developer/.claude/projects" "$out/projects" 2> /dev/null || true
python3 - "$out" << 'EOF'
import json, sys, pathlib
out = pathlib.Path(sys.argv[1])
last, tools = None, 0
for line in (out / "transcript.jsonl").read_text(errors="replace").splitlines():
    try:
        ev = json.loads(line)
    except ValueError:
        continue
    if ev.get("type") == "assistant":
        tools += sum(1 for c in ev.get("message", {}).get("content", []) if c.get("type") == "tool_use")
    if ev.get("type") == "result":
        last = ev
(out / "result.txt").write_text((last or {}).get("result") or "(brak zdarzenia result)\n")
with open(out / "meta.txt", "a") as f:
    f.write(f"wywolania_narzedzi={tools} (watek glowny)\n")
    if last:
        f.write(f"result_subtype={last.get('subtype')} num_turns={last.get('num_turns')} "
                f"duration_ms={last.get('duration_ms')} is_error={last.get('is_error')}\n")
EOF
cat "$out/meta.txt"
