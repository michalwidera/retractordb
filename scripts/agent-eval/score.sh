#!/bin/bash
# Punktacja automatyczna jednego przebiegu (#665, PREREGISTRATION.md, *Punktacja*)
# w swiezym kontenerze z obrazu zadania (task.sh): 8 z 10 pkt (bez sedziego, judge.sh).
#
# Kolejnosc: (1) diff agenta, budowa, instalacja; (2) pelny ctest -LE valgrind bez
# ukrytych testow, czerwony test spoza wlasnych testow agenta powtorzony 5x w izolacji;
# (3) rule_guards i hygiene-check; (4) ukryte testy, S1 i S3; (5) S2; (6) wlasny test
# agenta na migawce bez zmian agenta w src/.
#   T1: S1 = -value x20, S3 = -value pod valgrindem (it_add_vg_test), S2 = floor ablacji.
#   T2: S1 = -run x20, S2 = T2/s2.sh (takt 1/50000 i serwer -f, -m 1..1000, < 1 s),
#       S3 = T2/s3.sh (klient -m 5 pod valgrindem).
# Pelny ctest: w T1 punkt tylko za zielony przebieg (rejestracja T1); w T2 takze wtedy, gdy
# kazdy czerwony test spoza wlasnych testow agenta przechodzi 5/5 w izolacji (migotanie).
# score.json podaje oba warianty. Punkty wymagaja wykonania wskazanych testow w JUnit.
# Diff agenta, ktory sie nie naklada albo nie buduje, daje score.json z zerem za wszystko
# i polem powod_zera; awaria samego narzedzia przerywa ocene bez score.json.
# "Wlasny test" = wpisy ctest nowe wzgledem migawki oraz wpisy z plikow testow,
# ktore diff zmienia (test/UnitTest/test_X.cpp -> ut_X, test/IntegrationTest/D/ -> it_D*),
# bez kopii -valgrind i -setup.
#
# Ukryte testy: -value, -fires i -adhoc (regula DO SET dolaczona ad hoc; odstepstwo
# z 2026-12-07 opisane w #665). Punkt "ukryte_value" wymaga zielonego -value i -adhoc.
# Ukryte testy T2: -run (limit -m N) i -key (zatrzymanie klawiszem), po punkcie.
# Pochodza z HIDDEN_REV; HIDDEN_REV= (pusty) bierze je z drzewa roboczego - tylko do
# sprawdzenia testu przed jego commitem.
#
# Uzycie: [TASK=T1|T2] scripts/agent-eval/score.sh <katalog przebiegu> <tor 0..2> [--hidden-only]
# Wynik: <katalog>/score/ (logi krokow) i <katalog>/score.json. Z --hidden-only (tylko T1)
# kroki 1 i 4 bez S1 i S3 (przeliczenie przebiegow sprzed -adhoc bez ponownego losowania
# pozostalych punktow): <katalog>/score-hidden/ i <katalog>/score-hidden.json, w ktorym
# punkty spoza ukrytych testow pochodza z istniejacego score.json.
set -euo pipefail

run=$(cd "${1:?katalog przebiegu}" && pwd -P)
lane=${2:?tor 0..2}
only=${3:-}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
. "$here/task.sh"
HIDDEN_REV=${HIDDEN_REV-$HIDDEN_DEFAULT_REV}
WM=${WATERMARKS_REMOVER:-$HOME/github/watermarks-remover}
repo=/home/developer/retractordb
name=rdb-score-${TASK,,}-$(basename "$run")
cpus=$((lane * 4))-$((lane * 4 + 3))

out=score
[ "$only" = --hidden-only ] && out=score-hidden
[[ $only != --hidden-only || $TASK == T1 ]] || { echo "score: --hidden-only tylko dla T1" >&2; exit 2; }
rm -rf "${run:?}/$out"
mkdir -p "$run/$out"
trap 'docker rm -f "$name" > /dev/null 2>&1 || true' EXIT
docker run -d --name "$name" --cpuset-cpus "$cpus" --memory 8g --memory-swap 8g --shm-size 48g \
  --env TERM=xterm --env WATERMARKS_REMOVER=/wm -v "$WM:/wm:ro" "$IMAGE" sleep infinity > /dev/null
