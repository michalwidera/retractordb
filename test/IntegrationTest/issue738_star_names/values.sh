#!/usr/bin/env bash
# Wartosci odczytane przez nazwe pola z `SELECT *` (#738).
#
# Porownanie listingow `-c` tej wady nie widzi: plan kompiluje sie i konczy kodem 0, a inna jest tylko
# kolumna, ktora czyta `src_1`. Do 0.1.18 numer w nazwie bral sie z licznika wspolnego dla planu, wiec
# niezwiazane zapytanie przesuwalo nazwy w `z`: w 0.1.17 decydowala o tym kolejnosc w pliku, w 0.1.18
# nazwa strumienia.
set -eu

# plan <nazwa> <zapytania> - uruchamia plan w osobnym katalogu; stderr zostaje w <nazwa>/err.txt.
plan() {
  rm -rf "$1"
  mkdir "$1"
  cp d.txt s.txt "$1/"
  {
    echo "DECLARE v INTEGER, w INTEGER STREAM src, 1 TEXTFILE 'd.txt'"
    echo "DECLARE u INTEGER STREAM aux, 1 TEXTFILE 's.txt'"
    echo "$2"
  } > "$1/plan.rql"
  (cd "$1" && xretractor plan.rql -m 4 -r -k -f > out.txt 2> err.txt)
}

# Liczby INTEGER z pliku strumienia, w jednym wierszu.
integers() { od -An -v -td4 "$1" | tr -s ' \n' ' ' | sed 's/^ //; s/ $//'; }

failed=0
# expect <opis> <oczekiwane> <otrzymane>
expect() {
  [ "$2" = "$3" ] && return 0
  echo "$1: oczekiwano '$2', jest '$3'"
  failed=1
}

warning_count() { grep -c "warning: .*release 0.1.18" "$1/err.txt" || true; }

z='SELECT * STREAM z FROM src'
y='SELECT src_1 STREAM y FROM z'
a='SELECT * STREAM a FROM aux'
zz='SELECT * STREAM zz FROM aux'

# --- 1. Tabela ze zgloszenia: `src_1` to druga kolumna w kazdym ukladzie planu. ---
plan z_a "$z
$a
$y"
plan a_z "$a
$z
$y"
plan zz_z "$zz
$z
$y"
plan z_zz "$z
$zz
$y"
plan alone "$z
$y"
for name in z_a a_z zz_z z_zz alone; do
  expect "$name" "20 40 60" "$(integers $name/y)"
  expect "$name, pola z.desc" "src_0 src_1" "$(grep -o 'src_[0-9]*' $name/z.desc | tr '\n' ' ' | sed 's/ $//')"
done

# Zapis przez indeks daje to samo z niezalezna projekcja `a` i bez niej.
plan index_a "$z
$a
SELECT z[1] STREAM y FROM z"
plan index_alone "$z
SELECT z[1] STREAM y FROM z"
for name in index_a index_alone; do
  expect "$name" "20 40 60" "$(integers $name/y)"
done

# --- 2. Warunek reguly liczy na tej samej kolumnie, co lista SELECT. ---
# Druga kolumna przekracza 35 w dwoch rekordach, pierwsza - tylko w ostatnim. Zrzut trzyma sam rekord,
# ktory uruchomil regule, a RETENTION zostawia osobny plik na kazde uruchomienie.
plan rule "$z
$a
RULE big ON z WHEN z.src_1 > 35 DO DUMP 0 TO 1 RETENTION 10"
expect "pierwszy zrzut reguly" "30 40" "$(integers rule/z_big_dump_0.tmp)"
expect "drugi zrzut reguly" "50 60" "$(integers rule/z_big_dump_1.tmp)"

# --- 3. Nazwa obecna w obu zrodlach sumy jest odmowa, a nie wyborem pierwszego zrodla. ---
refuse() { # refuse <nazwa> <zapytania> <oczekiwany tekst>
  if plan "$1" "$2"; then
    echo "$1: plan przyjety, a mial byc odrzucony"
    failed=1
  elif ! grep -qF "$3" "$1/err.txt"; then
    echo "$1: brak tekstu '$3':"
    cat "$1/err.txt"
    failed=1
  fi
}
refuse ambiguous "$z
SELECT * STREAM b FROM src
SELECT src_0 STREAM y FROM b+z" "field 'src_0' exists in both 'b' and 'z'; use 'b[0]' or 'z[0]'"

# --- 4. Ostrzezenie: tylko tam, gdzie nazwa wskazuje inne pole niz w 0.1.18. ---
expect "ostrzezenia z_a" 1 "$(warning_count z_a)"
expect "ostrzezenia a_z" 1 "$(warning_count a_z)"
expect "ostrzezenia rule" 1 "$(warning_count rule)"
for name in zz_z z_zz alone index_a index_alone; do
  expect "ostrzezenia $name" 0 "$(warning_count $name)"
done
grep -qF "stream 'y': 'src_1' reads z[1]; release 0.1.18 read z[0]" z_a/err.txt || {
  echo "ostrzezenie nie podaje obu pol:"
  cat z_a/err.txt
  failed=1
}

[ "$failed" -eq 0 ] && echo OK
exit "$failed"
