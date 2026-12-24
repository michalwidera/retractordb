#!/bin/bash
# shellcheck source-path=SCRIPTDIR
#
# Lokalne odtworzenie jobow CircleCI w kontenerze dockerowym.
#
# Po co: joby `-mydocker` z .circleci/config.yml biegna na obrazie
# micwide/buildenv-retractordb w executorze `large` (4 vCPU / 8 GiB). Maszyna
# deweloperska ma wielokrotnie wiecej rdzeni i inny obraz systemu, wiec awaria
# zalezna od rownoleglosci, pamieci albo wersji pakietow nie odtwarza sie tu z
# definicji. Ten skrypt stawia te sama konfiguracje i wykonuje te same kroki, co
# wybrany job - zeby czerwony CI dalo sie zbadac bez pushowania kolejnych
# commitow "a moze teraz".
#
# Nie kazdy profil biegnie na obrazie projektu: `make-build` odwzorowuje job na
# czystej Ubuntu, ktory toolchain stawia sam. Obraz, uzytkownik, katalog roboczy
# i narzedzie budowy sa wiec wlasnosciami profilu - patrz sekcja nizej.
#
# ZRODLEM PRAWDY POZOSTAJE .circleci/config.yml. Kazdy profil nizej jest recznym
# odwzorowaniem jednego joba; rozjazd (instancja bez profilu, kroki, flagi,
# ctest, srodowisko, artefakty) oblewa test ci_mirror_guard
# (test/ci_mirror_guard.py).
#
# Uruchamiac z dowolnego katalogu; drzewo zrodlowe wynika ze sciezki skryptu.

set -o errexit
set -o nounset
set -o pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)

if [ ! -f "$repo_root/CMakeLists.txt" ] || [ ! -d "$repo_root/src" ]; then
    echo "Nie jest to drzewo zrodlowe RetractorDB: $repo_root" >&2
    exit 1
fi

# ── Profile ──────────────────────────────────────────────────────────────────
#
# Kolumny: nazwa | job w config.yml | build_type | opis.
# `gate` jest w tej liscie, ale poza domyslnym uzyciem: to najdrozszy job
# przebiegu nocnego (budowa czterech profili ablacji H9 + kampania 2 x 10010
# planow), liczony w dziesiatkach minut.
profile_names=(commit nightly-debug nightly-sanitize release make-build ablation-all-off ablation-probe-on gate)

profile_job() {
    case "$1" in
        commit)            echo "build-debug-ninja-mydocker (workflow: commit)" ;;
        nightly-debug)     echo "build-debug-ninja-mydocker (L1 manual-nightly-full, Valgrind)" ;;
        nightly-sanitize)  echo "build-debug-sanitize-mydocker (L1 manual-nightly-full, ASan/UBSan)" ;;
        release)           echo "build-release-ninja-mydocker (L1 manual-nightly-full)" ;;
        make-build)        echo "build-release (workflow: manual-make-build)" ;;
        ablation-all-off)  echo "build-release-ablation / ablation-all-off (L2)" ;;
        ablation-probe-on) echo "build-release-ablation / ablation-probe-on (L2)" ;;
        gate)              echo "research-gate (L2 manual-nightly-full)" ;;
    esac
}

profile_build_type() {
    case "$1" in
        commit|nightly-debug|nightly-sanitize) echo "Debug" ;;
        *)      echo "Release" ;;
    esac
}

profile_desc() {
    case "$1" in
        commit)            echo "Debug + testy bez Valgrinda - to, co idzie po commicie" ;;
        nightly-debug)     echo "Debug + zwykle testy i Valgrind w manual-nightly-full" ;;
        nightly-sanitize)  echo "Debug z ASan/UBSan + zwykle testy i kontrola raportow sanitizerow" ;;
        release)           echo "Release + zwykle testy bez Valgrinda" ;;
        make-build)        echo "Release na czystej Ubuntu: stockowy toolchain, make, pakietowanie" ;;
        ablation-all-off)  echo "Release z piecioma RDB_OPT_* = OFF + zwykle testy" ;;
        ablation-probe-on) echo "Release z RDB_BENCH_PROBE=ON + zwykle testy" ;;
        gate)              echo "bramka badawcza H9/H10 w trybie strict (dlugi przebieg)" ;;
    esac
}

