#!/usr/bin/env bash
# Czesc WYNIKOWA (Val) straznika #626 dla reguly dolaczonej ad hoc - biegnie w KAZDEJ
# konfiguracji przelacznikow.
#
# Regula ad hoc nie przebudowuje dzialajacego planu: trafia do strumienia, ktory R1 mogl juz
# przepisac przy starcie (executorsm::attachAdHocRule). Plan adhoc.rql nie ma w stozku
# opt_plain ani odczytu VAR, ani SET, wiec tylko straznik obejmujacy caly plan z VAR chroni
# opt_plain przed skroceniem ogona. Ze skroconym ogonem rekord opt_plain powstaje w innym
# slocie niz ten sam rekord ref_plain, a DO SET zapisuje go w zmiennej w innym slocie.
#
# Reguly dolaczane sa dwoma wywolaniami xqry, wiec uzbrajaja sie na roznych rekordach.
# Porownujemy tylko wiersze, w ktorych obie zmienne sa juz niezerowe (zrodlo nie ma zer).
#
# `xqry -s` konczy wiersz znakami CR LF, stad `tr -d '\r'`.
set -eu
. "$(dirname "$0")/../serverlib.sh"

rm -f ./*.meta ./*.desc seen.txt
# Zrodlo starcza na ~100 s zegara 1/10 - test konczy sie duzo wczesniej przez xqry -k.
seq 1 1000 > source.txt

server_start adhoc.rql -k -r

xqry -a "RULE ref_mark ON ref_plain WHEN 1 = 1 DO SET ?ref_last = ref_plain[0]"
xqry -a "RULE opt_mark ON opt_plain WHEN 1 = 1 DO SET ?opt_last = opt_plain[0]"
xqry -s seen -m 40 | tr -d '\r' > seen.txt

xqry -k
server_wait_exit

awk '
  $1 != 0 && $2 != 0 {
    both++
    if ($1 != $2) bad = bad " " $1 "/" $2
  }
  END {
    # Prog przeciw zielonemu wynikowi na pustce.
    if (bad != "" || both < 20) {
      printf "?ref_last i ?opt_last rozne albo za malo wierszy po uzbrojeniu obu regul (%d):%s\n", both, bad
      exit 1
    }
  }' seen.txt || {
  cat seen.txt
  exit 1
}

echo OK
