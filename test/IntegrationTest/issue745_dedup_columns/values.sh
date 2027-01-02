#!/usr/bin/env bash
# Wartosci `y`, obok ktorego stoi strumien uzytkownika `m` o takim samym FROM jak podwyrazenie w `y` (#745).
#
# Do 0.1.18 `m` zajmowalo w planie miejsce tego podwyrazenia takze wtedy, gdy mialo inne kolumny albo gdy `y`
# siegalo przez podwyrazenie do `src`. Plan konczyl sie kodem 0, wiec porownanie listingow `-c` tego nie widzi.
set -eu

# plan <nazwa> <rekordy> <zapytania> - uruchamia plan w osobnym katalogu; stderr zostaje w <nazwa>/err.txt.
plan() {
  rm -rf "$1"
  mkdir "$1"
  cp d.txt s.txt "$1/"
  {
    echo "DECLARE v INTEGER, w INTEGER STREAM src, 1 TEXTFILE 'd.txt'"
    echo "DECLARE u INTEGER STREAM aux, 1 TEXTFILE 's.txt'"
    echo "$3"
  } > "$1/plan.rql"
  (cd "$1" && xretractor plan.rql -m "$2" -r -k -f > out.txt 2> err.txt)
}

failed=0
# expect <nazwa> <rekordy> <oczekiwane wartosci y> <zapytania>
expect() {
  if ! plan "$1" "$2" "$4"; then
    echo "$1: plan odrzucony albo przerwany:"
    cat "$1/err.txt"
    failed=1
    return 0
  fi
  local values
  values=$(od -An -v -td4 "$1/y" | tr -s ' \n' ' ' | sed 's/^ //; s/ $//')
  [ "$3" = "$values" ] && return 0
  echo "$1: oczekiwano '$3', jest '$values'"
  failed=1
}

# --- 1. Lista SELECT w `m` nie zmienia `y`: przyklad ze zgloszenia, wyrazenia i kopie 1:1. ---
# Osobne plany dla kazdego odczytu, bo odwolanie po nazwie samo potrafi wstrzymac zastapienie substratu.
star='SELECT * STREAM y FROM (src>1)+aux'
field='SELECT v STREAM y FROM (src>1)+aux'
stream='SELECT src[1] STREAM y FROM (src>1)+aux'
expect alone 4 "10 20 5 30 40 6" "$star"
number=0
for list in "src[1], src[0]" "src[0], src[0]" "m[1], m[0]" "src[0]+1, src[1]*2" "src[0]*1.5, src[1]" \
  "*" "src[0], src[1]" "v, w"; do
  number=$((number + 1))
  m="SELECT $list STREAM m FROM src>1"
  expect "star_$number" 4 "10 20 5 30 40 6" "$m
$star"
  expect "field_$number" 4 "10 30" "$m
$field"
  expect "stream_$number" 4 "20 40" "$m
$stream"
done

# --- 2. Nazwa powtorzona w FROM: odczyt wskazuje to samo wystapienie co bez `m` albo bez zastapienia. ---
copy='SELECT * STREAM m FROM src>1'
expect first_shift 5 "30 50" "$copy
SELECT src[0] STREAM y FROM (src>1)+(src>2)"
expect delayed_copy 6 "10 30" "$copy
SELECT m[0] STREAM y FROM (src>1)+(m>2)"

# --- 3. RETENTION strumienia `m` nie ogranicza historii, ktorej `y` potrzebuje z `src>1`. ---
expect retention 10 "10 20 30 40" "SELECT * STREAM m FROM src>1 RETENTION 2 2
SELECT * STREAM y FROM (src>1)>6"

# --- 4. `m` nie staje sie dostepne w zapytaniu, ktore nie ma go w FROM. ---
if plan outside 4 "$copy
SELECT m[1] STREAM y FROM (src>1)+aux"; then
  echo "outside: plan przyjety, a mial byc odrzucony"
  failed=1
elif ! grep -qF "refers to 'm', which is not in its FROM clause" outside/err.txt; then
  echo "outside: inna odmowa, niz oczekiwano:"
  cat outside/err.txt
  failed=1
fi

[ "$failed" -eq 0 ] && echo OK
exit "$failed"
