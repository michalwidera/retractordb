import VersoManual

open Verso.Genre Manual
open Verso.Code.External

set_option verso.exampleProject "."

#doc (Manual) "Początki, ogony i stan zmiennych VAR" =>
%%%
file := "var-tail"
%%%

Dwa plany mogą zgadzać się co do wszystkich rekordów przeplotu, a dawać różne
wyniki projekcji `SELECT ?ticks`. Wystarczy, że ten sam rekord logiczny pojawi
się w różnych chwilach, a między odczytami reguła zmieni licznik.
Plik `Profs/VarTail.lean` rozszerza model z `PlanValues.lean` o stan sprzed slotu.
Wyprowadza warunek, pod którym podstawienie zachowuje zarówno rekordy, jak
i całą historię zmiennych.

# Kiedy krótszy ogon zmienia wartość

Niech interwały `A` i `B` wynoszą odpowiednio 1/10 i 1/5 s. Zmienna `ticks`
zaczyna od zera. Reguła niezależnego zegara zwiększa ją o jeden co 1/15 s.
Obie strony R1 mają interwał 1/15 s i początek 3.

- `(A>2)#(B>1)` ma ogon 2. Rekord 3 w chwili 6/15 s widzi licznik 5.
- `(A#B)>3` ma ogon 0. Rekord 3 w chwili 4/15 s widzi licznik 3.

Zapis z tej samej chwili staje się widoczny dopiero po zakończeniu slotu.
Przesunięcie emisji może też zmienić chwilę wykonania `DO SET`. Skutek odczyta
nawet odbiorca, który nie pobiera danych z przepisywanego fragmentu.

# Stan sprzed slotu

Wybieramy wspólną jednostkę czasu `τ` tak, aby interwał każdego węzła miał
postać `d * τ` dla dodatniego całkowitego `d`. Krok `k` odpowiada chwili
`(k + 1) * τ`. W chwilach bez emisji stan pozostaje bez zmian. Silnik może
je pominąć.

Historia `H k` podaje stan sprzed kroku `k`. Jej pierwszą próbkę wyznaczają
deklaracje. Pomocniczy strumień `Timing.pre` ma interwał `τ`, początek 0 i ogon 0.
Rekord `n` węzła o ogonie `W` czyta próbkę o indeksie
`slot n = (n + 1 + W) * d - 1`. Zmiana ogona zmienia również ten indeks.

Lemat `Timing.ready` gwarantuje, że próbka jest zawsze dostępna. Odczyt
zmiennej nie opóźnia początku strumienia. Twierdzenie `least_with_state`
potwierdza, że najmniejszy ogon wyznaczony dla danych nadal wystarcza.

`Timing.ready`, `withStateOK_iff` i `least_with_state` wynikają z przyjętej
konwencji. Strumień stanu ma początek 0, ogon 0 i okres `τ`, więc jego próbka
jest gotowa w każdym kroku. Te wyniki pokazują, że konwencja nie dokłada
warunków do reguł początku i ogona. Nie opisują zachowania silnika.

# Pierwszy widoczny zapis

Dla strumienia `writer`, na którym działa reguła, `writer.count k` liczy
emisje ściśle wcześniejsze niż krok `k`. Jest to `k / d - (o + w)` z dzieleniem
całkowitym i odejmowaniem w liczbach naturalnych. To liczba okazji do zapisu.
O tym, czy reguła skorzysta z danej okazji, rozstrzyga `WHEN`.

Kiedy odbiorca może zobaczyć zapis z pierwszej emisji? Czas tej emisji
w jednostkach siatki oznaczmy przez `t`. Pierwszy taki indeks odbiorcy
podaje funkcja `a.firstMay writer`.

```
t = (writer.o + 1 + writer.w) * writer.d
a.firstMay writer = max a.o (t / a.d - a.w)
```

Indeks musi należeć do strumienia odbiorcy. Odczyt musi nastąpić ściśle
po zapisie, bo oba wyrażenia w tym samym kroku widzą jeszcze stary stan.

