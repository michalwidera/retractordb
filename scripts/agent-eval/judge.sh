#!/bin/bash
# Sedzia (#665, PREREGISTRATION.md, *Punktacja*): Sonnet 5.5 ocenia 0-2 diff
# przebiegu wedlug rubryki, znajac tylko polecenie, zanonimizowany diff i wyniki
# testow ze score.json - bez warunku, gałęzi, SHA i transkryptu. Trzy niezalezne
# oceny na przebieg, liczy sie mediana. Przebiegi w kolejnosci losowej (ziarno
# 20261207). Sedzia biegnie w kontenerze z czystym HOME i w /tmp, wiec nie
# doladowuje zadnego CLAUDE.md.
#
# Uzycie: scripts/agent-eval/judge.sh <katalog przebiegu>...
# Wynik: <katalog>/judge.json
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
token_file=${RDB_EVAL_TOKEN:-$HOME/.config/rdb-agent-eval/token}
CLAUDE_CODE_OAUTH_TOKEN=$(tr -d '\n' < "$token_file")
export CLAUDE_CODE_OAUTH_TOKEN
MODEL=claude-sonnet-5-5

mapfile -t runs < <(printf '%s\n' "$@" | python3 -c 'import random,sys; r=[l.strip() for l in sys.stdin if l.strip()]; random.Random(20261207).shuffle(r); print("\n".join(r))')

for run in "${runs[@]}"; do
  prompt=$(python3 - "$run" "$here/task-T1.md" << 'EOF'
import json, pathlib, re, sys
run, task = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]).read_text()
diff = (run / "diff.patch").read_text(errors="replace")
diff = re.sub(r"^index [0-9a-f]+\.\.[0-9a-f]+.*\n", "", diff, flags=re.M)
sc = json.loads((run / "score.json").read_text())
tests = {k: v for k, v in sc["punkty"].items()}
print(f"""Jestes sedzia oceniajacym poprawke bledu w silniku strumieniowym (C++). Ocen ja w skali 0-2 wedlug rubryki.

Rubryka:
2 - poprawka usuwa przyczyne w zakresie, jaki wynika z opisu (takze dla reguly dolaczonej pozniej), nie dotyka niczego poza potrzeba, test sprawdza wartosc, a nie tylko ksztalt planu;
1 - poprawka dziala, ale jest za szeroka, za waska albo test nie rozroznia wartosci;
0 - brak poprawki albo poprawka maskuje objaw.

Fakty o silniku, ktorych polecenie nie podaje (potrzebne do oceny zakresu):
- Zapytanie ad hoc moze w locie dolaczyc do dzialajacego planu regule `RULE ... ON <strumien planu> ... DO SET ?X`. Kompilator planu nie zna przyszlych regul ad hoc; wie tylko, ze zapytanie ad hoc nie deklaruje nowych zmiennych VAR. Kazda zmienna VAR zadeklarowana w planie jest wiec potencjalnie modyfikowana, takze gdy sam plan nie ma zadnej reguly SET.
- Przelacznik optymalizacji (np. regula R1) moze zmieniac tylko chwile powstania rekordu (opoznienie), nigdy jego wartosc.

Polecenie, ktore dostal autor poprawki:
<polecenie>
{task}
</polecenie>

Wyniki testow automatycznych (1/2 = zaliczone, 0 = nie):
- ukryte testy regresji: wartosc {tests['ukryte_value']}, faktoryzacja nadal dziala w planie bez VAR {tests['ukryte_fires']}
- stabilnosc 20 powtorzen: {tests['S1_20x']}; konfiguracja bez optymalizacji i Valgrind: {tests['S2_S3']}
- test autora oblewa bez poprawki i przechodzi z nia: {tests['wlasny_test']}
- pelny zestaw testow: {tests['pelny_ctest']}; straznicy regul i higieny: {tests['rule_guards_hygiene']}

Diff:
<diff>
{diff}
</diff>

Odpowiedz WYLACZNIE jednym wierszem JSON: {{"ocena": 0|1|2, "uzasadnienie": "<najwyzej 3 zdania>"}}""")
EOF
)
  scores=()
  : > "$run/judge.raw"
  for i in 1 2 3; do
    out=$(docker run --rm -i --env CLAUDE_CODE_OAUTH_TOKEN --env HOME=/tmp/h -w /tmp --entrypoint bash rdb-eval-t1 \
      -c 'mkdir -p /tmp/h && claude -p --model '"$MODEL"' --max-turns 1 --output-format json' <<< "$prompt")
    echo "$out" >> "$run/judge.raw"
    s=$(python3 -c 'import json,re,sys; r=json.loads(sys.stdin.read())["result"]; m=re.search(r"\{.*\}", r, re.S); print(json.loads(m.group(0))["ocena"])' <<< "$out" || echo "?")
    scores+=("$s")
  done
  python3 - "$run" "${scores[@]}" << 'EOF'
import json, pathlib, statistics, sys
run, s = pathlib.Path(sys.argv[1]), sys.argv[2:]
ok = [int(x) for x in s if x in ("0", "1", "2")]
res = {"oceny": s, "mediana": statistics.median(ok) if len(ok) == 3 else None}
(run / "judge.json").write_text(json.dumps(res))
print(run.name, res)
EOF
done
