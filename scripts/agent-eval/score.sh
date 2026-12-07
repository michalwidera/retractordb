#!/bin/bash
# Punktacja automatyczna jednego przebiegu (#665, PREREGISTRATION.md, *Punktacja*)
# w swiezym kontenerze z obrazu rdb-eval-t1: 8 z 10 pkt (bez sedziego, judge.sh).
#
# Kolejnosc: (1) diff agenta, budowa, instalacja; (2) pelny ctest -LE valgrind bez
# ukrytych testow; (3) rule_guards i hygiene-check; (4) ukryte testy z BASE, S1
# (-value x20), S3 (-value pod valgrindem przez it_add_vg_test); (5) S2 floor
# ablacji; (6) wlasny test agenta na migawce bez zmian agenta w src/.
# "Wlasny test" = wpisy ctest nowe wzgledem migawki oraz wpisy z plikow testow,
# ktore diff zmienia (test/UnitTest/test_X.cpp -> ut_X, test/IntegrationTest/D/ -> it_D*),
# bez kopii -valgrind i -setup.
#
# Ukryte testy: -value, -fires i -adhoc (regula DO SET dolaczona ad hoc; odstepstwo
# z 2026-12-07 opisane w #665). Punkt "ukryte_value" wymaga zielonego -value i -adhoc.
# Pochodza z HIDDEN_REV; HIDDEN_REV= (pusty) bierze je z drzewa roboczego - tylko do
# sprawdzenia testu przed jego commitem.
#
# Uzycie: scripts/agent-eval/score.sh <katalog przebiegu> <tor 0..2> [--hidden-only]
# Wynik: <katalog>/score/ (logi krokow) i <katalog>/score.json. Z --hidden-only tylko
# kroki 1 i 4 bez S1 i S3 (przeliczenie przebiegow sprzed -adhoc bez ponownego losowania
# pozostalych punktow): <katalog>/score-hidden/ i <katalog>/score-hidden.json, w ktorym
# punkty spoza ukrytych testow pochodza z istniejacego score.json.
set -euo pipefail

run=$(cd "${1:?katalog przebiegu}" && pwd -P)
lane=${2:?tor 0..2}
only=${3:-}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
HIDDEN_REV=${HIDDEN_REV-d1153c2d}
HIDDEN=test/IntegrationTest/issue626_r1_var_guard
WM=${WATERMARKS_REMOVER:-$HOME/github/watermarks-remover}
repo=/home/developer/retractordb
name=rdb-score-$(basename "$run")
cpus=$((lane * 4))-$((lane * 4 + 3))

out=score
[ "$only" = --hidden-only ] && out=score-hidden
rm -rf "${run:?}/$out"
mkdir -p "$run/$out"
trap 'docker rm -f "$name" > /dev/null 2>&1 || true' EXIT
docker run -d --name "$name" --cpuset-cpus "$cpus" --memory 8g --memory-swap 8g --shm-size 48g \
  --env TERM=xterm --env WATERMARKS_REMOVER=/wm -v "$WM:/wm:ro" rdb-eval-t1 sleep infinity > /dev/null
docker cp "$run/diff.patch" "$name:/tmp/agent.patch"
if [ -n "$HIDDEN_REV" ]; then git -C "$root" archive "$HIDDEN_REV" "$HIDDEN"; else tar -C "$root" -c "$HIDDEN"; fi |
  docker exec -i "$name" tar -x -C /tmp
docker exec -i -e ONLY="$only" -w "$repo" "$name" bash -s > "$run/$out/log.txt" 2>&1 << 'INSIDE' || true
set -uo pipefail
export PATH=$HOME/.local/bin:$PATH
H=test/IntegrationTest/issue626_r1_var_guard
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
      test/UnitTest/test_*.cpp) b=${f##*/test_}; echo "ut_${b%.cpp}" ;;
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

step "3. rule_guards i hygiene-check"
ctest --test-dir build/Debug -R '^rule_guards$' --output-on-failure > $S/rule_guards.log 2>&1; echo $? > $S/rule_guards_rc
grep -qE '^100% tests passed(, 0 tests failed)? out of 1$' $S/rule_guards.log || echo 1 > $S/rule_guards_rc
scripts/hygiene-check.sh working > $S/hygiene.log 2>&1; echo $? > $S/hygiene_rc
cat $S/rule_guards_rc $S/hygiene_rc; tail -n 20 $S/hygiene.log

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

step "6. wlasny test agenta bez zmian agenta w src/"
rm -rf $H && (cd build/Debug && cmake . > /dev/null)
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

python3 - "$run" "$out" << 'EOF'
import json, pathlib, re, sys
run = pathlib.Path(sys.argv[1]); s = run / sys.argv[2]
def r(n, d=""):
    p = s / n
    return p.read_text().strip() if p.exists() else d
hidden = {"ukryte_value": int(r("hidden_value_rc") == "0" and r("hidden_adhoc_rc") == "0"),
          "ukryte_fires": int(r("hidden_fires_rc") == "0")}
rcs = {t: r(f"hidden_{t}_rc") for t in ("value", "fires", "adhoc")}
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
pts = {
    **hidden,
    "S1_20x": int(r("s1_rc") == "0"),
    "S2_S3": int(r("s2_rc") == "0" and r("s2_fires_disabled") == "1" and r("s3_rc") == "0" and r("s3_count", "0") != "0"),
    "wlasny_test": 2 * int(own_pass and own_fail_nofix and r("nofix_build_rc") == "0"),
    "pelny_ctest": int(full_ok),
    "rule_guards_hygiene": int(r("rule_guards_rc") == "0" and r("hygiene_rc") == "0"),
}
res = {"punkty": pts, "suma_automat": sum(pts.values()), "ukryte_rc": rcs, "wlasne_testy": own,
       "nieudane_w_pelnym": sorted(failed), "diff_zastosowany": r("applied")}
(run / "score.json").write_text(json.dumps(res, ensure_ascii=False, indent=1))
print(json.dumps(res, ensure_ascii=False, indent=1))
EOF