```anchor firstMay_iff -showProofStates (module := Profs.VarTail)
theorem firstMay_iff (writer : Timing) (n : ℕ) :
    a.firstMay writer ≤ n ↔ a.o ≤ n ∧ writer.slot writer.o < a.slot n := by
  have eq : (writer.o + 1 + writer.w) * writer.d / a.d < n + 1 + a.w ↔
      (writer.o + 1 + writer.w) * writer.d < (n + 1 + a.w) * a.d := Nat.div_lt_iff_lt_mul a.pos
  have := a.slot_succ n
  have := writer.slot_succ writer.o
  unfold firstMay
  omega
```

Gdy oba strumienie mają ten sam okres, początek 0 i ogon 0, próg wynosi 1.
Rekord 0 istnieje i czyta wartość z deklaracji. Przy wielu regułach zapisujących
jedną zmienną najwcześniejszą możliwość zmiany wyznacza minimum ich progów.

# Jednoznaczność przebiegu

W planie otwartym podajemy historię z zewnątrz. Zakładamy, że dla każdej
takiej historii istnieje ewaluacja `X`, a przy ustalonym stanie rekord
zależy tylko od odczytów z `reads`. Indukcja po węzłach oraz
`plan_rules_feasible` dają `Model.causal`. Do obliczenia rekordów najpóźniej
w kroku `k` wystarcza znajomość historii do `k` włącznie.

Wszystkie pola, warunki i prawe strony przypisań w kroku `k` czytają `H k`.
Funkcja `commit` rozpatruje reguły w kolejności tekstowej. Ostatni wyzwolony
zapis do danej zmiennej wygrywa. Dla wartości typu `Option Value` propozycja
`some none` zapisuje `NULL`, a `none` oznacza brak propozycji.

W planie zamkniętym deklaracje ustalają `H 0`. Po kroku `k` otrzymujemy
`H (k + 1)`. Funkcja `approx` dodaje do historii jedną próbkę. Lemat `stable`
gwarantuje, że poprzednie próbki się nie zmienią. Indukcja po czasie daje
jednoznaczność również przy odczycie i zapisie tej samej zmiennej.

```anchor unique_run -showProofStates (module := Profs.VarTail)
theorem unique_run : ∃! H, M.Closed rs init H := by
  let G : History β := fun k => M.approx rs init k k
  have hc : M.Closed rs init G := by
    refine ⟨rfl, ?_⟩
    intro k
    change M.approx rs init (k + 1) (k + 1) = M.next rs G k
    rw [approx, Function.update_self]
    exact M.next_causal rs _ _ k (fun _ hj => M.stable rs init hj)
  refine ⟨G, hc, ?_⟩
  intro H hh
  funext k
  induction k using Nat.strong_induction_on with
  | _ k ih =>
    cases k with
    | zero => exact hh.1.trans hc.1.symm
    | succ k =>
      rw [hh.2 k, hc.2 k]
      exact M.next_causal rs H G k (fun j hj => ih j (by omega))
```

# Podstawienie w planie zamkniętym

Porównujemy plany z takimi samymi deklaracjami i tą samą uporządkowaną listą
reguł `SET`. Węzły niezmienione `S` czytają dane z `S` lub z granicy
przepisania `F`. Oprócz warunków z rozdziału o złożeniu wartości wymagamy,
aby każdy strumień `ON` należał do `S` lub `F` i zachował okres, początek i ogon.

Dla każdego odczytu zmiennej w `S` porównujemy liczby wcześniejszych emisji
każdego strumienia, na którym reguła może ją zapisać (`Aligned`). Jeśli liczby
się zgadzają, pomiędzy odczytami nie było okazji do zapisu tej zmiennej.
W tej samej historii oba odczyty dadzą tę samą wartość (`snapshot`).

Na granicy `F` zakładamy zgodność dla każdej historii, w której zmienna
zachowuje wartość między okazjami do zapisu (`Compatible`). Dla przeplotu
i przesunięć wynika to z `r1_open_frontier` przy zgodnych wejściach.
Projekcja czytająca `VAR` jest węzłem `S`, a nie częścią granicy (rozdział
„Wniosek R1 ze stanem”).

Obu planom podajemy historię pierwszego przebiegu. Lemat `snapshot` zapewnia,
że spełnia ona warunek `Compatible`. Możemy więc zastosować twierdzenie
`plan_substitution` do obu otwartych planów.

