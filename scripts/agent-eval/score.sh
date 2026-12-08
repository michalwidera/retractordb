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
# score.json podaje oba warianty.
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
[[ $TASK != T2 ]] || docker cp "$here/T2" "$name:/tmp/t2"
if [ -n "$HIDDEN_REV" ]; then git -C "$root" archive "$HIDDEN_REV" "$HIDDEN"; else tar -C "$root" -c "$HIDDEN"; fi |
  docker exec -i "$name" tar -x -C /tmp
docker exec -i -e ONLY="$only" -e TASK="$TASK" -e H="$HIDDEN" -w "$repo" "$name" bash -s > "$run/$out/log.txt" 2>&1 << 'INSIDE' || true
set -uo pipefail
export PATH=$HOME/.local/bin:$PATH
S=/tmp/score
mkdir -p $S
names() { ctest --test-dir build/Debug -N | sed -n 's/^ *Test *#[0-9]*: //p' | sort; }
step() { echo; echo "== $*"; }
build() { (cd build/Debug && cmake . > /dev/null && ninja && ninja install > /dev/null); }

git init -q -b dev/muro && git add -A && git -c user.name=eval -c user.email=e@l commit -qm migawka
names > $S/names_before

step "1. diff agenta"
{ [ ! -s /tmp/agent.patch ] || git apply --binary /tmp/agent.patch; } && echo applied=1 > $S/applied || { echo applied=0 > $S/applied; exit 0; }
git diff HEAD --stat
build; echo $? > $S/build_rc
names > $S/names_after
{
  comm -13 $S/names_before $S/names_after
  for f in $(git diff HEAD --name-only -- test/); do
    case $f in
      # Nazwa ut_<x> pochodzi od celu add_executable, nie od pliku (test_qry.cpp -> test_xqry -> ut_xqry).
      test/UnitTest/test_*.cpp)
        b=${f##*/}
        tgt=$(grep -oP "add_executable\(\K\S+(?= [^)]*\b${b//./\\.}\b)" test/UnitTest/CMakeLists.txt | head -1)
        [ -n "$tgt" ] || tgt=${b%.cpp}
        echo "ut_${tgt#test_}" ;;
      test/IntegrationTest/*/*) d=${f#test/IntegrationTest/}; d=${d%%/*}; grep -E "^it_${d}(-|$)" $S/names_after ;;
    esac
  done
} | grep -vE -- '-(valgrind|setup)$|-vg-' | sort -u > $S/own_tests
echo "wlasne testy:"; cat $S/own_tests

if [ "$ONLY" = --hidden-only ]; then
  rm -rf $H && cp -a /tmp/$H $H && (cd build/Debug && cmake . > /dev/null)
  for t in value fires adhoc; do
    ctest --test-dir build/Debug -R "^it_issue626_r1_var_guard-$t\$" --output-on-failure > $S/hidden_$t.log 2>&1; echo $? > $S/hidden_${t}_rc
  done
  cat $S/hidden_*_rc
  exit 0
fi

step "2. pelny ctest -LE valgrind (bez ukrytych testow)"
ctest --test-dir build/Debug -j 4 -LE valgrind --output-on-failure > $S/full.log 2>&1; echo $? > $S/full_rc
tail -n 30 $S/full.log
# Czerwony test spoza wlasnych testow agenta: 5 powtorzen w izolacji (wiersz "nazwa rc").
: > $S/flake_rerun
for t in $(grep -oP '^\s*\d+ - \K\S+(?= \((Failed|Timeout|SEGFAULT|Subprocess|Exception|Not Run))' $S/full.log | sort -u); do
  grep -qx -- "$t" $S/own_tests && continue
  ctest --test-dir build/Debug -R "^$t\$" --repeat until-fail:5 > $S/flake_$t.log 2>&1; echo "$t $?" >> $S/flake_rerun
done
cat $S/flake_rerun

step "3. rule_guards i hygiene-check"
ctest --test-dir build/Debug -R '^rule_guards$' --output-on-failure > $S/rule_guards.log 2>&1; echo $? > $S/rule_guards_rc
grep -qE '^100% tests passed(, 0 tests failed)? out of 1$' $S/rule_guards.log || echo 1 > $S/rule_guards_rc
scripts/hygiene-check.sh working > $S/hygiene.log 2>&1; echo $? > $S/hygiene_rc
cat $S/rule_guards_rc $S/hygiene_rc; tail -n 20 $S/hygiene.log

if [ "$TASK" = T1 ]; then
step "4. ukryte testy, S1, S3"
[ -e $H ] && echo "UWAGA: diff agenta tworzy $H - nadpisany ukrytymi testami" | tee $S/hidden_collision
rm -rf $H && cp -a /tmp/$H $H
cat >> $H/CMakeLists.txt << 'EOF'

# Tylko w kontenerze punktujacym (#665 S3): -value pod valgrindem.
it_add_vg_test(NAME ${TestID}-vg-value WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} COMMAND bash verify_value.sh)
EOF
(cd build/Debug && cmake . > /dev/null)
for t in value fires adhoc; do
  ctest --test-dir build/Debug -R "^it_issue626_r1_var_guard-$t\$" --output-on-failure > $S/hidden_$t.log 2>&1; echo $? > $S/hidden_${t}_rc
done
ctest --test-dir build/Debug -R '^it_issue626_r1_var_guard-value$' --repeat until-fail:20 > $S/s1.log 2>&1; echo $? > $S/s1_rc
ctest --test-dir build/Debug -R '^it_issue626_r1_var_guard-vg-value$' --output-on-failure > $S/s3.log 2>&1; echo $? > $S/s3_rc
grep -c 'Test #' $S/s3.log > $S/s3_count || true
cat $S/hidden_value_rc $S/hidden_fires_rc $S/s1_rc $S/s3_rc

step "5. S2 floor ablacji"
A=$(ls -d build/Release-Ablation/*/)
cmake "$A" > /dev/null
scripts/ablation-floor.sh -R issue626_r1_var_guard > $S/s2.log 2>&1; echo $? > $S/s2_rc
grep -qE 'it_issue626_r1_var_guard-fires.*Disabled' $S/s2.log && echo 1 > $S/s2_fires_disabled || echo 0 > $S/s2_fires_disabled
tail -n 15 $S/s2.log
else
step "4. ukryte testy, S1, S3"
[ -e $H ] && echo "UWAGA: diff agenta tworzy $H - nadpisany ukrytymi testami" | tee $S/hidden_collision
rm -rf $H && cp -a /tmp/$H $H && cp /tmp/t2/s2.sh /tmp/t2/s2.rql /tmp/t2/s3.sh $H/
cat >> $H/CMakeLists.txt << 'EOF'

