#!/bin/bash
# covers: qry.qry.19~1
# Cisza strumienia przy zywym serwerze i zapisanym kliencie ma byc nazwana jako cisza strumienia,
# a nie jako milczenie serwera (#659, kierunek B).
#
# Strumien o stalym okresie sie tu nie nadaje: pierwszy wiersz przychodzi po pelnym interwale, wiec
# kazda przerwa dluzsza od limitu ciszy pada juz przed pierwszym wierszem (werdykt noData). Zrodlem jest
# FIFO (DEVICE) z pisarzem trzymanym na deskryptorze 3: dwa rekordy przechodza od razu, a potem slot czeka
# na dane do terminu TIMEOUT 5 s, nie trzymajac blokad modelu (it_device_timeout, krok 6). Limit ciszy
# klienta wynosi 1 s: klient pyta wtedy serwer (`hello`), ten odpowiada, a kolejka odpowiedzi klienta
# wciaz istnieje. Do 2026-12-05 klient meldowal tu "server did not answer within the timeout".
set -e
. "$(dirname "$0")/../serverlib.sh"
rm -rf temp && mkdir -p temp
rm -f in.fifo && mkfifo in.fifo
# Pisarz bez danych: O_RDWR nie blokuje otwarcia, a FIFO nie widzi EOF, dopoki deskryptor jest otwarty.
exec 3<>in.fifo
python3 -c 'import os, struct; os.write(3, struct.pack("=ii", 7, 8))'

# Bramka -x: przetwarzanie rusza na subskrypcji klienta, wiec oba rekordy trafiaja do niego.
server_start query.rql -r -k -x

set +e
run_timeout 30 xqry -s out -m 100 --config client.toml </dev/null >out.txt 2>err.txt
status=$?
set -e
echo "xqry: kod $status, wierszy $(wc -l <out.txt)"
if [ "$status" -eq 0 ] || [ "$status" -eq 124 ]; then
  echo "FAIL: oczekiwano bledu ciszy strumienia, kod $status"
  cat err.txt
  exit 1
fi
grep -q 'out: stream delivered nothing within the timeout; the server is alive' err.txt || {
  echo "FAIL: klient nie nazwal ciszy strumienia"
  cat err.txt
  exit 1
}

# Zamkniecie pisarza daje EOF, wiec czekajacy slot konczy sie od razu, a nie po terminie.
exec 3>&-
xqry -k
server_wait_exit