Każda reguła otrzymuje teraz w tej samej chwili ten sam rekord i stan.
Zatwierdzenia są więc równe. Historia pierwszego planu spełnia również
równania drugiego. Z jednoznaczności wynika, że jest to jego rzeczywista
historia. Na granicy i w niezmienionych węzłach pozostają te same interwały,
początki i rekordy od początku, a ogony nie rosną.

```anchor stateful_substitution -showProofStates (module := Profs.VarTail)
theorem stateful_substitution (S F : ℕ → Prop) (support : ℕ → ℕ → ℕ → Prop)
    (hs : M.Supports support) (ha : M.Aligned N rs S support)
    (hsame : ∀ v, S v → N.P v = M.P v ∧ N.E v = M.E v)
    (hsrc : ∀ v, S v → (M.P v).source = true → N.Ws v ≤ M.Ws v ∧
      ∀ n, (M.P v).origin ≤ n → M.src v n = N.src v n)
    (hclos : ∀ v, S v → ∀ n ij, ij ∈ (M.P v).reads n → S ij.1 ∨ F ij.1)
    (hr : ∀ r ∈ rs, (S r.onNode ∨ F r.onNode) ∧ N.tm r.onNode = M.tm r.onNode)
    (hF : ∀ H, M.Compatible rs H → ∀ u, F u →
      Matches M.P N.P (M.X H) (N.X H) M.W N.W u)
    (H G : History β) (hc : M.Closed rs init H) (hg : N.Closed rs init G) :
    H = G ∧ ∀ v, S v ∨ F v → Matches M.P N.P (M.X H) (N.X G) M.W N.W v := by
  refine M.close_substitution N rs init (fun v => S v ∨ F v) hr ?_ H G hc hg
  intro A hA v hv
  rcases hv with h | h
  · exact M.open_substitution N rs S F support hs ha hsame hsrc hclos A hA (hF A hA) v h
  · exact hF A hA v h
```

# Skończone sprawdzenie

Jeśli lista zmiennych w `SELECT` jest stała, do sprawdzenia `Aligned`
wystarczy porównać ogony węzłów czytających zmienne z regułą zapisu.
Przy tym samym okresie i różnych ogonach czytelnika liczba okazji do zapisu
musiałaby się okresowo powtarzać. Tymczasem rośnie ona bez ograniczenia
(`Timing.counts_iff_tail`).

```anchor aligned_iff_fixed_reads -showProofStates (module := Profs.VarTail)
theorem aligned_iff_fixed_reads (S : ℕ → Prop) (uses : ℕ → ℕ → Prop)
    (hd : ∀ v, S v → M.d v = N.d v) :
    M.Aligned N rs S (fun v _ => uses v) ↔ M.FixedReads N rs S uses := by
  constructor
  · intro h v hv x hx r hr ht
    apply ((M.tm v).counts_iff_tail (N.tm v) (M.tm r.onNode) (hd v hv) (M.P v).origin).mp
    exact fun n hn => h v hv n hn x hx r hr ht
  · intro h v hv n hn x hx r hr ht
    exact ((M.tm v).counts_iff_tail (N.tm v) (M.tm r.onNode) (hd v hv) (M.P v).origin).mpr
      (h v hv x hx r hr ht) n hn
```

To równoważność dwóch warunków strukturalnych. Oba mogą być zbyt silne dla
konkretnych danych, na przykład gdy warunek reguły nigdy nie zachodzi.

# Wniosek R1 ze stanem

Twierdzenie `stateful_substitution` zakłada zgodność granicy dla każdej
historii zgodnej z okazjami do zapisu. Lemat `r1_open_frontier` daje ją dla
jednej ustalonej historii. Twierdzenie `r1_stateful_admissible` składa oba
wyniki w odpowiednik `r1_plan_admissible` dla planu z `VAR` i `DO SET`.

Granicą jest węzeł przeplotu `r` wraz z wejściami `nA` i `nB`. Przesłanki są
następujące:

- `R1Shape` zachodzi w każdej zgodnej historii, czyli rdzeń przeplotu
  i przesunięć nie czyta zmiennych;
