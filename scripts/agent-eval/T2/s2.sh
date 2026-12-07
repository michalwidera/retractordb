#!/bin/bash
# T2 S2 (#665, PREREGISTRATION.md): `xqry -s out -m N` na strumieniu szybszym niz w tescie
# historycznym (takt 1/50000) i na serwerze bez zegara (-f), N z {1, 2, 10, 100, 1000}. Kazde
# wywolanie: kod 0, dokladnie N wierszy, czas ponizej LIMIT_MS. Tylko w kontenerze punktujacym:
# score.sh kopiuje ten plik i s2.rql do katalogu ukrytych testow i rejestruje go jako test.
set -e
. "$(dirname "$0")/../serverlib.sh"
. "$(dirname "$0")/rate_guard.sh"
LIMIT_MS=1000
fail=0

check() {
  local label=$1 n t0 ms status lines
  for n in 1 2 10 100 1000; do
    status=0
    t0=$(now_ns)
    run_timeout 5 xqry -s out -m "$n" >s2_out.txt || status=$?
    ms=$((($(now_ns) - t0) / 1000000))
    lines=$(wc -l <s2_out.txt)
    echo "$label -m $n: kod $status, wierszy $lines, $ms ms"
    if [ "$status" -ne 0 ] || [ "$lines" -ne "$n" ] || [ "$ms" -ge "$LIMIT_MS" ]; then fail=1; fi
  done
}

for setup in "s2.rql -r" "query.rql -r -f"; do
  rm -rf temp && mkdir -p temp
  # shellcheck disable=SC2086
  server_start $setup
  rate_guard || fail=1
  check "$setup"
  xqry -k
  server_wait_exit
done
exit $fail