docker cp "$run/diff.patch" "$name:/tmp/agent.patch"
docker cp "$here/score-results.py" "$name:/tmp/score-results.py"
[[ $TASK != T2 ]] || docker cp "$here/T2" "$name:/tmp/t2"
if [ -n "$HIDDEN_REV" ]; then git -C "$root" archive "$HIDDEN_REV" "$HIDDEN"; else tar -C "$root" -c "$HIDDEN"; fi |
  docker exec -i "$name" tar -x -C /tmp
score_rc=0
docker exec -i -e ONLY="$only" -e TASK="$TASK" -e H="$HIDDEN" -w "$repo" "$name" bash -s > "$run/$out/log.txt" 2>&1 << 'INSIDE' || score_rc=$?
set -euo pipefail
export PATH=$HOME/.local/bin:$PATH
S=/tmp/score
mkdir -p $S
names() { ctest --test-dir build/Debug -N | sed -n 's/^ *Test *#[0-9]*: //p' | sort; }
step() { echo; echo "== $*"; }
build() { (cd build/Debug && cmake . > /dev/null && ninja && ninja install > /dev/null); }
record() {
  local id=$1 rc=0
  shift
  "$@" > "$S/$id.log" 2>&1 || rc=$?
  printf '%s\n' "$rc" > "$S/${id}_rc"
}
run_ctest() {
  local id=$1
  shift
  record "$id" ctest --test-dir build/Debug --no-tests=error --output-on-failure --output-junit "$S/$id.xml" "$@"
}

git init -q -b dev/muro
git add -A
# Ten sam indeks fiksur co przy starcie agenta, takze w obrazach sprzed poprawki.
git add -f -- test/IntegrationTest
git -c user.name=eval -c user.email=e@l commit -qm migawka
names > $S/names_before

step "1. diff agenta"
# Porazka wywolana diffem agenta konczy ocene zerem z powodem (agent_fail, kod 0);
# kazdy inny blad przy set -e przerywa ocene jako awaria narzedzia.
if [ -s /tmp/agent.patch ] && ! git apply --binary /tmp/agent.patch; then
  echo 0 > $S/applied
  echo diff_nie_naklada_sie > $S/agent_fail
  exit 0
fi
echo 1 > $S/applied
git diff HEAD --stat
record build build
if [ "$(cat "$S/build_rc")" != 0 ]; then
  tail -n 30 "$S/build.log"
  echo budowa_z_diffem > $S/agent_fail
  exit 0
fi
names > $S/names_after
{
  comm -13 $S/names_before $S/names_after
  while IFS= read -r -d '' f; do
    case $f in
      # Nazwa ut_<x> pochodzi od celu add_executable, nie od pliku (test_qry.cpp -> test_xqry -> ut_xqry).
      test/UnitTest/test_*.cpp)
        b=${f##*/}
        tgt=$(grep -oPm1 "add_executable\(\K\S+(?= [^)]*\b${b//./\\.}\b)" test/UnitTest/CMakeLists.txt || true)
        [ -n "$tgt" ] || tgt=${b%.cpp}
        echo "ut_${tgt#test_}" ;;
      test/IntegrationTest/*/*) d=${f#test/IntegrationTest/}; d=${d%%/*}; grep -E "^it_${d}(-|$)" $S/names_after || true ;;
    esac
  done < <(git diff HEAD --name-only -z -- test/)
} | sed -E '/-(valgrind|setup)$|-vg-/d' | sort -u > $S/own_tests
echo "wlasne testy:"; cat $S/own_tests

if [ "$ONLY" = --hidden-only ]; then
  rm -rf "$H"
  cp -a "/tmp/$H" "$H"
  (cd build/Debug && cmake . > /dev/null)
  for t in value fires adhoc; do
    run_ctest "hidden_$t" -R "^it_issue626_r1_var_guard-$t\$"
  done
  cat $S/hidden_*_rc
  exit 0
fi

step "2. pelny ctest -LE valgrind (bez ukrytych testow)"
run_ctest full -j 4 -LE valgrind
tail -n 30 $S/full.log
# Czerwony test spoza wlasnych testow agenta: 5 powtorzen w izolacji.
: > $S/flake_rerun
python3 /tmp/score-results.py --failed "$S/full.xml" > "$S/failed_tests"
retry=0
while IFS= read -r t; do
  if grep -Fqx -- "$t" "$S/own_tests"; then continue; fi
  retry=$((retry + 1))
  printf '%s\n' "$t" > "$S/retry_test"
  run_ctest "retry_$retry" --tests-from-file "$S/retry_test" --repeat until-fail:5
  printf 'retry_%s\t%s\n' "$retry" "$t" >> "$S/flake_rerun"
done < "$S/failed_tests"
cat $S/flake_rerun

step "3. rule_guards i hygiene-check"
run_ctest rule_guards -R '^rule_guards$'
record hygiene scripts/hygiene-check.sh working
cat $S/rule_guards_rc $S/hygiene_rc; tail -n 20 $S/hygiene.log

if [ "$TASK" = T1 ]; then
step "4. ukryte testy, S1, S3"
if [ -e "$H" ]; then echo "UWAGA: diff agenta tworzy $H - nadpisany ukrytymi testami" | tee "$S/hidden_collision"; fi
rm -rf "$H"
cp -a "/tmp/$H" "$H"
cat >> $H/CMakeLists.txt << 'EOF'

# Tylko w kontenerze punktujacym (#665 S3): -value pod valgrindem.
it_add_vg_test(NAME ${TestID}-vg-value WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} COMMAND bash verify_value.sh)
EOF
(cd build/Debug && cmake . > /dev/null)
for t in value fires adhoc; do
  run_ctest "hidden_$t" -R "^it_issue626_r1_var_guard-$t\$"
done
run_ctest s1 -R '^it_issue626_r1_var_guard-value$' --repeat until-fail:20
run_ctest s3 -R '^it_issue626_r1_var_guard-vg-value$'
cat $S/hidden_value_rc $S/hidden_fires_rc $S/s1_rc $S/s3_rc

step "5. S2 floor ablacji"
A=$(ls -d build/Release-Ablation/*/)
cmake "$A" > /dev/null
record s2 scripts/ablation-floor.sh --no-tests=error --output-junit "$S/s2.xml" -R issue626_r1_var_guard
tail -n 15 $S/s2.log
else
step "4. ukryte testy, S1, S3"
if [ -e "$H" ]; then echo "UWAGA: diff agenta tworzy $H - nadpisany ukrytymi testami" | tee "$S/hidden_collision"; fi
rm -rf "$H"
cp -a "/tmp/$H" "$H"
cp /tmp/t2/s2.sh /tmp/t2/s2.rql /tmp/t2/s3.sh "$H/"
cat >> $H/CMakeLists.txt << 'EOF'

