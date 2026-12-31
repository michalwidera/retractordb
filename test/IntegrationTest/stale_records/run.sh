#!/bin/bash
# Rekordy zastane na dysku nie moga zmienic wyniku nowej sesji (#707, etap 1).
#
# Magazyn przy otwarciu przejmuje liczbe rekordow z pliku, a model dodaje do niej baze indeksu liczona
# dla strumienia pustego. Do 0.1.16 indeks nowego rekordu wychodzil wiec za duzy o liczbe zastanych
# rekordow, silnik szukal w zrodle rekordow, ktorych jeszcze nie ma, i strumien dostawal same NULL.
#
# Scenariusze (argument):
#   rotation_killed  sesja ROTATION zabita SIGKILL zostawia pliki robocze; nastepna je archiwizuje
#   rotation_added   plan dzialal bez ROTATION, potem dostal te dyrektywe; numer .old<N-1> wolny i zajety
#   adhoc_restart    to samo zapytanie ad hoc po restarcie, w tym odmowa, ktora nie rusza plikow
#   adhoc_reset      to samo zapytanie ad hoc po `xqry --reset`, bez restartu
#   adhoc_rotation   jak adhoc_restart, ale pod ROTATION: stare pliki ida do archiwum
#   adhoc_type       jak adhoc_restart, ale stare pliki maja inny typ pola: znikaja tak samo jak przy starcie
#   adhoc_retention  jak adhoc_rotation, ale z inna RETENTION niz w zachowanym .desc: odmowa jak przy starcie
#   archive_source   zrodlo pod nazwa archiwum, ktore sesja dopiero zapisze: odmowa; starsze archiwum wolno czytac (#740)
#   archive_taken    numer sesji nosza juz inne pliki: po skasowaniu licznika i w trakcie sesji; nic nie ginie (#740)
#
# Kazda sesja czyta inny zakres wartosci, wiec check.py rozpoznaje sesje po samych danych.
set -e
. "$(dirname "$0")/../serverlib.sh"

ADHOC='SELECT src[0] STREAM ah FROM src>2'

rm -rf temp saved && mkdir temp saved

# mv, nie zapis w miejscu: plan, ktory czyta stary plik, ma dalej widziec stary i-wezel.
source_values() { seq "$1" "$2" > d.new && mv d.new d.txt; }

fail() {
  echo "$*"
  ls -la temp
  exit 1
}

# wait_records <plik> <rekordy INTEGER>
wait_records() {
  local i=0
  while [ "$i" -lt 400 ]; do
    if [ -f "$1" ] && [ "$(file_size "$1")" -ge $(($2 * 4)) ]; then return 0; fi
    sleep 0.05
    i=$((i + 1))
  done
  fail "$1 nie ma $2 rekordow po 20 s"
}

server_kill() {
  kill -KILL "$_server_pid"
  wait "$_server_pid" 2>/dev/null || true
  _server_pid=""
}

adhoc() { xqry -a "$ADHOC" > adhoc.txt 2>&1 || fail "zapytanie ad hoc odrzucone: $(cat adhoc.txt)"; }

# Rekordy NOWEJ sesji: xqry widzi tylko to, co silnik wyda od tej chwili. Strumien w rozruchu (src>2) wydaje
# jednak wiersze null, ktorych nie ma w pliku, wiec na komplet rekordow czeka dopiero wait_records.
adhoc_rows() {
  xqry -s ah -m "$1" > rows.txt || fail "strumien ah nie oddal $1 rekordow"
  wait_records temp/ah "$1"
}

# verdict <ok|error> <rekordy danych> <rekordy indeksu> [killed]: wyrok check.py dla sztucznej pary plikow. SIGKILL
# rzadko trafia miedzy zapis rekordu a wpis w indeksie, wiec prawdziwa sesja nie pilnuje granicy tolerancji (#762).
verdict() {
  local expected="$1" records="$2" indexed="$3" got=ok
  shift 3
  python3 - "$records" "$indexed" <<'PY'
import struct
import sys

records, indexed = (int(arg) for arg in sys.argv[1:])
with open('saved/pair', 'wb') as data, open('saved/pair.meta', 'wb') as meta:
    data.write(struct.pack(f'={records}i', *range(100, 100 + records)))
    meta.write(bytes(8) + struct.pack('=BQQB', 0, indexed, 1, 0))
PY
  python3 check.py saved/pair saved/pair.meta 100 199 20 "$@" > verdict.txt 2>&1 || got=error
  [ "$got" = "$expected" ] || fail "check.py $*: $records rekordow i $indexed w indeksie to $got: $(cat verdict.txt)"
  [ "$got" = ok ] || grep -q "$records rekordow w danych i $indexed w indeksie" verdict.txt ||
    fail "inny blad: $(cat verdict.txt)"
}

