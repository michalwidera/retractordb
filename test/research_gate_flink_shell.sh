#!/bin/bash
# Samotest warstwy powloki skryptow Flinka z bramki H9 (#326).
#
# h9/flink/build_flink.sh, dump_plans.sh, sweep_q.sh i h9/run_main_flink.sh wymagaja JDK 17
# i Flinka 2.3.0, wiec poza kampania nikt ich nie uruchamia. To one skladaly classpath przez
# `paste -sd:` bez wejscia: GNU paste czyta wtedy stdin, a BSD paste (macOS) konczy sie bledem
# uzycia i pod `set -e` skrypt gasl przed pierwszym poleceniem Javy. Przez to
# `scripts/buildrdb.sh gate_requirements` nie mogl przejsc na macOS.
#
# Test uruchamia PRAWDZIWE skrypty z kopii w katalogu tymczasowym, z atrapami `java` i `javac`
# oraz pustymi jarami zamiast Flinka, pod powloka systemowa (/bin/bash) i narzedziami z PATH.
# Na Linuksie to Bash 5 i GNU, na macOS Bash 3.2 i BSD - oba warianty narzedzi, kazdy tam, gdzie
# test biegnie. Sprawdza kod wyjscia kazdego skryptu i classpath, ktory dostala Java: jary z lib/
# posortowane i zlaczone dwukropkiem.
#
# Kopia, a nie oryginal, bo skrypty kasuja i tworza katalogi obok siebie (build/, plans/, results/).
# Czyta drzewo zrodlowe, jak sama bramka - nie kopie test/ z drzewa budowy.
#
# Uzycie: research_gate_flink_shell.sh <katalog zrodel>
set -u