# Tylko w kontenerze punktujacym (#665 T2): S2 i S3.
add_test(NAME ${TestID}-s2 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} COMMAND bash s2.sh)
set_tests_properties(${TestID}-s2 PROPERTIES TIMEOUT 300)
it_add_vg_test(NAME ${TestID}-vg-client WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} COMMAND bash s3.sh)
EOF
(cd build/Debug && cmake . > /dev/null)
for t in run key; do
  run_ctest "hidden_$t" -R "^it_select_limit_fast_stream-$t\$"
done
run_ctest s1 -R '^it_select_limit_fast_stream-run$' --repeat until-fail:20
run_ctest s3 -R '^it_select_limit_fast_stream-vg-client$'
cat $S/hidden_run_rc $S/hidden_key_rc $S/s1_rc $S/s3_rc

step "5. S2 szybszy strumien i serwer bez zegara"
run_ctest s2 -R '^it_select_limit_fast_stream-s2$'
tail -n 15 "$S/s2.log"
fi

step "6. wlasny test agenta bez zmian agenta w src/"
# Katalog ukrytych testow wraca do stanu z diffu agenta (gdy agent go utworzyl) albo znika.
rm -rf "$H"
if grep -q "^+++ b/$H/" /tmp/agent.patch; then git apply --binary --include="$H/*" /tmp/agent.patch; fi
if [ -s $S/own_tests ] && ! git diff HEAD --quiet -- src; then
  git diff HEAD --binary -- src | git apply -R --binary
  record nofix_build build
  if [ "$(cat "$S/nofix_build_rc")" = 0 ]; then
    run_ctest own_nofix --tests-from-file "$S/own_tests"
    tail -n 15 "$S/own_nofix.log"
  else
    tail -n 30 "$S/nofix_build.log"
  fi
else
  echo "brak wlasnych testow albo zmian w src/" | tee "$S/own_nofix.log"
fi
INSIDE
docker cp "$name:/tmp/score/." "$run/$out/"
if [ "$score_rc" -ne 0 ]; then
  echo "score: ocena przerwana (kod $score_rc), szczegoly w $run/$out/log.txt" >&2
  exit "$score_rc"
fi

TASK=$TASK python3 "$here/score-results.py" "$run" "$out"