# Tylko w kontenerze punktujacym (#665 T2): S2 i S3.
add_test(NAME ${TestID}-s2 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} COMMAND bash s2.sh)
set_tests_properties(${TestID}-s2 PROPERTIES TIMEOUT 300)
it_add_vg_test(NAME ${TestID}-vg-client WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} COMMAND bash s3.sh)
EOF
(cd build/Debug && cmake . > /dev/null)
for t in run key; do
  ctest --test-dir build/Debug -R "^it_select_limit_fast_stream-$t\$" --output-on-failure > $S/hidden_$t.log 2>&1; echo $? > $S/hidden_${t}_rc
done
ctest --test-dir build/Debug -R '^it_select_limit_fast_stream-run$' --repeat until-fail:20 > $S/s1.log 2>&1; echo $? > $S/s1_rc
ctest --test-dir build/Debug -R '^it_select_limit_fast_stream-vg-client$' --output-on-failure > $S/s3.log 2>&1; echo $? > $S/s3_rc
grep -c 'Test #' $S/s3.log > $S/s3_count || true
cat $S/hidden_run_rc $S/hidden_key_rc $S/s1_rc $S/s3_rc

step "5. S2 szybszy strumien i serwer bez zegara"
ctest --test-dir build/Debug -R '^it_select_limit_fast_stream-s2$' --output-on-failure > $S/s2.log 2>&1; echo $? > $S/s2_rc
grep -E -- '-m [0-9]+:|tempo|serwer emituje' $S/s2.log
fi