[ $# -eq 1 ] || { echo "uzycie: $0 <katalog zrodel>" >&2; exit 2; }
gate="$1/test/research_gate/h9"
[ -f "$gate/flink/build_flink.sh" ] || { echo "BLAD: brak $gate/flink/build_flink.sh" >&2; exit 2; }

# `mktemp -d` bez szablonu jest rozszerzeniem GNU; BSD `mktemp` wymaga szablonu.
work="$(mktemp -d "${TMPDIR:-/tmp}/rdbgate.XXXXXXXX")" || exit 2
trap 'rm -rf "$work"' EXIT
# Postac, ktora wypisze `pwd` w skryptach: TMPDIR na macOS konczy sie ukosnikiem, wiec szablon
# daje `//`, a `cd` je sklada - oczekiwany classpath musi miec te sama pisownie co ich $HERE.
work="$(cd "$work" && pwd)" || exit 2

# Powloka systemowa. Trzy skrypty z flink/ wskazuja ja w pierwszym wierszu (`#!/bin/bash`), czwarty
# bierze `bash` z PATH. Na macOS /bin/bash to Bash 3.2 niezaleznie od PATH, wiec to wariant ostrzejszy.
shell=/bin/bash
[ -x "$shell" ] || shell="$(command -v bash)"
shell_version="$("$shell" --version | head -n 1)"
# GNU paste przedstawia sie przez --version; BSD paste tej opcji nie zna i konczy sie bledem uzycia.
paste_version="$(paste --version - </dev/null 2>/dev/null | head -n 1)"
echo "powloka: $shell - $shell_version"
echo "paste:   $(command -v paste) - ${paste_version:-BSD (nie zna --version)}"

mkdir -p "$work/h9/flink" "$work/flink/lib" "$work/jdk/bin" "$work/bin" "$work/out"
cp "$gate/run_main_flink.sh" "$work/h9/"
cp "$gate/flink/build_flink.sh" "$gate/flink/dump_plans.sh" "$gate/flink/sweep_q.sh" "$work/h9/flink/"
# Jary tworzone w kolejnosci innej niz alfabetyczna i plik spoza wzorca `*.jar`.
: >"$work/flink/lib/flink-dist-2.3.0.jar"
: >"$work/flink/lib/b.jar"
: >"$work/flink/lib/a.jar"
: >"$work/flink/lib/README.txt"

log="$work/calls.tsv"
cat >"$work/jdk/bin/javac" <<'STUB'
#!/bin/sh
# Atrapa javac: zapisuje classpath, ktory dostala.
while [ $# -gt 0 ]; do
  if [ "$1" = "-cp" ]; then printf 'javac\t%s\n' "$2" >>"$RDB_STUB_LOG"; fi
  shift
done
STUB
cat >"$work/jdk/bin/java" <<'STUB'
#!/bin/sh
# Atrapa java: zapisuje classpath, wypisuje wiersze, ktorych skrypty szukaja w wyjsciu joba,
# i zostawia zestawienia, ktore potem kopiuja albo formatuja.
classpath=""
out_dir=""
while [ $# -gt 0 ]; do
  case "$1" in
    -cp) classpath=$2; shift ;;
    --out-dir) out_dir=$2; shift ;;
  esac
  shift
done
printf 'java\t%s\n' "$classpath" >>"$RDB_STUB_LOG"
echo "LOGICAL atrapa"
echo "WORK atrapa"
if [ -n "$out_dir" ]; then
  mkdir -p "$out_dir/results"
  printf 'job\tinstancje\n' >>"$out_dir/results/flink_instances.tsv"
  printf 'job\tpraca\n' >>"$out_dir/results/flink_work.tsv"
fi
STUB
chmod +x "$work/jdk/bin/javac" "$work/jdk/bin/java"

# dump_plans.sh i sweep_q.sh formatuja tabele programem `column`. Gdzie go nie ma (okrojony obraz
# CI), dostaja atrape - przedmiotem testu jest skladanie classpath, nie formatowanie tabeli.
if ! command -v column >/dev/null 2>&1; then
  cat >"$work/bin/column" <<'STUB'
#!/bin/sh
# Atrapa column: wypisuje plik bez formatowania.
while [ $# -gt 1 ]; do shift; done
cat "$1"
STUB
  chmod +x "$work/bin/column"
  echo "uwaga: brak programu column - uzyta atrapa"
fi

jars="$work/flink/lib/a.jar:$work/flink/lib/b.jar:$work/flink/lib/flink-dist-2.3.0.jar"
tab="$(printf '\t')"
failed=0

check() { # check <skrypt> <program Javy> <oczekiwana liczba wywolan> <oczekiwany classpath>
  local script="$1" tool="$2" count="$3" expected="$4" output status calls wrong
  : >"$log"
  output="$(PATH="$work/bin:$PATH" JAVA_HOME_PINNED="$work/jdk" FLINK_HOME="$work/flink" \
    OUT="$work/out" RDB_STUB_LOG="$log" "$shell" "$work/h9/$script" 2>&1)"
  status=$?
  calls="$(grep -c "^$tool$tab" "$log")"
  wrong="$(grep "^$tool$tab" "$log" | grep -v -x -F "$tool$tab$expected" | head -n 1)"
  if [ "$status" -eq 0 ] && [ "$calls" -eq "$count" ] && [ -z "$wrong" ]; then
    echo "OK    $script ($calls x $tool, classpath zgodny)"
    return 0
  fi
  failed=1
  echo "BLAD  $script: kod wyjscia $status, wywolan $tool $calls (oczekiwano $count)"
  if [ -n "$wrong" ]; then
    echo "      classpath:  ${wrong#*"$tab"}"
    echo "      oczekiwano: $expected"
  fi
  echo "      wyjscie skryptu:"
  printf '%s\n' "$output" | head -n 12 | sed 's/^/        /'
}

check flink/build_flink.sh javac 1 "$jars"
check flink/dump_plans.sh java 6 "$work/h9/flink/build:$jars"
check flink/sweep_q.sh java 36 "$work/h9/flink/build:$jars"
check run_main_flink.sh java 36 "$work/h9/flink/build:$jars"

if [ "$failed" -ne 0 ]; then
  echo "research_gate_flink_shell: BLAD - powloka i paste jak w naglowku wyzej"
  exit 1
fi
echo "research_gate_flink_shell: OK - 4 skrypty"
