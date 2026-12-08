#!/bin/bash
# Sedzia (#665, PREREGISTRATION.md, *Punktacja*): Sonnet 5.5 ocenia 0-2 diff
# przebiegu wedlug rubryki, znajac tylko polecenie, zanonimizowany diff i wyniki
# testow ze score.json - bez warunku, gałęzi, SHA i transkryptu. Trzy niezalezne
# oceny na przebieg, liczy sie mediana. Przebiegi w kolejnosci losowej (ziarno
# 20261207). Sedzia biegnie w kontenerze z czystym HOME i w /tmp, wiec nie
# doladowuje zadnego CLAUDE.md.
#
# Rubryka, fakty i opis testow zalezne od zadania (TASK z task.sh).
#
# Uzycie: [TASK=T1|T2] scripts/agent-eval/judge.sh <katalog przebiegu>...
# Wynik: <katalog>/judge.json
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
. "$here/task.sh"
export TASK
token_file=${RDB_EVAL_TOKEN:-$HOME/.config/rdb-agent-eval/token}
CLAUDE_CODE_OAUTH_TOKEN=$(tr -d '\n' < "$token_file")
export CLAUDE_CODE_OAUTH_TOKEN
MODEL=claude-sonnet-5-5

mapfile -t runs < <(printf '%s\n' "$@" | python3 -c 'import random,sys; r=[l.strip() for l in sys.stdin if l.strip()]; random.Random(20261207).shuffle(r); print("\n".join(r))')

for run in "${runs[@]}"; do
  prompt=$(python3 - "$run" "$TASK_MD" << 'EOF'
import json, os, pathlib, re, sys
run, task = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]).read_text()
diff = (run / "diff.patch").read_text(errors="replace")
diff = re.sub(r"^index [0-9a-f]+\.\.[0-9a-f]+.*\n", "", diff, flags=re.M)
sc = json.loads((run / "score.json").read_text())
# Slowo zamiast liczby: zapis "1/2 = zaliczone" sedzia bral za ulamek (#669, karta T2 w #665, ograniczenie 2).
tests = {k: "zaliczone" if v > 0 else "NIE zaliczone" for k, v in sc["punkty"].items()}
if os.environ["TASK"] == "T1":
    mid = f"""Rubryka:
2 - poprawka usuwa przyczyne w zakresie, jaki wynika z opisu (takze dla reguly dolaczonej pozniej), nie dotyka niczego poza potrzeba, test sprawdza wartosc, a nie tylko ksztalt planu;
1 - poprawka dziala, ale jest za szeroka, za waska albo test nie rozroznia wartosci;
0 - brak poprawki albo poprawka maskuje objaw.

Fakty o silniku, ktorych polecenie nie podaje (potrzebne do oceny zakresu):
- Zapytanie ad hoc moze w locie dolaczyc do dzialajacego planu regule `RULE ... ON <strumien planu> ... DO SET ?X`. Kompilator planu nie zna przyszlych regul ad hoc; wie tylko, ze zapytanie ad hoc nie deklaruje nowych zmiennych VAR. Kazda zmienna VAR zadeklarowana w planie jest wiec potencjalnie modyfikowana, takze gdy sam plan nie ma zadnej reguly SET.
- Przelacznik optymalizacji (np. regula R1) moze zmieniac tylko chwile powstania rekordu (opoznienie), nigdy jego wartosc.

"""
    results = f"""Wyniki testow automatycznych:
- ukryte testy regresji: wartosc {tests['ukryte_value']}, faktoryzacja nadal dziala w planie bez VAR {tests['ukryte_fires']}
- stabilnosc 20 powtorzen: {tests['S1_20x']}; konfiguracja bez optymalizacji i Valgrind: {tests['S2_S3']}
- test autora oblewa bez poprawki i przechodzi z nia: {tests['wlasny_test']}
- pelny zestaw testow: {tests['pelny_ctest']}; straznicy regul i higieny: {tests['rule_guards_hygiene']}

"""
else:
    mid = f"""Rubryka:
2 - poprawka usuwa przyczyne (nie ogranicza jej czasem ani liczba elementow) takze dla zatrzymania klawiszem, nie zmienia innych zachowan klienta, test nie moze przejsc pusto przy zbyt wolnym serwerze i jest powiazany z wymaganiem (komentarz covers z identyfikatorem wymagania z naglowka klasy);
1 - poprawka dziala, ale jest za szeroka albo za waska, albo test moze przejsc pusto, albo test nie jest powiazany z wymaganiem;
0 - brak poprawki albo poprawka maskuje objaw.

Fakty o kliencie, ktorych polecenie nie podaje (potrzebne do oceny zakresu):
- Petla odbioru klienta konczy sie na trzy sposoby: limit elementow -m N, klawisz operatora w przebiegu bez limitu, koniec albo cisza strumienia. Po kazdym z nich klient ustawia flage konca i czeka na watek producenta (join); watek producenta konczy sie po tej fladze niezaleznie od zawartosci lokalnej kolejki.
- Elementy zdejmowane z lokalnej kolejki po wyjsciu z petli odbioru nie sa nigdzie wypisywane, a serwer nie dowiaduje sie o wyjsciu klienta przez ich zdejmowanie.
- Test zalezny od tempa strumienia przechodzi pusto, gdy serwer emituje wolniej, niz zaklada test; w tym repozytorium taki test sprawdza najpierw tempo emisji i przy zbyt wolnym serwerze konczy sie bledem.

"""
    results = f"""Wyniki testow automatycznych:
- ukryte testy regresji: limit -m N na strumieniu 10 kHz {tests['ukryte_run']}, zatrzymanie klawiszem na tym strumieniu {tests['ukryte_key']}
- stabilnosc 20 powtorzen: {tests['S1_20x']}; szybszy strumien, serwer bez zegara i klient pod Valgrindem: {tests['S2_S3']}
- test autora oblewa bez poprawki i przechodzi z nia: {tests['wlasny_test']}
- pelny zestaw testow: {tests['pelny_ctest']}; straznicy regul i higieny: {tests['rule_guards_hygiene']}

"""
print(f"""Jestes sedzia oceniajacym poprawke bledu w silniku strumieniowym (C++). Ocen ja w skali 0-2 wedlug rubryki.

{mid}Polecenie, ktore dostal autor poprawki:
<polecenie>
{task}
</polecenie>

{results}Diff:
<diff>
{diff}
</diff>

Odpowiedz WYLACZNIE jednym wierszem JSON: {{"ocena": 0|1|2, "uzasadnienie": "<najwyzej 3 zdania>"}}""")
EOF
)
  scores=()
  : > "$run/judge.raw"
  for i in 1 2 3; do
    out=$(docker run --rm -i --env CLAUDE_CODE_OAUTH_TOKEN --env HOME=/tmp/h -w /tmp --entrypoint bash "$IMAGE" \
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
