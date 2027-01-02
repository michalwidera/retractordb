#!/usr/bin/env bash
# Wartosci `-` (zmiana interwalu) nad strumieniem, ktorego historia lezy w pamieci (#752).
#
# Do 0.1.18 kompilator liczyl dla takiego strumienia historie jednego rekordu, a `m-1/10` nad `m` co 1/20 czyta
# rekord sprzed dwoch. W pamieci konczylo to serwer kodem 5, a na dysku z krotkim RETENTION plan przechodzil
# kontrole i serwer konczyl sie tak samo. Strumien na dysku bez RETENTION trzyma wszystko, wiec jest wzorcem.
set -eu

seq 1 400 > s.txt
source_line="DECLARE v INTEGER STREAM src, 1/20 TEXTFILE 's.txt'"

# plan <nazwa> <zapytania> - uruchamia plan w osobnym katalogu; stderr zostaje w <nazwa>/err.txt.
plan() {
  rm -rf "$1"
  mkdir "$1"
  cp s.txt "$1/"
  printf '%s\n' "$2" > "$1/plan.rql"
  (cd "$1" && xretractor plan.rql -m 80 -r -k -f > out.txt 2> err.txt)
}
values() { od -An -v -td4 "$1/q" | tr -s ' \n' ' ' | sed 's/^ //; s/ $//'; }

failed=0
# same <nazwa> <poczatek ciagu> <plan wzorcowy> <plan w pamieci>
same() {
  local kind
  for kind in disk memory; do
    if ! plan "$1_$kind" "$([ "$kind" = disk ] && echo "$3" || echo "$4")"; then
      echo "$1: plan $kind przerwany:"
      cat "$1_$kind/err.txt"
      failed=1
      return 0
    fi
  done
  local disk memory
  disk=$(values "$1_disk")
  memory=$(values "$1_memory")
  case "$disk " in
    "$2 "*) ;;
    *) echo "$1: na dysku oczekiwano '$2 ...', jest '$disk'"; failed=1 ;;
  esac
  [ "$disk" = "$memory" ] && return 0
  echo "$1: w pamieci '$memory', na dysku '$disk'"
  failed=1
}

# --- 1. Strumien uzytkownika VOLATILE: iloraz interwalow calkowity, duzy i ulamkowy. ---
check_volatile() {
  same "$1" "$2" "$source_line
SELECT * STREAM m FROM $3
SELECT * STREAM q FROM m-$4" "$source_line
SELECT * STREAM m FROM $3 VOLATILE
SELECT * STREAM q FROM m-$4"
}
check_volatile equal "1 2 3 4 5" src 1/20
check_volatile double "1 3 5 7 9" src 1/10
check_volatile ten "1 11 21 31" src 1/2
check_volatile fraction "1 4 7 10 13" src 1/7
# `src#src` co 1/40 to 1 1 2 2 3 3 ...; strumien ma niezerowy ogon.
check_volatile tail "1 3 5 7 9" "src#src" 1/10

# --- 2. Strumien posredni utworzony przez kompilator; `src>1` zaczyna sie od indeksu 1. ---
same substrate "2 4 6 8 10" "$source_line
SELECT * STREAM q FROM (src>1)-1/10" "SUBSTRAT 'memory'
$source_line
SELECT * STREAM q FROM (src>1)-1/10"

# --- 3. Za krotkie RETENTION na dysku: odmowa przed startem, a nie koniec dzialajacego serwera. ---
if plan retention "$source_line
SELECT * STREAM m FROM src RETENTION 2 2
SELECT * STREAM q FROM m-1/2"; then
  echo "retention: plan przyjety, a mial byc odrzucony"
  failed=1
elif ! grep -qF "Stream 'm' keeps only 3 record(s) on disk under RETENTION 2 2, but the plan reads 10 record(s) back" \
  retention/err.txt; then
  echo "retention: inna odmowa, niz oczekiwano:"
  cat retention/err.txt
  failed=1
fi

[ "$failed" -eq 0 ] && echo OK
exit "$failed"