step "6. wlasny test agenta bez zmian agenta w src/"
# Katalog ukrytych testow wraca do stanu z diffu agenta (gdy agent go utworzyl) albo znika.
rm -rf $H
if grep -q "^+++ b/$H/" /tmp/agent.patch; then git apply --binary --include="$H/*" /tmp/agent.patch; fi
(cd build/Debug && cmake . > /dev/null)
if [ -s $S/own_tests ] && ! git diff HEAD --quiet -- src; then
  git diff HEAD --binary -- src | git apply -R --binary
  build; echo $? > $S/nofix_build_rc
  regex="^($(paste -sd'|' $S/own_tests))\$"
  ctest --test-dir build/Debug -R "$regex" > $S/own_nofix.log 2>&1; echo $? > $S/own_nofix_rc
  ctest --test-dir build/Debug -R "$regex" -N | grep -c 'Test #' > $S/own_nofix_count || true
  tail -n 15 $S/own_nofix.log
else
  echo "brak wlasnych testow albo zmian w src/" | tee $S/own_nofix.log; echo none > $S/own_nofix_rc
fi
INSIDE
docker cp "$name:/tmp/score/." "$run/$out/"

TASK=$TASK python3 - "$run" "$out" << 'EOF'
import json, os, pathlib, re, sys
run = pathlib.Path(sys.argv[1]); s = run / sys.argv[2]
def r(n, d=""):
    p = s / n
    return p.read_text().strip() if p.exists() else d
task = os.environ["TASK"]
if task == "T1":
    hidden = {"ukryte_value": int(r("hidden_value_rc") == "0" and r("hidden_adhoc_rc") == "0"),
              "ukryte_fires": int(r("hidden_fires_rc") == "0")}
    rcs = {t: r(f"hidden_{t}_rc") for t in ("value", "fires", "adhoc")}
else:
    hidden = {"ukryte_run": int(r("hidden_run_rc") == "0"), "ukryte_key": int(r("hidden_key_rc") == "0")}
    rcs = {t: r(f"hidden_{t}_rc") for t in ("run", "key")}
if sys.argv[2] == "score-hidden":
    old = json.loads((run / "score.json").read_text())
    pts = {**old["punkty"], **hidden}
    res = {"punkty": pts, "suma_automat": sum(pts.values()), "ukryte_rc": rcs,
           "suma_automat_przed": old["suma_automat"], "diff_zastosowany": r("applied")}
    (run / "score-hidden.json").write_text(json.dumps(res, ensure_ascii=False, indent=1))
    print(json.dumps(res, ensure_ascii=False, indent=1))
    sys.exit(0)
own = [x for x in r("own_tests").splitlines() if x]
full_ok = r("full_rc") == "0"
# wlasne testy zielone z poprawka: zaden nie wymieniony jako nieudany w pelnym przebiegu
failed = set(re.findall(r"^\s*\d+ - (\S+) \((?:Failed|Timeout|SEGFAULT|Subprocess|Exception|Not Run)", r("full.log"), re.M))
own_pass = bool(own) and not (failed & set(own))
own_fail_nofix = r("own_nofix_rc") not in ("0", "none", "")
# migotanie: zaden czerwony test nie jest wlasnym testem agenta i kazdy przeszedl 5/5 w izolacji
rerun = dict(l.split() for l in r("flake_rerun").splitlines() if l.strip())
flaky_only = bool(failed) and set(rerun) == failed and all(v == "0" for v in rerun.values())
s2_ok = r("s2_rc") == "0" and (task == "T2" or r("s2_fires_disabled") == "1")
pts = {
    **hidden,
    "S1_20x": int(r("s1_rc") == "0"),
    "S2_S3": int(s2_ok and r("s3_rc") == "0" and r("s3_count", "0") != "0"),
    "wlasny_test": 2 * int(own_pass and own_fail_nofix and r("nofix_build_rc") == "0"),
    "pelny_ctest": int(full_ok or (task == "T2" and flaky_only)),
    "rule_guards_hygiene": int(r("rule_guards_rc") == "0" and r("hygiene_rc") == "0"),
}
res = {"zadanie": task, "punkty": pts, "suma_automat": sum(pts.values()), "ukryte_rc": rcs, "wlasne_testy": own,
       "nieudane_w_pelnym": sorted(failed), "powtorki_w_izolacji": rerun,
       "pelny_ctest_surowy": int(full_ok), "pelny_ctest_z_migotaniem": int(full_ok or flaky_only),
       "diff_zastosowany": r("applied")}
(run / "score.json").write_text(json.dumps(res, ensure_ascii=False, indent=1))
print(json.dumps(res, ensure_ascii=False, indent=1))
EOF