# Obraz, uzytkownik, katalog roboczy i narzedzie budowy ida za executorem joba, a
# nie za skryptem: `make-build` odwzorowuje jedyny job z tej listy, ktory NIE
# biegnie na obrazie projektu. Tam toolchainu nie ma wcale - stawia go dopiero
# krok `prep-env-ci` - i wlasnie ta roznica ma byc sprawdzana, bo to na niej
# 2026-09-20 wyszedl brak graphviza, ktorego zaden profil na obrazie projektu
# zobaczyc nie mogl.
#
# Joba `build-ARM` z tego samego workflow NIE odwzorowujemy. Biegnie na
# executorze `machine` arm64, a uruchomienie go tutaj znaczyloby emulacje qemu
# na x86: wolna i niewierna akurat w tym, co ten job sprawdza (zachowanie na
# innej architekturze). Luka jest swiadoma - po zmianie w `manual-make-build`
# job ARM nadal trzeba sprawdzic przebiegiem CI.
#
# Joba `build-debug-macos` (workflow `manual-macos`) tez NIE odwzorowujemy:
# biegnie na executorze macOS (Apple silicon), ktorego obrazu nie da sie
# uruchomic w Dockerze na Linuksie. Zmiane w tym jobie sprawdza dopiero
# przebieg CI albo `scripts/macos-build.sh` na Macu.
profile_image() {
    case "$1" in
        make-build) echo "$stock_image" ;;
        *)          echo "$default_image" ;;
    esac
}

profile_user() {
    case "$1" in
        make-build) echo "circleci" ;;
        *)          echo "developer" ;;
    esac
}

# `working_directory: ~/retractordb` z config.yml rozwiniete dla uzytkownika
# obrazu - job 1222 podaje /home/developer/retractordb.
profile_work_dir() {
    case "$1" in
        make-build) echo "/home/circleci/retractordb" ;;
        *)          echo "/home/developer/retractordb" ;;
    esac
}

profile_build_tool() {
    case "$1" in
        make-build) echo "make" ;;
        *)          echo "ninja" ;;
    esac
}

show_list() {
    echo "Profile (odwzorowania jobow z .circleci/config.yml):"
    local p
    for p in "${profile_names[@]}"; do
        printf '  %-18s %-52s %s\n' "$p" "$(profile_job "$p")" "$(profile_desc "$p")"
    done
}

show_help() {
    echo "Uzycie: $0 [--profile <nazwa>] [opcje]"
    echo ""
    show_list
    echo ""
    echo "Opcje:"
    echo "  --profile <nazwa>  Profil do uruchomienia (domyslnie: commit)"
    echo "  --list             Wypisz profile i zakoncz"
    echo "  --out-dir <kat>    Katalog na wyniki testow (domyslnie: build/test-ci)"
    echo "  --image <obraz>    Obraz dockerowy (domyslnie: zalezny od profilu -"
    echo "                     $default_image, a dla make-build $stock_image)"
    echo "  --cpus <n>         Limit CPU kontenera (domyslnie: $default_cpus - jak resource_class: large)"
    echo "  --memory <rozmiar> Limit RAM kontenera (domyslnie: $default_memory - jak resource_class: large)"
    echo "  --shm-size <r>     Rozmiar /dev/shm (domyslnie: $default_shm_size - zmierzone w CircleCI)"
    echo "  --ctest-jobs <n>   Rownoleglosc ctest (domyslnie: $default_ctest_jobs - nproc zmierzone w CircleCI;"
    echo "                     nightly-sanitize: 4, jak jego job)"
    echo "  --pull             Wymus pobranie obrazu przed uruchomieniem"
    echo "  --keep             Nie usuwaj kontenera po zakonczeniu (do grzebania recznie)"
    echo "  --reuse-build      Zachowaj katalog build/ miedzy przebiegami (szybko, ale NIE jak CI)"
    echo "  --reset-build      Skasuj zachowany katalog build/ tego profilu i zbuduj od zera"
    echo "  --ccache-volume <nazwa>"
    echo "                     Cache ccache w nazwanym wolumenie dockera - jak cache CircleCI"
    echo "                     odtworzony z poprzedniego joba (domyslnie: pusty, jak pierwszy job galezi)"
}

