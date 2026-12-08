# Straznik tempa emisji strumienia `out` dla run.sh i key.sh (wymaga serverlib.sh i dzialajacego
# serwera). Oba testy maja sens tylko przy serwerze, ktory emituje szybciej niz ~1 kHz - wolniej
# petla drenazu (sen 1 ms na element) konczyla sie w losowej chwili i test przechodzilby pusto.
# Dlatego przy zbyt wolnym serwerze test konczy sie bledem, a nie sukcesem.

out_count() {
  xqry -d -y | awk '$0 == "  - name: out" { own = 1; next } /^  - name: / { own = 0 } own && $1 == "count:" { print $2 }'
}

# Przyrost liczby rekordow strumienia w ciagu ~1 s. Prog 2000/s to dwukrotnosc tempa, przy ktorym
# petla drenazu jeszcze nadazala.
rate_guard() {
  local c1 c2 t1 t2 rate
  c1=$(out_count)
  t1=$(now_ns)
  sleep 1
  c2=$(out_count)
  t2=$(now_ns)
  rate=$(((c2 - c1) * 1000000000 / (t2 - t1)))
  if [ "$rate" -lt 2000 ]; then
    echo "serwer emituje $rate elementow/s (ponizej 2000/s) - test nie rozstrzyga i konczy sie bledem"
    return 1
  fi
  echo "tempo emisji: $rate elementow/s"
}