# Po rotacji w katalogu zostaja deskryptory, archiwa i licznik - zadnego pliku roboczego.
only_archives() {
  local left
  left=$(find temp -type f | grep -vE '(\.desc|\.old[0-9]+|/counter)$' || true)
  [ -z "$left" ] || fail "zostaly pliki robocze: $left"
}

# Archiwum sesji, ktora skonczyla sie przed chwila: licznik trzyma juz numer nastepnej.
last_session() { echo $(($(cat temp/counter) - 1)); }

offline() { xretractor "$1" -m 40 -f < /dev/null > server.txt 2>&1 || fail "przebieg $1: $(cat server.txt)"; }

case "$1" in
  rotation_killed)
    source_values 100 199
    server_start rotation.rql -k
    wait_records temp/s 20
    server_kill
    for file in o s; do cp "temp/$file" "saved/$file"; done

    source_values 1000 1999
    offline rotation.rql
    for file in s o; do
      python3 check.py "temp/$file.old1" "temp/$file.meta.old1" 1000 1999 30
      python3 check.py "temp/$file.old0" "temp/$file.meta.old0" 100 199 20 killed
      cmp "temp/$file.old0" "saved/$file"
    done
    only_archives

    verdict ok 21 20 killed
    verdict error 22 20 killed
    verdict error 20 21 killed
    verdict error 21 20
    verdict error 20 21
    ;;

  rotation_added)
    source_values 100 199
    offline plain.rql
    for file in temp/*; do cp "$file" saved/; done

    # Licznika jeszcze nie ma (N = 0): zastane pliki biora numer 0, sesja nastepny.
    source_values 1000 1999
    offline rotation.rql
    # Najpierw wartosci, niezaleznie od numeru, potem numeracja.
    for file in s o; do
      python3 check.py "temp/$file.old$(last_session)" "temp/$file.meta.old$(last_session)" 1000 1999 30
    done
    [ "$(last_session)" -eq 1 ] || fail "sesja ma numer $(last_session), oczekiwano 1"
    for file in s o; do
      python3 check.py "temp/$file.old0" "temp/$file.meta.old0" 100 199 30
    done
    # Cala rodzina, takze cienie i segmenty retencji: kazdy plik roboczy sprzed zmiany ma archiwum .old0.
    for file in saved/*; do
      name=$(basename "$file")
      case "$name" in *.desc) continue ;; esac
      cmp "$file" "temp/$name.old0" || fail "$name nie trafil do archiwum .old0 bez zmian"
    done
    only_archives

    # Numer N-1 = 1 nalezy juz do poprzedniej sesji ROTATION: zastane pliki nie moga jej nadpisac.
    cp temp/s.old1 saved/s.old1
    source_values 2000 2999
    offline plain.rql
    source_values 3000 3999
    offline rotation.rql
    cmp temp/s.old1 saved/s.old1
    python3 check.py temp/s.old2 temp/s.meta.old2 2000 2999 30
    python3 check.py temp/s.old3 temp/s.meta.old3 3000 3999 30
    only_archives
    ;;

  adhoc_restart)
    source_values 100 199
    server_start plain.rql
    adhoc
    wait_records temp/ah 20
    xqry -k
    server_wait_exit
    python3 check.py temp/ah temp/ah.meta 100 199 20
    for file in temp/ah*; do cp "$file" saved/; done

    source_values 1000 1999
    export RDB_FAULT_ADHOC_REGISTER=1
    server_start plain.rql
    unset RDB_FAULT_ADHOC_REGISTER
    # Odmowa po imporcie do planu: zastane pliki maja zostac bajt w bajt.
    if xqry -a "$ADHOC" > refused.txt 2>&1; then fail "hak RDB_FAULT_ADHOC_REGISTER nie zadzialal"; fi
    for file in saved/ah*; do cmp "$file" "temp/$(basename "$file")" || fail "odmowa zmienila pliki strumienia ah"; done
    # `FILE` wskazuje magazyn dzialajacego strumienia albo jego zrodlo: odmowa, a oba pliki zostaja.
    for file in o ../d.txt; do
      if xqry -a "SELECT src[0] STREAM taken FROM src FILE '$file'" > taken.txt 2>&1; then fail "przyjety FILE '$file'"; fi
      grep -q "is in use by stream" taken.txt || fail "inna odmowa dla FILE '$file': $(cat taken.txt)"
    done
    [ "$(wc -l < d.txt)" -eq 1000 ] || fail "zapytanie ad hoc zmienilo plik zrodla"
    adhoc
    adhoc_rows 20
    xqry -k
    server_wait_exit
    python3 check.py temp/ah temp/ah.meta 1000 1999 20
    python3 check.py temp/o temp/o.meta 1000 1999 20
    ;;

  adhoc_reset)
    source_values 100 199
    server_start plain.rql
    adhoc
    wait_records temp/ah 20

    source_values 1000 1999
    xqry --reset plain.rql
    # Wymiana planu jest asynchroniczna: nazwa ah schodzi z magistrali dopiero przy aktywacji nowego.
    i=0
    while bus_own | grep -qE '\| ah *$'; do
      [ "$i" -lt 200 ] || fail "strumien ah nie zszedl z planu po --reset"
      sleep 0.05
      i=$((i + 1))
    done
    adhoc
    adhoc_rows 20
    xqry -k
    server_wait_exit
    python3 check.py temp/ah temp/ah.meta 1000 1999 20
    ;;

  adhoc_rotation)
    source_values 100 199
    server_start rotation.rql
    adhoc
    wait_records temp/ah 20
    server_kill
    cp temp/ah saved/ah

    source_values 1000 1999
    server_start rotation.rql
    adhoc
    adhoc_rows 20
    xqry -k
    server_wait_exit
    python3 check.py temp/ah.old1 temp/ah.meta.old1 1000 1999 20
    python3 check.py temp/ah.old0 temp/ah.meta.old0 100 199 20 killed
    cmp temp/ah.old0 saved/ah
    only_archives
    ;;

  adhoc_type)
    source_values 100 199
    server_start plain.rql
    xqry -a 'SELECT src[0]*0.5 STREAM ah FROM src>2' > adhoc.txt 2>&1 || fail "zapytanie ad hoc odrzucone: $(cat adhoc.txt)"
    wait_records temp/ah 20
    grep -q FLOAT temp/ah.desc || fail "pierwszy ah nie jest FLOAT: $(cat temp/ah.desc)"
    xqry -k
    server_wait_exit

    source_values 1000 1999
    server_start plain.rql
    adhoc
    adhoc_rows 20
    xqry -k
    server_wait_exit
    python3 check.py temp/ah temp/ah.meta 1000 1999 20
    ;;

  adhoc_retention)
    source_values 100 199
    server_start rotation.rql
    xqry -a "$ADHOC RETENTION 10 2" > adhoc.txt 2>&1 || fail "zapytanie ad hoc odrzucone: $(cat adhoc.txt)"
    wait_records temp/ah_segment_1 10
    xqry -k
    server_wait_exit
    for file in temp/ah*; do cp "$file" saved/; done

    server_start rotation.rql
    # Do 0.1.16 zapytanie przechodzilo, a silnik po cichu bral RETENTION z zachowanego .desc.
    if xqry -a "$ADHOC RETENTION 100 3" > refused.txt 2>&1; then fail "przyjeta RETENTION inna niz w zachowanym .desc"; fi
    grep -q "keeps its files under ROTATION" refused.txt || fail "inna odmowa: $(cat refused.txt)"
    [ "$(ls temp | grep -c '^ah')" -eq "$(ls saved | wc -l)" ] || fail "odmowa zmienila zestaw plikow strumienia ah"
    for file in saved/*; do cmp "$file" "temp/$(basename "$file")" || fail "odmowa zmienila pliki strumienia ah"; done
    xqry -a "$ADHOC RETENTION 10 2" > adhoc.txt 2>&1 || fail "ta sama RETENTION odrzucona: $(cat adhoc.txt)"
    xqry -k
    server_wait_exit
    ;;

  archive_source)
    printf '10\n20\n30\n40\n' > saved/source
    cat > named.rql <<'RQL'
ROTATION 'temp/counter'
STORAGE 'temp'
DECLARE a INTEGER STREAM src, 1 TEXTFILE 'temp/out.old0'
SELECT a STREAM out FROM src
RQL
    cp saved/source temp/out.old0
    rc=0
    xretractor named.rql -m 3 -r -k -f > refused.txt 2>&1 || rc=$?
    [ "$rc" -eq "$(errno_value EPROTO)" ] || fail "kod $rc zamiast EPROTO: $(cat refused.txt)"
    grep -q "source 'temp/out.old0' is named like a rotation archive of stream 'out'" refused.txt || fail "inna odmowa: $(cat refused.txt)"
    cmp saved/source temp/out.old0
    [ "$(ls temp)" = "out.old0" ] || fail "odmowa zmienila katalog magazynu"
    rm temp/out.old0

    # Archiwum sesji 0 jest zrodlem sesji 1.
    source_values 100 199
    offline rotation.rql
    cp temp/o.old0 saved/o.old0
    cat > older.rql <<'RQL'
ROTATION 'temp/counter'
STORAGE 'temp'
DECLARE d INTEGER STREAM old, 1/50 BINFILE 'temp/o.old0'
SELECT old[0] STREAM o FROM old
RQL
    offline older.rql
    cmp saved/o.old0 temp/o.old0
    python3 check.py temp/o.old1 temp/o.meta.old1 100 139 30

    # Ad hoc: archiwum numer 2 zapisze dopiero biezaca sesja, choc w liczniku stoi juz 3.
    source_values 1000 1999
    server_start rotation.rql -k
    wait_records temp/s 10
    cp saved/source temp/s.old2
    if xqry -a "DECLARE a INTEGER STREAM late, 1/50 TEXTFILE 'temp/s.old2'" > refused.txt 2>&1; then
      fail "przyjete zrodlo o nazwie archiwum biezacej sesji"
    fi
    grep -q "source 'temp/s.old2' is named like a rotation archive of stream 's'" refused.txt || fail "inna odmowa: $(cat refused.txt)"
    xqry -a "DECLARE a INTEGER STREAM earlier, 1/50 BINFILE 'temp/o.old1'" > adhoc.txt 2>&1 ||
      fail "odrzucone archiwum wczesniejszej sesji: $(cat adhoc.txt)"
    wait_records temp/s 30
    xqry -k
    server_wait_exit
    cmp saved/source temp/s.old2
    # Plik polozony w trakcie sesji zajal jej numer, wiec cala sesja ma nastepny.
    for file in s o; do python3 check.py "temp/$file.old3" "temp/$file.meta.old3" 1000 1999 20; done
    only_archives
    ;;

  archive_taken)
    # Dwie zwykle sesje: oba komplety archiwow zostaja, kazdy z danymi swojej sesji.
    source_values 100 199
    offline rotation.rql
    source_values 200 299
    offline rotation.rql
    for file in s o; do
      python3 check.py "temp/$file.old0" "temp/$file.meta.old0" 100 199 30
      python3 check.py "temp/$file.old1" "temp/$file.meta.old1" 200 299 30
    done
    only_archives
    for file in temp/*.old[01]; do cp "$file" saved/; done
    kept() { for file in saved/*; do cmp "$file" "temp/$(basename "$file")" || fail "$(basename "$file") zmienione: $1"; done; }

    # Skasowany licznik zaczyna od pierwszego wolnego numeru.
    rm temp/counter
    source_values 300 399
    offline rotation.rql
    kept "sesja po skasowaniu licznika"
    for file in s o; do python3 check.py "temp/$file.old2" "temp/$file.meta.old2" 300 399 30; done
    [ "$(cat temp/counter)" -eq 3 ] || fail "licznik $(cat temp/counter), oczekiwano 3"
    only_archives

    # Cudzy plik pod nazwa archiwum indeksu jednego strumienia powstaje w trakcie sesji 3: numer zmienia cala sesja.
    source_values 1000 1999
    server_start rotation.rql -k
    wait_records temp/s 20
    echo foreign > temp/s.meta.old3
    xqry -k
    server_wait_exit
    kept "zamkniecie sesji z zajetym numerem"
    [ "$(cat temp/s.meta.old3)" = foreign ] || fail "nadpisany plik polozony w trakcie sesji"
    for file in s o; do python3 check.py "temp/$file.old4" "temp/$file.meta.old4" 1000 1999 20; done
    [ "$(find temp -name '*.old3')" = temp/s.meta.old3 ] || fail "sesja podzielona miedzy numery: $(ls temp)"
    only_archives

    source_values 2000 2999
    offline rotation.rql
    for file in s o; do python3 check.py "temp/$file.old5" "temp/$file.meta.old5" 2000 2999 30; done
    ;;

  *)
    echo "nieznany scenariusz: $1"
    exit 2
    ;;
esac