# ── Domyslne parametry ───────────────────────────────────────────────────────
#
# Obraz i limity ida za executorem `debian-mydocker` z `resource_class: large`
# (4 vCPU / 8 GiB). --memory-swap zrownany z --memory: bez tego docker daje
# kontenerowi tyle samo swapu co RAM-u, wiec przekroczenie budzetu objawia sie
# spowolnieniem zamiast zabiciem procesu - a w CI zabija.
default_image="micwide/buildenv-retractordb:latest"
# Executor `ubuntu-docker` z config.yml. Tag `current` jak tam: obraz ma dostawac
# te same aktualizacje bezpieczenstwa, co w CI.
stock_image="cimg/base:current"
default_cpus="4"
default_memory="8g"
# /dev/shm: 48 GiB, zmierzone krokiem `Test resources` w jobie CircleCI 1222
# (2026-10-24, executor `large`: size=50331648k). Wczesniejsze zalozenie 64 MiB
# (domyslna wartosc dockera) bylo bledne: ctest -j $(nproc) w samym starcie
# przebiegu zajmuje do ~63 MiB (kazdy serwer ~5,1 MiB), wiec profil dawal
# kilkadziesiat odmow, ktorych CI nie ma. Wielkosc jest istotna, bo silnik trzyma
# tam segment magistrali i kolejki odpowiedzi (src/retractor/lib/shmBudget.hpp);
# praktyczny limit i tak wyznacza --memory, bo strony tmpfs obciazaja cgroup.
default_shm_size="48g"
# ctest -j: krok testow w config.yml bierze `$(nproc)`, a `nproc` w kontenerze
# podaje rdzenie HOSTA, nie przydzial cgroup. W CircleCI to 36 (job 1222, ten sam
# executor `large`), lokalnie tyle, ile ma maszyna - wiec liczba idzie tu wprost,
# zeby przesubskrypcja 4 vCPU byla taka sama jak w CI.
default_ctest_jobs="36"
# Wyjatek: job build-debug-sanitize-mydocker podaje run-test `ctest_jobs: "4"`.
# Pod ASan przy -j 36 na 4 vCPU padalo piec testow z limitem czasu albo
# asercja czasowa, przy -j 4 jeden, a przebieg trwal tyle samo (2026-11-28).
profile_ctest_jobs() {
    case "$1" in
        nightly-sanitize) echo "4" ;;
        *)                echo "$default_ctest_jobs" ;;
    esac
}

profile="commit"
image=""
cpus="$default_cpus"
memory="$default_memory"
shm_size="$default_shm_size"
ctest_jobs=""
out_dir="$repo_root/build/test-ci"
keep_container=0
force_pull=0
reuse_build=0
reset_build=0
ccache_volume=""

while [ $# -gt 0 ]; do
    case "$1" in
        --profile)  profile="${2:?--profile wymaga nazwy}"; shift 2 ;;
        --out-dir)  out_dir="${2:?--out-dir wymaga sciezki}"; shift 2 ;;
        --image)    image="${2:?--image wymaga nazwy obrazu}"; shift 2 ;;
        --cpus)     cpus="${2:?--cpus wymaga liczby}"; shift 2 ;;
        --memory)   memory="${2:?--memory wymaga rozmiaru}"; shift 2 ;;
        --shm-size) shm_size="${2:?--shm-size wymaga rozmiaru}"; shift 2 ;;
        --ctest-jobs) ctest_jobs="${2:?--ctest-jobs wymaga liczby}"; shift 2 ;;
        --pull)        force_pull=1; shift ;;
        --keep)        keep_container=1; shift ;;
        --reuse-build) reuse_build=1; shift ;;
        --reset-build) reset_build=1; reuse_build=1; shift ;;
        --ccache-volume) ccache_volume="${2:?--ccache-volume wymaga nazwy wolumenu}"; shift 2 ;;
        --list)     show_list; exit 0 ;;
        -h|--help)  show_help; exit 0 ;;
        *)
            echo "Nieznana opcja: $1" >&2
            echo "" >&2
            show_help >&2
            exit 1
            ;;
    esac
done

if ! printf '%s\n' "${profile_names[@]}" | grep -qx -- "$profile"; then
    echo "Nieznany profil: $profile" >&2
    echo "" >&2
    show_list >&2
    exit 1
fi