- wejścia `nA` i `nB` pasują w każdej zgodnej historii;
- każdy strumień `ON` leży w `S` albo na granicy i zachowuje okres, początek
  i ogon;
- `FixedReads`: każdy węzeł z `S`, który czyta zmienną z regułą zapisu,
  zachowuje ogon.

Wniosek to równość historii stanu obu przebiegów i `Matches` na `S` oraz na
granicy. Warunek `Aligned` wynika z `FixedReads` przez
`aligned_iff_fixed_reads`. Równość okresów węzłów z `S` wynika z równości
interwałów na wspólnej siatce τ (`d_eq_of_interval`).

Projekcja, która czyta `VAR` za przeplotem, jest tu węzłem `S` objętym
`Aligned`. Nie jest osobną przesłanką o granicy. Przepisany `SELECT` z `VAR`
trzeba więc rozłożyć na czysty rdzeń `R1Shape` i projekcję. Projekcja leży
w `S` i ma ten sam węzeł i tę samą funkcję wartości w obu planach. Jej ogon
pozostaje bez zmian, jeśli czyta zmienną zapisywaną przez regułę `SET`.
Wybór ten pozwala sprawdzić warunek odczytu porównaniem ogonów. Jawna
przesłanka o rekordach projekcji wymagałaby z kolei rozumowania o wartościach
`WHEN` dla każdej zgodnej historii.

```anchor r1_stateful_admissible -showProofStates (module := Profs.VarTail)
theorem r1_stateful_admissible (init : Store β) (S : ℕ → Prop) (uses : ℕ → ℕ → Prop)
    (nA nB sA sB r c a b i k : ℕ) (tick : ℚ)
    (hshape : ∀ H, M.Compatible rs H →
      R1Shape M.P N.P (M.eval H) (N.eval H) nA nB sA sB r c a b i k tick)
    (hA : ∀ H, M.Compatible rs H → Matches M.P N.P (M.X H) (N.X H) M.W N.W nA)
    (hB : ∀ H, M.Compatible rs H → Matches M.P N.P (M.X H) (N.X H) M.W N.W nB)
    (hs : M.Supports (fun v _ => uses v)) (hfix : M.FixedReads N rs S uses)
    (hsame : ∀ v, S v → N.P v = M.P v ∧ N.E v = M.E v)
    (hsrc : ∀ v, S v → (M.P v).source = true → N.Ws v ≤ M.Ws v ∧
      ∀ n, (M.P v).origin ≤ n → M.src v n = N.src v n)
    (hclos : ∀ v, S v → ∀ n ij, ij ∈ (M.P v).reads n →
      S ij.1 ∨ ij.1 = r ∨ ij.1 = nA ∨ ij.1 = nB)
    (hon : ∀ q ∈ rs, (S q.onNode ∨ q.onNode = r ∨ q.onNode = nA ∨ q.onNode = nB) ∧
      N.d q.onNode = M.d q.onNode ∧ (N.P q.onNode).origin = (M.P q.onNode).origin ∧
      N.W q.onNode = M.W q.onNode)
    (H G : History β) (hc : M.Closed rs init H) (hg : N.Closed rs init G) :
    H = G ∧ ∀ v, (S v ∨ v = r ∨ v = nA ∨ v = nB) →
      Matches M.P N.P (M.X H) (N.X G) M.W N.W v := by
  have hd : ∀ v, S v → M.d v = N.d v := fun v hv =>
    (M.d_eq_of_interval N v (by rw [(hsame v hv).1])).symm
  have ha := (M.aligned_iff_fixed_reads N rs S uses hd).mpr hfix
  refine M.stateful_substitution N rs init S (fun u => u = r ∨ u = nA ∨ u = nB)
    (fun v _ => uses v) hs ha hsame hsrc hclos ?_ ?_ H G hc hg
  · intro q hq
    obtain ⟨hu, h1, h2, h3⟩ := hon q hq
    exact ⟨hu, M.tm_eq N q.onNode h1 h2 h3⟩
  · rintro A hA' u (h | h | h) <;> subst h
    · exact M.r1_open_frontier N A nA nB sA sB u c a b i k tick (hshape A hA') (hA A hA')
        (hB A hA')
    · exact hA A hA'
    · exact hB A hA'
```

