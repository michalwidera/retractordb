module

public import Profs.PlanValues

@[expose] public section

namespace Profs.VarTail

/- Rachunek początków i ogonów dla VAR i DO SET.

   Krok k oznacza chwilę (k + 1)τ na wspólnej siatce obu planów. H k to stan sprzed
   obliczeń tego kroku. W chwili bez emisji stan pozostaje bez zmian. Węzeł czyta
   H w kroku emisji rekordu, więc skrócenie ogona może zmienić jego wartość (#626).

   Model.stateful_substitution stosuje plan_substitution dla zadanej historii H,
   a następnie dowodzi, że po uwzględnieniu zapisów SET oba plany mają tę samą
   historię. Model.aligned_iff_fixed_reads sprowadza warunek zgodności odczytów
   do porównania ogonów, gdy zbiór czytanych zmiennych nie zależy od indeksu.

   Zakładamy stałą listę reguł SET, udane sloty i lokalność obliczeń przy ustalonym
   stanie. Dowód nie obejmuje zmian planu ad hoc, restartów, akcji DUMP i SYSTEM
   ani zgodności implementacji C++ z modelem. -/

abbrev Store (β : Type) := ℕ → β
abbrev History (β : Type) := ℕ → Store β
abbrev Rows (α : Type) := ℕ → ℕ → α

/-- Początek o i ogon w liczymy w slotach węzła, okres d w jednostkach τ. -/
structure Timing where
  o : ℕ
  w : ℕ
  d : ℕ
  pos : 0 < d

namespace Timing
variable (a : Timing)

/-- Indeks próbki stanu czytanej przez rekord n. -/
def slot (n : ℕ) := (n + 1 + a.w) * a.d - 1

theorem slot_succ (n : ℕ) : a.slot n + 1 = (n + 1 + a.w) * a.d := by
  have := Nat.mul_pos (by omega : 0 < n + 1 + a.w) a.pos
  unfold slot
  omega

/-- Strumień pomocniczy stanu sprzed slotu, zasilony deklaracją. -/
def pre : Timing := ⟨0, 0, 1, by decide⟩

theorem ready (n : ℕ) : pre.o ≤ a.slot n ∧ pre.slot (a.slot n) = a.slot n := by
  simp [pre, slot]

/-- Ile emisji nastąpiło ściśle przed chwilą (k + 1)τ. Odejmowanie w ℕ. -/
def count (k : ℕ) := k / a.d - (a.o + a.w)

theorem before_iff (n k : ℕ) (hn : a.o ≤ n) :
    a.slot n < k ↔ n - a.o < a.count k := by
  rw [← Nat.succ_le_iff, Nat.succ_eq_add_one, slot_succ,
      ← Nat.le_div_iff_mul_le a.pos]
  unfold count
  omega

/-- Indeks pierwszego rekordu a, który może widzieć zapis z pierwszej emisji writer.
    Warunek WHEN rozstrzyga, czy do zapisu rzeczywiście dojdzie. -/
def firstMay (writer : Timing) :=
  max a.o ((writer.o + 1 + writer.w) * writer.d / a.d - a.w)

-- ANCHOR: firstMay_iff
theorem firstMay_iff (writer : Timing) (n : ℕ) :
    a.firstMay writer ≤ n ↔ a.o ≤ n ∧ writer.slot writer.o < a.slot n := by
  have eq : (writer.o + 1 + writer.w) * writer.d / a.d < n + 1 + a.w ↔
      (writer.o + 1 + writer.w) * writer.d < (n + 1 + a.w) * a.d := Nat.div_lt_iff_lt_mul a.pos
  have := a.slot_succ n
  have := writer.slot_succ writer.o
  unfold firstMay
  omega
-- ANCHOR_END: firstMay_iff

theorem firstMay_count (writer : Timing) (n : ℕ) :
    a.firstMay writer ≤ n ↔ a.o ≤ n ∧ 0 < writer.count (a.slot n) := by
  rw [firstMay_iff, writer.before_iff _ _ le_rfl, Nat.sub_self]

/-- Brak emisji to none. Rekord zawierający NULL ma indeks jak każdy inny. -/
def due (k : ℕ) : Option ℕ :=
  if a.count k < a.count (k + 1) then some (a.o + a.count k) else none

theorem due_iff (k n : ℕ) :
    a.due k = some n ↔ a.o ≤ n ∧ a.slot n = k := by
  have mono : StrictMono a.slot := by
    intro i j hij
    have := Nat.mul_lt_mul_of_pos_right (show i + 1 + a.w < j + 1 + a.w by omega) a.pos
    have hi := a.slot_succ i
    have hj := a.slot_succ j
    omega
  have hn := a.before_iff (a.o + a.count k) k (by omega)
  have hn' := a.before_iff (a.o + a.count k) (k + 1) (by omega)
  have h : a.count k < a.count (k + 1) ↔ a.slot (a.o + a.count k) = k := by omega
  unfold due
  split
  · rename_i hlt
    have he := h.mp hlt
    simp only [Option.some.injEq]
    exact ⟨fun e => e ▸ ⟨by omega, he⟩, fun p => mono.injective (he.trans p.2.symm)⟩
  · rename_i hle
    simp only [reduceCtorEq, false_iff]
    rintro ⟨ho, he⟩
    have := a.before_iff n k ho
    have := a.before_iff n (k + 1) ho
    omega

end Timing

/-- Plan otwarty. Historię stanu podajemy z zewnątrz. E widzi wyłącznie
    próbkę z chwili emisji, a źródła są niezależne od tej historii. -/
structure Model (α β : Type) (τ : ℚ) where
  P : ℕ → PlanNode
  Ws : ℕ → ℕ
  W : ℕ → ℕ
  d : ℕ → ℕ
  positive : ∀ v, 0 < d v
  base : 0 < τ
  grid : ∀ v, (P v).interval = d v * τ
  top : Topological P
  sub : ReadsInDeps P
  origins : OriginRules P
  tails : TailRules P Ws W
  src : Rows α
  E : ℕ → ℕ → Store β → (ℕ × ℤ → α) → α
  X : History β → Rows α
  locality : ∀ v n s f g, (∀ ij ∈ (P v).reads n, f ij = g ij) → E v n s f = E v n s g
  semantics : ∀ H, ValueSemantics P
    (fun v n => E v n (H ((n + 1 + W v) * d v - 1))) src (X H)

variable {α β : Type} {τ : ℚ}

namespace Model
variable (M : Model α β τ)
def tm (v : ℕ) : Timing := ⟨(M.P v).origin, M.W v, M.d v, M.positive v⟩
def eval (H : History β) (v n : ℕ) := M.E v n (H ((M.tm v).slot n))

theorem time_eq (v n : ℕ) :
    emitTime M.P M.W v n = (((M.tm v).slot n + 1 : ℕ) : ℚ) * τ := by
  rw [Timing.slot_succ, emitTime, M.grid, Nat.cast_mul, mul_assoc]
  rfl

/- Dla każdego rozważanego ogona w (także przed minimalizacją)
   odczyt VAR podąża za emisją. Jego indeks zmienia się razem z w. -/
def withStateOK (v w : ℕ) : Prop :=
  localOK M.P M.W v w ∧ ∀ n, (M.P v).origin ≤ n →
    let k := ({ M.tm v with w := w } : Timing).slot n
    Timing.pre.o ≤ k ∧ Timing.pre.slot k ≤ k

theorem withStateOK_iff (v w : ℕ) :
    M.withStateOK v w ↔ localOK M.P M.W v w := by
  refine ⟨And.left, fun h => ⟨h, ?_⟩⟩
  intro n _
  have ok := Timing.ready { M.tm v with w := w } n
  exact ⟨ok.1, ok.2.le⟩

theorem least_with_state (v : ℕ) (hv : (M.P v).source = false) :
    M.withStateOK v (M.W v) ∧ ∀ w, M.withStateOK v w → M.W v ≤ w := by
  simp only [withStateOK_iff]
  exact (M.tails v).2 hv

theorem causal (H G : History β) (k : ℕ) (h : ∀ j ≤ k, H j = G j) :
    ∀ v n, (M.P v).origin ≤ n → (M.tm v).slot n ≤ k → M.X H v n = M.X G v n := by
  intro v
  induction v using Nat.strong_induction_on with
  | _ v ih =>
    intro n hn hk
    cases hs : (M.P v).source
    · have hH : ValueSemantics M.P (M.eval H) M.src (M.X H) := M.semantics H
      have hG : ValueSemantics M.P (M.eval G) M.src (M.X G) := M.semantics G
      rw [(hH v n hn).2 hs, (hG v n hn).2 hs, eval, eval, h _ hk]
      apply M.locality
      intro ij hij
      obtain ⟨ho, ht⟩ := plan_rules_feasible M.P M.Ws M.W M.sub M.origins M.tails v hs n hn ij hij
      rw [M.time_eq, M.time_eq, mul_le_mul_iff_left₀ M.base, Nat.cast_le] at ht
      exact ih ij.1 (M.top v n ij (M.sub v n ij hij)) _ (by omega) (by omega)
    · rw [((M.semantics H) v n hn).1 hs, ((M.semantics G) v n hn).1 hs]

end Model

/-- Reguła SET na strumieniu onNode. Wynik none oznacza brak zapisu.
    Dla β = Option Value propozycja some none oznacza zapis NULL. -/
structure Rule (α β : Type) where
  onNode : ℕ
  target : ℕ
  propose : α → Store β → Option β

/-- Reguły w kolejności tekstowej planu. -/
abbrev Rules (α β : Type) := List (Rule α β)

/-- Kolejne propozycje nadpisują bufor, ale wszystkie czytają to samo old. -/
def applyRule (rows : ℕ → Option α) (old acc : Store β) (r : Rule α β) : Store β :=
  match (rows r.onNode).bind (fun x => r.propose x old) with
  | none => acc
  | some b => Function.update acc r.target b

def commit (rs : Rules α β) (rows : ℕ → Option α) (old : Store β) : Store β :=
  rs.foldl (applyRule rows old) old

theorem commit_congr (rs : Rules α β) (a b : ℕ → Option α) (old : Store β)
    (h : ∀ r ∈ rs, a r.onNode = b r.onNode) : commit rs a old = commit rs b old := by
  suffices ∀ init, rs.foldl (applyRule a old) init = rs.foldl (applyRule b old) init from this old
  induction rs with
  | nil => exact fun _ => rfl
  | cons r rs ih =>
    intro init
    have eq : applyRule a old init r = applyRule b old init r := by
      unfold applyRule
      rw [h r List.mem_cons_self]
    rw [List.foldl_cons, List.foldl_cons, eq]
    exact ih (fun q hq => h q (List.mem_cons_of_mem _ hq)) _

theorem commit_hold (rs : Rules α β) (a : ℕ → Option α) (old : Store β) (x : ℕ)
    (h : ∀ r ∈ rs, r.target = x → a r.onNode = none) : commit rs a old x = old x := by
  suffices ∀ init, rs.foldl (applyRule a old) init x = init x from this old
  induction rs with
  | nil => exact fun _ => rfl
  | cons r rs ih =>
    intro init
    rw [List.foldl_cons, ih (fun q hq => h q (List.mem_cons_of_mem _ hq))]
    unfold applyRule
    by_cases ht : r.target = x
    · simp [h r List.mem_cons_self ht]
    · cases (a r.onNode).bind (fun y => r.propose y old) <;> simp [Ne.symm ht]

namespace Model
variable (M : Model α β τ) (rs : Rules α β) (init : Store β)

def rows (H : History β) (k v : ℕ) : Option α :=
  ((M.tm v).due k).map (M.X H v)

def next (H : History β) (k : ℕ) := commit rs (M.rows H k) (H k)

/-- Sprzężenie zwrotne czyta stan sprzed tego kroku. -/
def Closed (H : History β) : Prop :=
  H 0 = init ∧ ∀ k, H (k + 1) = M.next rs H k

theorem next_causal (H G : History β) (k : ℕ) (h : ∀ j ≤ k, H j = G j) :
    M.next rs H k = M.next rs G k := by
  unfold next
  rw [h k le_rfl]
  apply commit_congr
  intro r _
  unfold rows
  cases hd : (M.tm r.onNode).due k with
  | none => rfl
  | some n =>
    obtain ⟨ho, ht⟩ := ((M.tm r.onNode).due_iff k n).mp hd
    simp only [Option.map_some, M.causal H G k h _ _ ho ht.le]

/-- Przy przedłużaniu prefiksu wartości poza nim są nieistotne. -/
def approx : ℕ → History β
  | 0 => fun _ => init
  | k + 1 => Function.update (approx k) (k + 1) (M.next rs (approx k) k)

theorem stable {j k : ℕ} (hj : j ≤ k) :
    M.approx rs init k j = M.approx rs init j j := by
  induction k, hj using Nat.le_induction with
  | base => rfl
  | succ k h ih =>
    rw [approx, Function.update_of_ne (by omega : j ≠ k + 1), ih]

-- ANCHOR: unique_run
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
-- ANCHOR_END: unique_run

/-- Ta sama liczba możliwych zapisów każdej reguły oznacza ten sam stan zmiennej.
    Bez założeń o wartościach WHEN, także przy konflikcie i zapisie NULL. -/
def sameCut (x i j : ℕ) : Prop :=
  ∀ r ∈ rs, r.target = x → (M.tm r.onNode).count i = (M.tm r.onNode).count j

theorem snapshot {H : History β} (hc : M.Closed rs init H) (x i j : ℕ)
    (h : M.sameCut rs x i j) : H i x = H j x := by
  suffices ∀ a b, a ≤ b → M.sameCut rs x a b → H a x = H b x by
    rcases le_total i j with hij | hij
    · exact this i j hij h
    · exact (this j i hij (fun r hr ht => (h r hr ht).symm)).symm
  intro a b hab
  induction b, hab using Nat.le_induction with
  | base => exact fun _ => rfl
  | succ b hab ih =>
    intro he
    have mid : M.sameCut rs x a b := by
      intro r hr ht
      have hh := he r hr ht
      unfold Timing.count at hh ⊢
      have := Nat.div_le_div_right (c := (M.tm r.onNode).d) hab
      have := Nat.div_le_div_right (c := (M.tm r.onNode).d) (show b ≤ b + 1 by omega)
      omega
    rw [ih mid, hc.2 b, next]
    symm
    apply commit_hold
    intro r hr ht
    have eq := (mid r hr ht).symm.trans (he r hr ht)
    simp [rows, Timing.due, eq]

end Model

namespace Model
variable (M N : Model α β τ) (rs : Rules α β) (init : Store β)

/-- H jest stała tam, gdzie nie ma możliwego zapisu. Nie trzeba znać WHEN. -/
def Compatible (H : History β) : Prop :=
  ∀ x i j, M.sameCut rs x i j → H i x = H j x

/-- Przed origin oba plany używają H 0, żeby porównać funkcje także na nieobserwowalnych indeksach. -/
def masked (H : History β) (v n : ℕ) :=
  M.E v n (H (if (M.P v).origin ≤ n then (M.tm v).slot n else 0))

theorem masked_sem (H : History β) : ValueSemantics M.P (M.masked H) M.src (M.X H) := by
  intro v n hn
  simp only [masked, ite_eq_left hn]
  exact M.semantics H v n hn

/-- support v n x zawiera każdą zmienną, od której może zależeć SELECT v[n]. -/
def Supports (support : ℕ → ℕ → ℕ → Prop) : Prop :=
  ∀ v n, (M.P v).origin ≤ n → ∀ a b : Store β,
    (∀ x, support v n x → a x = b x) → M.E v n a = M.E v n b

def Aligned (S : ℕ → Prop) (support : ℕ → ℕ → ℕ → Prop) : Prop :=
  ∀ v, S v → ∀ n, (M.P v).origin ≤ n → ∀ x, support v n x →
    M.sameCut rs x ((M.tm v).slot n) ((N.tm v).slot n)

/-- Otwarcie pętli pozwala użyć bez zmian dowodu plan_substitution. -/
theorem open_substitution (S F : ℕ → Prop) (support : ℕ → ℕ → ℕ → Prop)
    (hs : M.Supports support) (ha : M.Aligned N rs S support)
    (hsame : ∀ v, S v → N.P v = M.P v ∧ N.E v = M.E v)
    (hsrc : ∀ v, S v → (M.P v).source = true → N.Ws v ≤ M.Ws v ∧
      ∀ n, (M.P v).origin ≤ n → M.src v n = N.src v n)
    (hclos : ∀ v, S v → ∀ n ij, ij ∈ (M.P v).reads n → S ij.1 ∨ F ij.1)
    (H : History β) (hc : M.Compatible rs H)
    (hF : ∀ u, F u → Matches M.P N.P (M.X H) (N.X H) M.W N.W u) :
    ∀ v, S v → Matches M.P N.P (M.X H) (N.X H) M.W N.W v := by
  refine plan_substitution M.P N.P (M.masked H) (N.masked H) M.src N.src
    (M.X H) (N.X H) M.Ws N.Ws M.W N.W S F M.top M.sub ?_ M.origins M.tails N.tails
    (M.masked_sem H) (N.masked_sem H) ?_ ?_ hsrc hF hclos
  · intro i
    rw [M.grid]
    exact mul_nonneg (by positivity) M.base.le
  · intro v n f g h
    exact M.locality v n _ f g h
  · intro v hv
    obtain ⟨hp, he⟩ := hsame v hv
    refine ⟨hp, ?_⟩
    funext n
    unfold masked
    rw [hp, he]
    by_cases hn : (M.P v).origin ≤ n
    · simp only [ite_eq_left hn]
      symm
      exact hs v n hn _ _ (fun x hx => hc x _ _ (ha v hv n hn x hx))
    · simp only [ite_eq_right hn]

/-- Brzeg może także obejmować węzły z regułami. Dla każdej reguły SET
    zachowujemy czasy emisji ON i zgodność rekordów. -/
theorem close_substitution (U : ℕ → Prop)
    (hr : ∀ r ∈ rs, U r.onNode ∧ N.tm r.onNode = M.tm r.onNode)
    (hopen : ∀ H, M.Compatible rs H → ∀ v, U v →
      Matches M.P N.P (M.X H) (N.X H) M.W N.W v)
    (H G : History β) (hc : M.Closed rs init H) (hg : N.Closed rs init G) :
    H = G ∧ ∀ v, U v → Matches M.P N.P (M.X H) (N.X G) M.W N.W v := by
  have eq := hopen H (M.snapshot rs init hc)
  have hc' : N.Closed rs init H := by
    refine ⟨hc.1, ?_⟩
    intro k
    rw [hc.2 k, next, next]
    apply commit_congr
    intro r h
    obtain ⟨hu, ht⟩ := hr r h
    unfold rows
    rw [ht]
    cases hd : (M.tm r.onNode).due k with
    | none => rfl
    | some n =>
      have ho := (((M.tm r.onNode).due_iff k n).mp hd).1
      simp only [Option.map_some, (eq r.onNode hu).2.2.1 n ho]
  have he := (N.unique_run rs init).unique hc' hg
  exact ⟨he, he ▸ eq⟩

/-- Dla czystego rdzenia R1 używamy r1_frontier z PlanValues w każdym
    ustalonym środowisku. Przepisany SELECT z VAR trzeba rozłożyć na rdzeń
    i projekcję, z jawnym sprawdzeniem Aligned dla projekcji. -/
theorem r1_open_frontier (H : History β) (nA nB sA sB r c a b i k : ℕ) (tick : ℚ)
    (h : R1Shape M.P N.P (M.eval H) (N.eval H) nA nB sA sB r c a b i k tick)
    (hA : Matches M.P N.P (M.X H) (N.X H) M.W N.W nA)
    (hB : Matches M.P N.P (M.X H) (N.X H) M.W N.W nB) :
    Matches M.P N.P (M.X H) (N.X H) M.W N.W r :=
  r1_frontier M.P N.P (M.eval H) (N.eval H) M.src N.src (M.X H) (N.X H)
    M.Ws N.Ws M.W N.W nA nB sA sB r c a b i k tick h (M.semantics H) (N.semantics H)
    M.tails N.tails hA hB

/-- Na granicy F wymagamy zgodności dla każdej historii zgodnej z chwilami możliwych zapisów.
    Wszystkie strumienie ON reguł SET zachowują harmonogram. Jeśli odczyty VAR w niezmienionych
    węzłach S spełniają Aligned, oba przebiegi mają tę samą historię stanu, a na S i F
    zachowują wartości od początku i nie wydłużają ogonów. -/
-- ANCHOR: stateful_substitution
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
-- ANCHOR_END: stateful_substitution

end Model

namespace Timing

/-- Gdyby większy ogon zachowywał liczbę wcześniejszych emisji writer dla każdego rekordu,
    ciąg tych liczb byłby od pewnego miejsca okresowy, choć rośnie bez ograniczenia. -/
theorem tail_le_of_counts (a b writer : Timing) (hd : a.d = b.d)
    (start : ℕ) (h : ∀ n ≥ start, writer.count (a.slot n) = writer.count (b.slot n)) :
    a.w ≤ b.w := by
  by_contra! hlt
  let gap := a.w - b.w
  have gp : 0 < gap := by omega
  have period (n : ℕ) (hn : start ≤ n) :
      writer.count (b.slot (n + gap)) = writer.count (b.slot n) := by
    have e : b.slot (n + gap) = a.slot n := by
      unfold slot
      rw [hd, show n + gap + 1 + b.w = n + 1 + a.w by omega]
    exact e ▸ h n hn
  have iter (m : ℕ) :
      writer.count (b.slot (start + m * gap)) = writer.count (b.slot start) := by
    induction m with
    | zero => simp
    | succ m ih =>
      rw [Nat.succ_mul, ← Nat.add_assoc, period _ (by omega), ih]
  let c := writer.count (b.slot start)
  let m := writer.slot (writer.o + c) + 1
  let n := start + m * gap
  have h1 : m ≤ m * gap := Nat.le_mul_of_pos_right _ gp
  have h2 : n + 1 + b.w ≤ (n + 1 + b.w) * b.d := Nat.le_mul_of_pos_right _ b.pos
  have h3 := b.slot_succ n
  have hx : writer.slot (writer.o + c) < b.slot n := by omega
  have hc := (writer.before_iff (writer.o + c) (b.slot n) (by omega)).mp hx
  have eq : writer.count (b.slot n) = c := iter m
  omega

theorem counts_iff_tail (a b writer : Timing) (hd : a.d = b.d) (start : ℕ) :
    (∀ n ≥ start, writer.count (a.slot n) = writer.count (b.slot n)) ↔ a.w = b.w := by
  constructor
  · intro h
    exact le_antisymm (tail_le_of_counts a b writer hd start h)
      (tail_le_of_counts b a writer hd.symm start (fun n hn => (h n hn).symm))
  · intro hw n _
    simp only [slot, hd, hw]

/-- #626. Jednostka τ = 1/30 s. Reguła SET na zegarze 1/15 s zwiększa licznik co takt. -/
example :
    let a : Timing := ⟨3, 2, 2, by decide⟩
    let b : Timing := ⟨3, 0, 2, by decide⟩
    let tick : Timing := ⟨0, 0, 2, by decide⟩
    tick.count (a.slot 3) = 5 ∧ tick.count (b.slot 3) = 3 := by decide

end Timing

namespace Model
variable (M N : Model α β τ) (rs : Rules α β)

/-- Dla ustalonej listy odczytów SELECT zachowujemy ogon czytelnika każdej zmiennej z SET. -/
def FixedReads (S : ℕ → Prop) (uses : ℕ → ℕ → Prop) : Prop :=
  ∀ v, S v → ∀ x, uses v x → ∀ r ∈ rs, r.target = x → M.W v = N.W v

/-- Skończony test dla skończonego zbioru S i listy użyć.
    Warunek jest równoważny Aligned. Dla konkretnych warunków WHEN może być zbyt silny. -/
-- ANCHOR: aligned_iff_fixed_reads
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
-- ANCHOR_END: aligned_iff_fixed_reads

/-- Wspólna siatka τ: równe interwały oznaczają równe okresy. -/
theorem d_eq_of_interval (v : ℕ) (h : (N.P v).interval = (M.P v).interval) :
    N.d v = M.d v := by
  have e : (N.d v : ℚ) * τ = M.d v * τ := by rw [← N.grid, ← M.grid, h]
  exact_mod_cast mul_right_cancel₀ M.base.ne' e

theorem tm_eq (v : ℕ) (hd : N.d v = M.d v) (ho : (N.P v).origin = (M.P v).origin)
    (hw : N.W v = M.W v) : N.tm v = M.tm v := by
  unfold tm
  congr

/-- R1 w planie z VAR i DO SET. Rdzeń przeplotu i przesunięć jest czysty (R1Shape)
    dla każdej historii zgodnej z okazjami do zapisu, a wejścia nA i nB pasują w każdej
    takiej historii. Projekcja, która czyta VAR za przeplotem, należy do S. Jej odczyty
    obejmuje FixedReads, czyli zachowany ogon czytelnika każdej zapisywanej zmiennej.
    Każdy strumień ON leży w S albo na granicy {r, nA, nB} i zachowuje okres,
    początek i ogon. Wtedy oba przebiegi mają tę samą historię stanu, a węzły z S
    i z granicy zachowują interwał, początek i rekordy od początku i nie wydłużają ogona. -/
-- ANCHOR: r1_stateful_admissible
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
-- ANCHOR_END: r1_stateful_admissible

end Model

/- Cztery małe kontrole semantyki bufora. -/
section Checks
private def inc : Rule ℕ ℕ := ⟨0, 0, fun _ s => some (s 0 + 1)⟩
private def clear : Rule ℕ ℕ := ⟨1, 0, fun _ _ => some 0⟩
private def writeNull : Rule ℕ (Option ℕ) := ⟨1, 0, fun _ _ => some none⟩
example : commit [inc, inc] (fun _ => some 1) (fun _ => 2) 0 = 3 := by decide
example : commit [inc, clear] (fun _ => some 1) (fun _ => 2) 0 = 0 := by decide
example : commit [clear, inc] (fun _ => some 1) (fun _ => 2) 0 = 3 := by decide
example : commit [writeNull] (fun _ => some 1) (fun _ => some 2) 0 = none := by decide
end Checks

end Profs.VarTail