ctest_jobs="${ctest_jobs:-$(profile_ctest_jobs "$profile")}"
build_type="$(profile_build_type "$profile")"
build_tool="$(profile_build_tool "$profile")"
container_user="$(profile_user "$profile")"
work_dir="$(profile_work_dir "$profile")"
# Pusty `image` znaczy "bez --image", wiec obraz bierze sie z profilu.
image="${image:-$(profile_image "$profile")}"

# ── Wykrycie dzialajacego dockera ────────────────────────────────────────────
#
# Trzy osobne warunki z trzema osobnymi komunikatami, bo trzy rozne naprawy:
# brak klienta, zatrzymany demon, brak obrazu. Zaden nie ma sciezki zapasowej -
# build lokalny NIE jest odpowiedzia na "sprawdz to tak jak CI".
if ! command -v docker > /dev/null 2>&1; then
    echo "Blad: nie znaleziono polecenia 'docker'." >&2
    echo "Ten cel z zalozenia buduje w kontenerze takim jak CI; bez dockera nie ma czego uruchomic." >&2
    exit 1
fi

if ! docker info > /dev/null 2>&1; then
    echo "Blad: klient docker jest, ale demon nie odpowiada." >&2
    echo "Uruchom usluge dockera (Docker Desktop albo 'sudo systemctl start docker') i powtorz." >&2
    exit 1
fi

if [ "$force_pull" -eq 1 ]; then
    echo "-- Pobieram obraz $image"
    docker pull "$image"
elif ! docker image inspect "$image" > /dev/null 2>&1; then
    echo "-- Obrazu $image nie ma lokalnie, pobieram"
    if ! docker pull "$image"; then
        echo "Blad: nie udalo sie pobrac obrazu $image." >&2
        echo "Obraz buduje sie z docker/ci/Dockerfile (instrukcja na koncu tamtego pliku)." >&2
        exit 1
    fi
fi

# ── Kontener ─────────────────────────────────────────────────────────────────
container="rdb-test-ci-${profile}-$$"

# Domyslnie BEZ wolumenu na ccache, czyli z pustym cache - jak pierwszy job
# galezi bez cache mastera i jak joby, ktore cache nie przenosza (ablacja,
# bramka). Joby build-*-ninja-mydocker odtwarzaja go od 2026-10-25 z cache
# CircleCI (ccache-restore w config.yml); --ccache-volume odwzorowuje to
# wolumenem, ktory przechodzi z przebiegu na przebieg. To nadal nie jest cache
# CI: ten zalezy od tego, co zapisal ostatni job galezi.

# --reuse-build: katalog build/ w nazwanym wolumenie, osobnym dla kazdego
# profilu. Osobnym, bo profile roznia sie konfiguracja tego samego katalogu -
# `release` i `ablation-all-off` pisza oba do build/Release, ale z innymi
# RDB_OPT_*, i jeden wolumen dawalby drzewo skonfigurowane pod poprzedni
# przebieg.
#
# To jest ODSTEPSTWO od CI, ktore zawsze buduje z czystego checkoutu, i jego
# cena jest realna: zachowany katalog niesie CMakeCache, obiekty plikow, ktore
# w miedzyczasie zniknely, i skopiowane katalogi testow. Awaria widoczna
# wylacznie przy budowie od zera tu nie wyjdzie. Do sprawdzenia "czy przejdzie
# na CI" przed pushem - tak; jako dowod przed zgloszeniem czegokolwiek - nie.
build_volume="rdb-test-ci-build-${profile}"
# CI i CIRCLECI jak w kroku `Preparing environment variables` joba CircleCI,
# TERM jak w kroku `Test resources` joba 1224.
run_opts=(--cpus "$cpus" --memory "$memory" --memory-swap "$memory" --shm-size "$shm_size"
    --env CI=true --env CIRCLECI=true --env TERM=xterm)
# `environment` executora debian-mydocker; make-build biegnie na ubuntu-docker.
if [ "$profile" != "make-build" ]; then
    run_opts+=(--env RDB_MOLD_THREADS=1)
fi
if [ -n "$ccache_volume" ]; then
    run_opts+=(--volume "$ccache_volume:/home/$container_user/.cache/ccache")
fi
if [ "$reuse_build" -eq 1 ]; then
    if [ "$reset_build" -eq 1 ]; then
        echo "-- Kasuje zachowany katalog build/ profilu $profile"
        docker volume rm "$build_volume" > /dev/null 2>&1 || true
    fi
    run_opts+=(--volume "$build_volume:$work_dir/build")