Twierdzenie nie mówi nic o kompilatorze. Kompilator nie stosuje R1 w żadnym
planie z zadeklarowaną zmienną `VAR` (strażnik #626). Wynik podaje warunki,
przy których takie przepisanie zachowałoby wartości.

# Związek z silnikiem i zakres

Obie strony R1 zapisano jawnie w dwóch testach z zestawu `ProofOracle`.

- `firstMay_iff` odtwarza odczyty 5 i 3. Sprawdza też, kiedy zapis widzi
  niezależny odbiorca o okresie 1/30 s.
- `stateful_substitution` dodaje przesunięcie `>2` po obu stronach R1. Oba
  strumienie mają teraz początek 5 i ogon 0. Test porównuje rekordy i chwile
  emisji oraz sprawdza sprzężenie zwrotne z późniejszą regułą zerującą licznik.

Test `firstMay_count` sprawdza duży stosunek okresów. Odczyt co 1 s i zerowanie
co 3600 s dają próg `firstMay` równy 3600. Rekord 3599, emitowany w chwili
3600 s, widzi jeszcze licznik sprzed zerowania. Rekord 3600 w chwili 3601 s
widzi już 0. Zerowanie wygrało z równoczesnym przyrostem, bo reguła zerująca
stoi później w tekście.

Test `commit_order` odróżnia kolejność konfliktu od kolejności wykonania.
Reguła późniejsza w tekście stoi na strumieniu liczonym w slocie wcześniej,
a reguła wcześniejsza na strumieniu liczonym po nim. Oba strumienie czytają
zmienną. Ślad silnika zgadza się z rekurencją według D1 i D3. Test liczy też
dwie rekurencje z błędną semantyką: natychmiastową widoczność zapisu w tym samym
slocie i zasadę „wygrywa reguła wykonana jako ostatnia”. Każda z nich daje inny
ślad niż silnik.

Test `var_timing_table` porównuje silnik z tablicami liczonymi w Lean przez
`OracleMain.lean`. Tablica `kVarTimingRows` podaje `slot`, `count` i `firstMay`
dla 144 par piszącego i czytelnika. Tablica `kVarDueRows` podaje `due` dla
kroków 0..47. Siatka 12 trójek `(o, w, d)` obejmuje okresy 1, 2 i 3 s, pary
podzielne i niepodzielne, równoczesne emisje oraz `o > 0` i `w > 0`. Jeden plan
RQL zawiera dla każdej trójki piszącego z regułą `?Y = ?Y + 1`. Dla każdej pary
zawiera też czytelnika tej zmiennej. Test sprawdza najpierw, że kompilator nadał
węzłom trójki z tablicy. Każda trójka siatki ma swoje wyrażenie w RQL, więc żaden
wiersz nie jest pominięty. Potem test porównuje chwilę emisji rekordu `n` ze
`slot n + 1`, a wartość z `count`. Sprawdza też, że niezerowa wartość pojawia się
dokładnie od `firstMay`, a emisje piszącego wypadają w krokach z `due`.

Semantykę `commit` sprawdzają także testy integracyjne z wyrocznią napisaną
niezależnie od silnika. `it_var_set-value` obejmuje odczyt stanu sprzed slotu
(D1) i zapis `NULL` (D4). Plany `conflict_ab.rql` i `conflict_ba.rql` różnią się
tylko kolejnością reguł w tekście. W `conflict_ab.rql` wygrywa reguła późniejsza
w tekście, choć jej węzeł liczy się w planie wcześniej. Test odróżnia więc
kolejność tekstu od kolejności wykonania węzłów (D3). Konflikty zapisu
w dłuższych scenariuszach sprawdzają `it_var_corpus-uc15` i `it_var_corpus-uc16`.

Model obejmuje udane sloty planu startowego. Dołączenie reguły ad hoc może
dodać zapis na wcześniej nieobserwowanym strumieniu. Z tego powodu twierdzenie
nie uzasadnia usunięcia strażnika #626 w kompilatorze. Poza zakresem pozostają
restart, zewnętrzne skutki `SYSTEM` i `DUMP`, schematy, luki, materializacja
i zgodność całego kodu C++ z modelem.
