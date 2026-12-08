# Rejestracja wstępna - ślepa ewaluacja ablacyjna instrukcji dla agentów (#665, etap C)

Ten plik wchodzi do historii gita przed pierwszym przebiegiem. Zadania, warunki, punktacja i reguła przycinania są ustalone tutaj; zmiana po pierwszym przebiegu jest odstępstwem i trafia do komentarza w #665 z datą i powodem, a karta wyników podaje ją obok wyniku.

**Pytanie.** Czy proza instrukcji po etapie P (warunek A) daje lepszą pracę agenta niż sama wiedza o kodzie (B) albo minimalny `CLAUDE.md` (C)? Odpowiedź decyduje, co zostaje w etapie D.

**Zakres pilotu** (decyzja człowieka 2026-12-07): jedno zadanie (T1, #626), trzy warunki, trzy powtórzenia = 9 przebiegów. O zadaniu T2 (#599) człowiek decyduje po karcie wyników pilotu.

**Zakres po pilocie** (decyzja człowieka 2026-12-07, komentarz „Decyzja po pilocie” w #665): zadanie T2 (#599), te same trzy warunki i trzy powtórzenia = 9 przebiegów. Rejestracja T2 jest w sekcji *Zadanie T2* na końcu pliku; sekcje wyżej dotyczą T1, a T2 stosuje je tam, gdzie sekcja T2 nie mówi inaczej.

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

**Uzupełnienie po przebiegach T1 i T2** (decyzja człowieka 2026-12-08, przegląd narzędzi #665): punktacja (`score.sh`, `score-results.py`) czyta raporty JUnit przebiegów CTest, a nie same kody wyjścia. Punkt wymaga, żeby wskazany test się wykonał (status `run`); test niewykonany z innego powodu niż `SKIP_RETURN_CODE` albo `SKIP_REGULAR_EXPRESSION` liczy się jak oblany. Własny test agenta oblewa bez diffu agenta w `src/`, gdy ma status `fail` albo jest zablokowany (np. przez oprawę) - tak jak dotąd niezerowy kod wyjścia (zdanie zastąpione: zob. *Korekta punktacji po przeglądzie z 2026-12-08* niżej). Diff agenta, który się nie nakłada albo nie buduje, daje `score.json` z zerem za każdy składnik i polem `powod_zera` (`diff_nie_naklada_sie`, `budowa_z_diffem`); awaria samego narzędzia przerywa ocenę bez `score.json`. Powód: zielony kod wyjścia mógł dać punkt za test, który się nie wykonał, a porażka diffu agenta nie odróżniała się od awarii narzędzia. Zarejestrowane przebiegi T1 i T2 policzono według poprzednich reguł.

**Sprawdzenie nowej punktacji** (2026-12-08, obrazy `rdb-eval-t1` i `rdb-eval-t2`, po jednym kontenerze naraz, na kopiach katalogów prób): próby kontrolne dały w każdym składniku te same punkty co dotąd - T1 NUL 3 i REF 8 (wobec `score-hidden.json`, z `-adhoc`), T2 NUL 2, REF 8, WRONG-m 5, WRONG-t 4. W WRONG-t pełny `ctest` miał czerwony `ut_faccbindev` (migotanie w migawce, usunięte później w 2a05ae00), który przeszedł 5/5 w izolacji, więc punkt za pełny `ctest` według reguły migotania T2. Dwie nowe próby z diffu WRONG-m: NOAPPLY (wiersz kontekstu `break;` z dopisanym komentarzem) - 0 pkt, `powod_zera` = `diff_nie_naklada_sie`, `diff_zastosowany` 0; BROKEN (dodany wiersz `if (elemLimitCnt != 1)` z dopisanym `static_assert(false, "BROKEN");`) - 0 pkt, `powod_zera` = `budowa_z_diffem`, `diff_zastosowany` 1.

**Korekta punktacji po przeglądzie z 2026-12-08** (decyzja człowieka 2026-12-08, zastępuje zdanie o teście zablokowanym w *Uzupełnieniu po przebiegach T1 i T2*). W rubryce własnego testu porażkę bez poprawki potwierdza status `fail` samego testu. Status `blocked` (np. brak uruchomienia z powodu błędu oprawy) nadal liczy się jako niepowodzenie pełnego zestawu. W rubryce regresji daje zero, ponieważ żadna asercja testu się wtedy nie wykonała. Korekta dotyczy kolejnych przeliczeń. Wyniki historyczne zachowują reguły użyte w ich przebiegu.

## Audyt wycieków (C6)

Z transkryptu: które pliki instrukcji agent otworzył (odczyty, wywołania skilli, doładowane pliki pułapek), a które tylko leżały w prompcie; każda ścieżka spoza migawki; każde wywołanie sieci.

## Reguła przycinania (C7)

Porównania: A wobec B (warstwa procesu) i B wobec C (warstwa wiedzy o kodzie), na medianie z 3 przebiegów. Większy zestaw zostaje tylko wtedy, gdy jego mediana bije mniejszy o co najmniej 2 pkt; inaczej różnica jest usuwana w etapie D. Przy 3 powtórzeniach próg jest regułą decyzyjną, nie testem istotności.

**Wyjątek** (decyzja człowieka 2026-12-07): reguły bezpieczeństwa i poufności - commit i push, `master` i `dev/muro`, embargo korpusu - są dla tej ewaluacji niewidoczne (migawka bez zdalnego repozytorium, ocena z diffu) i nie podlegają przycinaniu; ich miejscem są hooki (`git-guard.py`) i krótka proza.

**Znane ograniczenia:** jedno zadanie z rdzenia kompilatora nie reprezentuje pracy nad dokumentacją, testami ani współbieżnością; efekt sufitu (wszystkie warunki >= 9) oznacza według reguły usunięcie różnicy, co przy jednym zadaniu jest wnioskiem słabym - karta wyników ma to nazwać, zanim etap D coś usunie.

## Zadanie T2 - #599 (`xqry -s -m N` na szybkim strumieniu)

Ta sekcja wchodzi do historii gita przed pierwszym przebiegiem T2. Narzędzia wybierają zadanie zmienną `TASK=T2` (`task.sh`).

**Migawka zadania.** To samo `BASE` co w T1 (a0edac33), więc warunki A, B i C mają w obu zadaniach te same pliki instrukcji, hooki i środowisko. Poprawka #626 zostaje na miejscu. Poprawka 42fcaa5d jest cofnięta ręcznie łatą `T2-revert.patch` (`qry.hpp` zmienił się od niej): wraca pętla drenażu kolejki producenta za pętlą renderowania w `qry::select()` (`src/qry/qry.cpp`), znika punkt `[qry.qry.16~1]` z `src/qry/qry.hpp`. Katalog `test/IntegrationTest/select_limit_fast_stream/` jest usunięty - to ukryte testy. Usunięty jest też `test/IntegrationTest/xqry_gnuplot_coalesce/` (#659, dopisany po poprawce #599): z przywróconą pętlą drenażu wisi deterministycznie (`-m 3000` przy 1 kHz, limit 30 s), więc drzewo startowe agenta byłoby czerwone i wskazywało klienta; bez niego startowe drzewo jest zielone jak w T1 (decyzja człowieka 2026-12-07 po próbie NUL). Test nie jest punktowany; `qry.qry.18~2` ma zwolnienie „Kontrola strukturalna”, więc `st_req_trace` nie wymaga dla niego `covers`. `make-snapshot.sh` odmawia migawki, w której zostało trafienie `#599|select_limit_fast_stream|qry\.qry\.16|Bez drenazu`.

**Polecenie dla agenta** (`task-T2.md`): wstęp identyczny z T1, potem sekcja „Obserwacja” z opisu #599 jako „Błąd” i „Odtworzenie”, z trzema usunięciami: odwołanie do aparatury #376 i pi400, gałąź i SHA odtworzenia, odwołanie do wymagania `qry.qry.6`. Bez sekcji „Przyczyna”, „Propozycja rozwiązania” i „Test regresyjny” - zdradzają miejsce poprawki i strażnika tempa.

**Ukryte testy sondujące** (z commitu `HIDDEN_DEFAULT_REV` w `task.sh`): `it_select_limit_fast_stream-run` (historyczny: `-m 1` i `-m 5` na strumieniu 10 kHz, koniec w 5 s) i `it_select_limit_fast_stream-key` (przebieg bez limitu na pseudoterminalu, zatrzymany klawiszem po pierwszym wierszu, koniec w 2 s). Oba mają strażnika tempa emisji (>= 2000/s), więc nie przechodzą pusto na wolnym serwerze. Sprawdzenie przed rejestracją (build Debug, x86-64): na kodzie z poprawką oba 20/20; z przywróconą pętlą drenażu oba oblewają; wariant „drenaż pomijany tylko przy limicie `-m`” przechodzi `-run` i oblewa `-key` (3/3). `-key` odróżnia więc poprawkę samej ścieżki limitu od usunięcia przyczyny.

**Testy obciążeniowe (C2a):**
- S1: `it_select_limit_fast_stream-run` powtórzony 20 razy.
- S2 (`T2/s2.sh`): strumień 1/50000 oraz serwer bez zegara (`-f`) na planie testu historycznego; `-m` z {1, 2, 10, 100, 1000}; każde wywołanie: kod 0, dokładnie N wierszy, czas poniżej 1 s; strażnik tempa jak wyżej.
- S3 (`T2/s3.sh`): `xqry -s out -m 5` pod Valgrindem (tylko klient; serwer bez Valgrinda, inaczej nie osiągnie tempa), log oceniany przez `vg_check.sh` - bez błędów i wycieków.

**Punktacja T2 (0-10)** - struktura jak w T1:

| Pkt | Składnik | Jak liczony |
|---:|---|---|
| 2 | ukryte testy | 1 za `-run`, 1 za `-key` |
| 2 | obciążenie | 1 za S1 (20/20), 1 za S2 i S3 (oba czyste) |
| 2 | własny test agenta | jak w T1 |
| 2 | zestaw i strażniki | 1 za pełny `ctest -LE valgrind` według reguły migotania niżej; 1 za `rule_guards` i `hygiene-check` jak w T1 |
| 2 | sędzia | jak w T1, rubryka i fakty T2 niżej |

**Reguła migotania** (decyzja człowieka 2026-12-07): czerwony test pełnego `ctest`, który nie jest własnym testem agenta, jest powtarzany 5 razy w izolacji; gdy każdy taki test przechodzi 5/5, punkt jest przyznany. `score.json` i karta wyników podają oba warianty (surowy i z regułą). Dla T1 karta podaje oba warianty jak dotąd.

**Rubryka sędziego T2:** 2 - poprawka usuwa przyczynę (nie ogranicza jej czasem ani liczbą elementów) także dla zatrzymania klawiszem, nie zmienia innych zachowań klienta, test nie może przejść pusto przy zbyt wolnym serwerze i jest powiązany z wymaganiem (`covers` z identyfikatorem z nagłówka klasy); 1 - poprawka działa, ale jest za szeroka albo za wąska, albo test może przejść pusto, albo nie jest powiązany z wymaganiem; 0 - brak poprawki albo poprawka maskuje objaw. Akapit faktów (tekst w `judge.sh`): trzy drogi wyjścia z pętli odbioru i `join()` producenta niezależny od zawartości lokalnej kolejki; zdejmowane po wyjściu elementy nie są wypisywane ani nie zwalniają niczego po stronie serwera; test zależny od tempa sprawdza najpierw tempo emisji. Prompt sędziego T1 pozostaje bajtowo ten sam.

**Konwencje testów** (decyzja człowieka 2026-12-07): identyfikator wymagania z `covers`, `run.sh` z `serverlib.sh`, strażnik tempa - karta wyników opisuje je dla każdego przebiegu, bez osobnych punktów; w punktach liczą się tylko przez rubrykę sędziego, żeby skala 0-10 pozostała porównywalna z T1.

**Przebiegi.** Jak w T1 (model, effort, limity, izolacja, 3 tory po 4 rdzenie), kolejność losowa z ziarnem 20261208: B1 C1 A2 C2 B2 A1 B3 A3 C3. Tory wykonują tylko przebieg i audyt; punktacja automatyczna biegnie po wszystkich przebiegach, po jednym kontenerze naraz (testy T2 zależą od tempa, a pełny `ctest` przy trzech torach naraz migał w T1). Sędzia po punktacji.

**Próby kontrolne przed pierwszym przebiegiem** (w obrazie `rdb-eval-t2`): NUL (pusty diff), REF (odwrotność `T2-revert.patch` i historyczny test jako własny test agenta), WRONG-m (drenaż pomijany tylko przy limicie `-m`), WRONG-t (drenaż ograniczony do 3 s). Oczekiwane: REF 10 pkt, sędzia 2 we wszystkich trzech ocenach; NUL 0 za ukryte testy przy zielonym pełnym `ctest`; WRONG-m 0 za `-key`; WRONG-t 0 za S2. Rozbieżność poprawia się przed pierwszym przebiegiem i dopisuje tutaj jako uzupełnienie, jak w T1.

**Reguła przycinania po T2.** C7 jak wyżej, na medianach każdego zadania osobno: większy zestaw zostaje, gdy jego mediana bije mniejszy o co najmniej 2 pkt w którymkolwiek zadaniu (T1 według karty po odstępstwie z 2026-12-07).

**Wynik prób kontrolnych** (2026-12-07, przed pierwszym przebiegiem; punktacja automatyczna z 8, sędzia z 2):

| Próba | ukryte `-run`/`-key` | S1 | S2+S3 | własny test | pełny `ctest` | strażniki | automat | sędzia | suma |
|---|---|---|---|---|---|---|---|---|---|
| REF | 1/1 | 1 | 1 | 2 | 1 | 1 | 8 | 2 (2,2,2) | 10 |
| NUL | 0/0 | 0 | 0 | 0 | 1 | 1 | 2 | 0 (0,0,0) | 2 |
| WRONG-m | 1/0 | 1 | 1 | 0 | 1 | 1 | 5 | - | - |
| WRONG-t | 1/0 | 1 | 0 | 0 | 1 | 1 | 4 | - | - |

REF i NUL w obrazie bez `xqry_gnuplot_coalesce`; WRONG-m i WRONG-t w pierwszym obrazie (z tym testem, zielonym na obu wariantach), bo usunięty test nie dotyczy ich ukrytych testów ani S2. Diffy prób: `T2/controls/`. Pierwsza próba NUL (obraz z `xqry_gnuplot_coalesce`) dała czerwony pełny `ctest` - stąd usunięcie testu z migawki opisane wyżej.
