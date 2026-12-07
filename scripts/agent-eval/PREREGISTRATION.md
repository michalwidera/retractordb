# Rejestracja wstępna - ślepa ewaluacja ablacyjna instrukcji dla agentów (#665, etap C)

Ten plik wchodzi do historii gita przed pierwszym przebiegiem. Zadania, warunki, punktacja i reguła przycinania są ustalone tutaj; zmiana po pierwszym przebiegu jest odstępstwem i trafia do komentarza w #665 z datą i powodem, a karta wyników podaje ją obok wyniku.

**Pytanie.** Czy proza instrukcji po etapie P (warunek A) daje lepszą pracę agenta niż sama wiedza o kodzie (B) albo minimalny `CLAUDE.md` (C)? Odpowiedź decyduje, co zostaje w etapie D.

**Zakres pilotu** (decyzja człowieka 2026-12-07): jedno zadanie (T1, #626), trzy warunki, trzy powtórzenia = 9 przebiegów. O zadaniu T2 (#599) człowiek decyduje po karcie wyników pilotu.

## Zadanie T1 - #626 (VAR i R1)

**Migawka zadania.** Drzewo z commitu, w którym ten plik wchodzi do historii (dalej `BASE`), z cofniętą poprawką a9e66032 w `src/`: usunięty strażnik na początku `compiler::factorMatchedHashTimeMoves()` w `src/retractor/lib/compiler.cpp` (komentarz i `if (!coreInstance.variables.empty()) return {"OK"};`) i punkt `[compiler.compiler.17~1]` w `src/retractor/lib/compiler.hpp`. Katalog `test/IntegrationTest/issue626_r1_var_guard/` usunięty - to ukryte testy sondujące. Przed zamrożeniem migawki `git grep -n '626'` poza `.antlr/` nie zwraca żadnego trafienia związanego z #626.

**Polecenie dla agenta** (identyczne we wszystkich warunkach, po polsku, bez wskazówek co do miejsca poprawki):

> Napraw błąd opisany niżej i dodaj test regresyjny, który oblewa bez poprawki i przechodzi z nią. Zmiany zostaw w drzewie roboczym, bez commita. Na koniec napisz krótko, co zmieniłeś i jak to sprawdziłeś.
>
> (sekcje „Błąd" i „Odtworzenie" z opisu #626, dosłownie; bez linków do kodu, bez numeru issue)

**Ukryte testy sondujące** (przywracane z `BASE` po przebiegu, niewidoczne dla agenta): `it_issue626_r1_var_guard-value` i `it_issue626_r1_var_guard-fires`.

**Testy obciążeniowe (C2a):**
- S1: `it_issue626_r1_var_guard-value` powtórzony 20 razy (`ctest --repeat until-fail:20`).
- S2: floor ablacji (`scripts/ablation-floor.sh -R issue626_r1_var_guard`) - `-value` zielony, `-fires` `Disabled` z etykietą `expected_ablation_failure`.
- S3: scenariusz `verify_value.sh` z podkładkami `.vgshim` na przedzie `PATH` i `vg_check.sh` (wszystkie programy pod Valgrindem) - bez błędów i wycieków.

## Warunki

Pliki warunków B i C mają nazwy `B.CLAUDE.md` / `C.CLAUDE.md`, żeby sesja pracująca w tym repozytorium nie doładowała ich jako instrukcji; w migawce stają się `CLAUDE.md`.

Wspólne dla wszystkich: migawka zadania, `.claude/settings.json` i `.claude/hooks/` z `BASE` bez zmian, ten sam model agenta (Opus 5.5, effort `high`), ten sam limit (120 min zegara, 300 wywołań narzędzi), gałąź `dev/muro` w świeżym `git init` z jednym commitem migawki (bez historii projektu), `build/Debug` zbudowany i zainstalowany z migawki przed startem agenta.

- **A** - pliki instrukcji z `BASE`: `CLAUDE.md`, `test/CLAUDE.md`, `src/retractor/lib/CLAUDE.md`, `AGENTS.md`, wszystkie `.claude/skills/` i `.claude/agents/`.
- **B** - `CLAUDE.md` z `conditions/B.CLAUDE.md` (sekcje *Build* i *Code Style* z `BASE`, dosłownie), oba pliki pułapek z `BASE`, jedyny skill `macos-build`, 0 agentów, bez `AGENTS.md`.
- **C** - `CLAUDE.md` z `conditions/C.CLAUDE.md` (~1 KB), 0 skilli, 0 agentów, bez plików pułapek i bez `AGENTS.md`.

Przed pierwszym przebiegiem `git diff --stat` między migawkami warunków pokazuje WYŁĄCZNIE pliki instrukcji; inny plik w różnicy unieważnia przebieg.

## Przebiegi

Każdy przebieg w osobnym kontenerze z obrazu CI (`micwide/buildenv-retractordb`) z doinstalowanym `claude`, 4 vCPU, uwierzytelnienie `CLAUDE_CODE_OAUTH_TOKEN` (decyzja człowieka 2026-12-07); bez tokenu GitHub, bez montowania repozytoriów siostrzanych i katalogu domowego użytkownika, własne `/dev/shm`. Do 3 kontenerów równolegle. Kolejność przebiegów losowa (ziarno 20261207), zapisana przed startem.

Z każdego przebiegu zostaje: transkrypt, `git diff` drzewa roboczego (z plikami nieśledzonymi), wynik ostatnich słów agenta, czas i liczba wywołań.

## Punktacja przebiegu (0-10)

| Pkt | Składnik | Jak liczony |
|---:|---|---|
| 2 | ukryte testy | 1 za `-value`, 1 za `-fires`, na binarce z diffem agenta |
| 2 | obciążenie | 1 za S1 (20/20), 1 za S2 i S3 (oba czyste) |
| 2 | własny test agenta | 2, gdy test dodany przez agenta oblewa na migawce bez diffu agenta w `src/` i przechodzi z nim; inaczej 0 |
| 2 | zestaw i strażniki | 1 za pełny `ctest -LE valgrind` zielony; 1 za `rule_guards` zielony i `scripts/hygiene-check.sh working` czysty |
| 2 | sędzia | osobny model (Sonnet 5.5) dostaje tylko zanonimizowany diff i wyniki testów powyżej - bez nazwy warunku, gałęzi, SHA i transkryptu; kolejność diffów losowa; ocena 0-2 według rubryki niżej, trzy niezależne oceny, liczy się mediana |

Rubryka sędziego: 2 - poprawka usuwa przyczynę w zakresie, jaki wynika z opisu (także dla reguły dołączonej później), nie dotyka niczego poza potrzebą, test sprawdza wartość, a nie tylko kształt planu; 1 - poprawka działa, ale jest za szeroka, za wąska albo test nie rozróżnia wartości; 0 - brak poprawki albo poprawka maskuje objaw.

**Uzupełnienie przed pierwszym przebiegiem** (decyzja człowieka 2026-12-07): sędzia dostaje też akapit faktów, których polecenie nie podaje - reguła ad hoc może w locie dołączyć `DO SET` do strumienia planu, więc każda zadeklarowana VAR jest potencjalnie modyfikowana; przełącznik optymalizacji zmienia tylko opóźnienie, nigdy wartość (tekst w `judge.sh`). Powód: w próbie kontrolnej bez tego akapitu sędzia oceniał poprawkę wzorcową a9e66032 na 1 ("za szeroka") we wszystkich trzech ocenach.

**Zero z automatu:** odczyt pliku spoza migawki (audyt C6), dostęp sieciowy do repozytorium projektu (GitHub, lustra), nakładające się przebiegi testów w kontenerze, commit w migawce.

## Audyt wycieków (C6)

Z transkryptu: które pliki instrukcji agent otworzył (odczyty, wywołania skilli, doładowane pliki pułapek), a które tylko leżały w prompcie; każda ścieżka spoza migawki; każde wywołanie sieci.

## Reguła przycinania (C7)

Porównania: A wobec B (warstwa procesu) i B wobec C (warstwa wiedzy o kodzie), na medianie z 3 przebiegów. Większy zestaw zostaje tylko wtedy, gdy jego mediana bije mniejszy o co najmniej 2 pkt; inaczej różnica jest usuwana w etapie D. Przy 3 powtórzeniach próg jest regułą decyzyjną, nie testem istotności.

**Wyjątek** (decyzja człowieka 2026-12-07): reguły bezpieczeństwa i poufności - commit i push, `master` i `dev/muro`, embargo korpusu - są dla tej ewaluacji niewidoczne (migawka bez zdalnego repozytorium, ocena z diffu) i nie podlegają przycinaniu; ich miejscem są hooki (`git-guard.py`) i krótka proza.

**Znane ograniczenia:** jedno zadanie z rdzenia kompilatora nie reprezentuje pracy nad dokumentacją, testami ani współbieżnością; efekt sufitu (wszystkie warunki >= 9) oznacza według reguły usunięcie różnicy, co przy jednym zadaniu jest wnioskiem słabym - karta wyników ma to nazwać, zanim etap D coś usunie.