fi

cleanup() {
    if [ "$keep_container" -eq 1 ]; then
        echo "-- Kontener zostawiony: docker exec -it $container bash"
    else
        docker rm --force "$container" > /dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

echo "== test-ci: profil $profile"
echo "   job CI:  $(profile_job "$profile")"
echo "   obraz:   $image"
echo "   zasoby:  --cpus $cpus --memory $memory --shm-size $shm_size, ctest -j $ctest_jobs"
echo "   wyniki:  $out_dir/$profile"
if [ "$reuse_build" -eq 1 ]; then
    echo "   build:   wolumen $build_volume - przebudowa inkrementalna, NIE jak czysty checkout CI"
fi
if [ -n "$ccache_volume" ]; then
    echo "   ccache:  wolumen $ccache_volume - cache z poprzednich przebiegow"
fi

docker run --detach --name "$container" "${run_opts[@]}" \
    --workdir "$(dirname "$work_dir")" \
    "$image" sleep infinity > /dev/null

# Punkt montowania wolumenu docker tworzy jako katalog roota, razem z brakujacym
# katalogiem nadrzednym - bez tego rozpakowanie drzewa przez uzytkownika
# kontenera konczy sie odmowa dostepu.
if [ "$reuse_build" -eq 1 ]; then
    docker exec --user root "$container" chown "$container_user:$container_user" "$work_dir" "$work_dir/build"
fi
if [ -n "$ccache_volume" ]; then
    docker exec --user root "$container" chown "$container_user:$container_user" \
        "/home/$container_user/.cache" "/home/$container_user/.cache/ccache"
fi

# Testowana tresc: pliki sledzone + niesledzone nieignorowane, czyli drzewo
# roboczne tak, jakby zmiany byly zacommitowane. Ignorowane katalogi (build/,
# coverage/) nie jada - kontener ma budowac od zera, jak checkout w CI.
# --ignore-failed-read: `git ls-files -c` wypisuje takze pliki skasowane w
# drzewie roboczym, a tar nie ma ich juz czego przeczytac.
echo "-- Kopiuje drzewo robocze do kontenera"
docker exec "$container" mkdir -p "$work_dir"
(cd "$repo_root" && git ls-files -co --exclude-standard -z \
    | tar --null --files-from - --ignore-failed-read --create --file -) \
    | docker exec --interactive "$container" tar --extract --file - --directory "$work_dir"
# Checkout w CI ma repozytorium git. Bez niego claude_hooks-selftest pada, bo
# pre-handoff.py pyta gita o zmienione pliki.
docker exec --workdir "$work_dir" "$container" bash -c 'git init --quiet && git add --all &&
    git -c user.name=test-ci -c user.email=test-ci@localhost commit --quiet --message "test-ci"'

# ── Kroki wewnatrz kontenera ─────────────────────────────────────────────────
#
# Heredoc w apostrofach: tresc idzie do kontenera doslownie, parametry przez
# argumenty pozycyjne. Kroki odpowiadaja komendom conan-install / conan-build /
# run-test z config.yml.
rc=0
docker exec --interactive "$container" bash -s -- \
    "$profile" "$build_type" "$work_dir" "$build_tool" "$ctest_jobs" << 'INSIDE' || rc=$?
set -o errexit
set -o nounset
set -o pipefail

profile="$1"
build_type="$2"
work_dir="$3"
build_tool="$4"
ctest_jobs="$5"
# Odpowiednik parametru `ctest_args` z run-test; ustawia go tylko profil
# nightly-sanitize.
ctest_args=""

cd "$work_dir"

# Obraz projektu trzyma conana i cmake w ~/.venv (docker/ci/Dockerfile), a
# ~/.bashrc nie jest czytany przez powloke nieinteraktywna. Na czystym obrazie
# tego venva jeszcze nie ma - powstaje dopiero w kroku toolchain, dokladnie jak
# w CI, gdzie `prep-env-ci` dopisuje aktywacje do $BASH_ENV. Stad aktywacja
# warunkowa i powtarzana po tamtym kroku, zamiast jednego wolania na starcie.
activate_venv() {
    if [ -f "$HOME/.venv/bin/activate" ]; then
        # shellcheck disable=SC1091
        . "$HOME/.venv/bin/activate"
    fi
}
activate_venv
export PATH="$HOME/.local/bin:$PATH"
step() { echo; echo "== $*"; }

# Odpowiednik `prep-env-ci`: minimalny toolchain, w ktorym graphviz jest
# OPCJONALNY (scripts/buildrdb/toolmatrix.sh). Tego kroku nie ma zaden profil na
# obrazie projektu i to on odroznia ten profil od `release`.
prep_env_ci() {
    step "Install build toolchain (minimal, CI only)"
    scripts/buildrdb.sh toolchain_required conan
    activate_venv

    step "Validate installed toolchain"
    scripts/buildrdb.sh validate
}

# Odpowiednik `prep-env` z `use_ninja: true`, ktory wola kazdy job na obrazie
# projektu: pelny toolchain (moze podniesc pip i przypiety cmake w ~/.venv),
# walidacja i generator Ninja w profilu conana. stdin z /dev/null, bo stdin tej
# powloki to heredoc ze skryptem - apt albo sudo zjadlyby jego reszte. Bez
# ponownego activate_venv: venv obrazu jest juz aktywny, a drugie `activate`
# przywraca PATH sprzed pierwszego, czyli gubi ~/.local/bin.
prep_env() {
    step "Install toolchain (C++23 verified)"
    scripts/buildrdb.sh toolchain conan < /dev/null

    step "Validate installed toolchain"
    scripts/buildrdb.sh validate

    step "Configure Ninja generator"
    scripts/buildrdb.sh ninja
}

conan_install() {
    step "Conan install (project dependencies)"
    conan source .
    conan install . -s build_type="$build_type" --build missing
}

conan_build() {
    step "Conan build ($build_tool)"
    conan build . -s build_type="$build_type" --build missing
    (cd "build/$build_type" && "$build_tool" install)
}

# Odpowiednik `ccache-save` bez samego save_cache (cache trwa tu w wolumenie
# --ccache-volume albo znika z kontenerem).
ccache_save() {
    step "Trim ccache to entries used by this job"
    ccache --evict-older-than 7200s
    ccache --show-stats
}

smoke_test() {
    step "Smoke test"
    (cd "build/$build_type" && "$build_tool" showelf)
    xretractor -h
    xqry -h
    xtrdb -h
}

# Odpowiednik `run-package`. Jedyny odwzorowany job, ktory pakietuje - stad krok
# tylko w tym profilu.
package() {
    step "Package"
    (cd "build/$build_type" && "$build_tool" packages)
}

# ctest z `-j $ctest_jobs` - wartosc, ktora `$(nproc)` z config.yml daje w CI
# (patrz default_ctest_jobs). Pod terminalem z `script`, bo krok CircleCI ma pty:
# ctest koloruje tam wyjscie, a dzieci widza terminal na stdin (klasa awarii
# z zablakanym bajtem, it_tty_keystroke_immunity). stdin z /dev/null z tego
# samego powodu co w prep_env. Kod wyjscia wraca po zebraniu raportu.
run_tests() {
    # Odpowiednik kroku `Test resources` z config.yml.
    step "Test resources"
    echo "nproc=$(nproc) ctest_jobs=$ctest_jobs"
    df -k /dev/shm || true
    grep ' /dev/shm ' /proc/mounts || true
    cat /sys/fs/cgroup/cpu.max /sys/fs/cgroup/memory.max 2> /dev/null || true
    # Pod `script`, czyli tak, jak terminal widzi ctest nizej.
    script -qefc 't0=no; t1=no; [ -t 0 ] && t0=yes; [ -t 1 ] && t1=yes
        echo "TERM=${TERM-unset} stdin_tty=$t0 stdout_tty=$t1"' /dev/null < /dev/null

    step "Integration & Unit test"
    local rc=0
    (cd "build/$build_type/test" && script -qefc \
        "ctest -j $ctest_jobs -V -LE 'valgrind|api' $ctest_args --output-junit test_results.xml" /dev/null < /dev/null) || rc=$?
    python3 scripts/collect-test-failures.py "build/$build_type" --ctest-status "$rc"

    # Odpowiednik kroku `API client tests` z config.yml (testy api poza glownym ctest).
    # W CI `when: always` - krok biegnie takze po czerwonych testach; zwracamy pierwszy
    # niezerowy kod, jak job, ktory pada na pierwszym czerwonym kroku.
    step "API client tests"
    local api_rc=0
    cmake --build "build/$build_type" --target test-api || api_rc=$?
    if [ "$rc" -ne 0 ]; then
        return "$rc"
    fi
    return "$api_rc"
}

# Osobny przebieg pamieciowy tylko dla Debug w manual-nightly-full.
run_valgrind() {
    step "Valgrind (manual-nightly-full, Debug)"
    local rc=0
    mkdir -p build/Debug/test/valgrind-results
    (cd build/Debug/test && script -qefc \
        "ctest -j 4 -V -L valgrind --output-junit valgrind-results/test_results.xml" /dev/null < /dev/null) || rc=$?
    python3 scripts/collect-test-failures.py build/Debug --ctest-status "$rc"
    return "$rc"
}

# Konfiguracja wariantu ablacyjnego: przelaczniki wprost, jak w jobie
# build-release-ablation. `--parallel 4` zamiast domyslnej rownoleglosci ninja
# (nproc+2) z tego samego powodu co w CI: jedna jednostka kompilacji tego
# drzewa siega ~1 GiB RSS, a kontener ma 8 GiB.
ablation_build() {
    local dedup="$1" share="$2" commutative="$3" factor="$4" simplify="$5" probe="$6"
    step "Configure ablation variant"
    cmake \
        -S . \
        -B build/Release \
        -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$PWD/build/Release/generators/conan_toolchain.cmake" \
        -DRDB_OPT_DEDUP_SUBSTRATES="$dedup" \
        -DRDB_OPT_SHARE_EQUIVALENT_SELECTS="$share" \
        -DRDB_OPT_COMMUTATIVE_ADD="$commutative" \
        -DRDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES="$factor" \
        -DRDB_OPT_SIMPLIFY_EXPRESSIONS="$simplify" \
        -DRDB_BENCH_PROBE="$probe"

    step "Build and install ablation variant"
    cmake --build build/Release --parallel 4
    (cd build/Release && ninja -j 4 install)

    step "Verify compiled switches match the requested profile"
    local actual expected
    actual="$(xretractor --build-info)"
    expected="$(printf '%s\n' \
        "RDB_OPT_DEDUP_SUBSTRATES=$dedup" \
        "RDB_OPT_SHARE_EQUIVALENT_SELECTS=$share" \
        "RDB_OPT_COMMUTATIVE_ADD=$commutative" \
        "RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES=$factor" \
        "RDB_BENCH_PROBE=$probe" \
        "RDB_OPT_SIMPLIFY_EXPRESSIONS=$simplify")"
    printf '%s\n' "$actual"
    if [ "$actual" != "$expected" ]; then
        echo "Error: built binary does not report the requested optimizer configuration." >&2
        printf 'expected:\n%s\n' "$expected" >&2
        exit 1
    fi
}

# Odpowiednik joba build-debug-sanitize-mydocker: konfiguracja z RDB_SANITIZE
# wprost (jak ablation_build), budowa z `--parallel 4`, potem zwykle testy.
sanitize_build() {
    step "Configure Debug tree with ASan/UBSan"
    cmake \
        -S . \
        -B build/Debug \
        -G Ninja \
        -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_TOOLCHAIN_FILE="$PWD/build/Debug/generators/conan_toolchain.cmake" \
        -DRDB_SANITIZE=address,undefined

    step "Build and install sanitizer variant"
    cmake --build build/Debug --parallel 4
    (cd build/Debug && ninja -j 4 install)
    # rm przed mkdir: z --reuse-build katalog przezywa poprzedni bieg, a stary
    # raport zaczerwienilby nowy. W CI checkout jest zawsze czysty.
    rm -rf build/sanitizer-logs
    mkdir -p build/sanitizer-logs
}

# Odpowiednik kroku "Sanitizer reports": kazdy plik z log_path to raport ASan
# albo LSan, takze taki, ktory skrypt testu schowal przed ctest. UBSan pisze na
# stderr mimo log_path - jego trafienie wykrywa sam test (kod wyjscia 1).
sanitizer_reports() {
    step "Sanitizer reports (ASan/LSan)"
    if [ ! -d build/sanitizer-logs ]; then
        echo "brak katalogu build/sanitizer-logs - testy nie ruszyly"
        return 1
    fi
    if compgen -G 'build/sanitizer-logs/*' > /dev/null; then
        local f
        for f in build/sanitizer-logs/*; do echo "== $f"; head -n 60 "$f"; done
        return 1
    fi
    echo "brak raportow sanitizerow"
}

status=0
case "$profile" in
    commit|nightly-debug|release)
        prep_env
        conan_install
        conan_build
        ccache_save
        smoke_test
        run_tests || status=$?
        if [ "$status" -eq 0 ] && [ "$profile" = "nightly-debug" ]; then
            run_valgrind || status=$?
        fi
        ;;
    nightly-sanitize)
        # `environment:` joba w config.yml - obowiazuje od pierwszego kroku.
        export ASAN_OPTIONS="log_path=$work_dir/build/sanitizer-logs/asan"
        export UBSAN_OPTIONS="print_stacktrace=1"
        # `ctest_args` joba: wykluczenie decyzja czlowieka (#652): cpack na
        # binariach ASan przekracza limit czasu it_packaging.
        ctest_args="-E '^it_packaging\$'"
        prep_env
        conan_install
        sanitize_build
        smoke_test
        run_tests || status=$?
        # W CI `when: always` - krok biegnie takze po czerwonych testach.
        sanitizer_reports || status=1
        ;;
    make-build)
        prep_env_ci
        conan_install
        conan_build
        smoke_test
        run_tests || status=$?
        # Po czerwonych testach `run-package` w CI sie nie wykona - krok pada i
        # job konczy sie na nim. Tutaj tak samo, inaczej profil pakietowalby
        # drzewo, ktorego CI by nie spakowal.
        if [ "$status" -eq 0 ]; then
            package
        fi
        ;;
    ablation-all-off)
        prep_env
        conan_install
        ablation_build OFF OFF OFF OFF OFF OFF
        smoke_test
        run_tests || status=$?
        ;;
    ablation-probe-on)
        prep_env
        conan_install
        ablation_build ON ON ON ON ON ON
        smoke_test
        run_tests || status=$?
        ;;
    gate)
        prep_env
        conan_install
        step "Configure Release tree (gate in strict mode)"
        cmake \
            -S . \
            -B build/Release \
            -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_TOOLCHAIN_FILE="$PWD/build/Release/generators/conan_toolchain.cmake" \
            -DRESEARCH_GATE_STRICT=ON
        step "Build H9 ablation profiles"
        K6_BUILD_JOBS=4 test/research_gate/h9/build_profiles.sh
        step "Research gate H9/H10"
        cmake --build build/Release --target test_gate --parallel 4
        ;;
    *)
        echo "test-ci: brak implementacji profilu $profile" >&2
        exit 2
        ;;
esac

exit "$status"
INSIDE

# ── Wyniki ───────────────────────────────────────────────────────────────────
#
# Odpowiednik store_test_results / store_artifacts: to, co w CI zostaje po
# nieudanym jobie, ma zostac i tutaj - kontener zaraz znika.
profile_out="$out_dir/$profile"
mkdir -p "$profile_out"

copy_out() {
    docker cp "$container:$1" "$profile_out/" > /dev/null 2>&1 || true
}

copy_out "$work_dir/build/$build_type/test/test_results.xml"
copy_out "$work_dir/build/$build_type/api-results"
if [ "$profile" = "nightly-debug" ]; then
    docker cp "$container:$work_dir/build/Debug/test/valgrind-results/test_results.xml" \
        "$profile_out/valgrind_results.xml" > /dev/null 2>&1 || true
fi
copy_out "$work_dir/build/$build_type/test-failure-report"
if [ "$profile" = "nightly-sanitize" ]; then
    copy_out "$work_dir/build/sanitizer-logs"
fi
if [ "$profile" = "gate" ]; then
    copy_out "$work_dir/build/Release/research-gate-work/gate-work"
    copy_out "$work_dir/build/gate-profiles-logs"
fi

echo
if [ "$rc" -eq 0 ]; then
    echo "== test-ci: profil $profile ZIELONY"
else
    echo "== test-ci: profil $profile CZERWONY (kod $rc)"
fi
echo "   wyniki: $profile_out"
exit "$rc"
