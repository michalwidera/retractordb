# shellcheck shell=bash

# Modul sprawdzac przez `shellcheck -x scripts/buildrdb.sh` (analiza calego
# programu). Osobno zglasza SC2154/SC2034 na zmiennych dzielonych przez
# zasieg dynamiczny -- to nie jest defekt, tylko brak kontekstu.
#
# Jak zainstalowac to, czego brakuje: instalatory pojedynczych narzedzi oraz
# hurtowa faza instalacji wolana z ensure_tools_for_option.

install_python_venv_support() {
    local py pyver pkg
    py=$(find_python3) || { echo "Error: python3 not found"; exit 1; }
    if ! "$py" -m venv --help >/dev/null 2>&1 || ! "$py" -c 'import ensurepip' >/dev/null 2>&1; then
        if [ "$(rdb_os)" = "macos" ]; then
            # Poza Debianem nie ma osobnego pakietu pythonX.Y-venv - venv jest
            # czescia pakietu `python` z Homebrew, wiec instalujemy jego.
            echo "-- Installing Homebrew python for venv support..."
            rdb_pkg_install python || { echo "Error: could not install a python with venv support"; exit 1; }
            return 0
        fi
        pyver=$(echo "$py" | grep -oE '[0-9]+\.[0-9]+' | head -n1)
        if [ -n "$pyver" ]; then
            pkg="python${pyver}-venv"
        else
            pkg="python3-venv"
        fi
        echo "-- Installing $pkg for venv support..."
        sudo apt-get -y install "$pkg"
    fi
}

# Istniejace ~/.venv na poczatek PATH, bez sieci i bez instalacji. Wolane przed
# wykrywaniem narzedzi (ensure_tools_for_option): krok CI biegnie w powloce
# nieinteraktywnej, przed aktywacja venv przez $BASH_ENV, wiec bez tego `cmake`
# z PATH to systemowy (trixie: 3.31), a cmake-pinned wychodzi brakujacy mimo
# przypietego cmake w ~/.venv obrazu CI - i kazdy job doinstalowywal go od nowa.
rdb_venv_on_path() {
    [ -x "$HOME/.venv/bin/python" ] || return 0
    case ":$PATH:" in
        ":$HOME/.venv/bin:"*) ;;
        *) export PATH="$HOME/.venv/bin:$PATH" ;;
    esac
}

ensure_venv() {
    local py
    py=$(find_python3) || { echo "Error: python3 not found"; exit 1; }
    install_python_venv_support
    if [ ! -d "$HOME/.venv" ]; then
        echo "-- Creating venv with $py..."
        "$py" -m venv ~/.venv
        # pip tylko w nowym venv. W istniejacym (obraz CI) --upgrade przy kazdym
        # wywolaniu to zapytanie do PyPI w kazdym jobie, a po wydaniu nowego pip
        # takze jego instalacja - obraz CI ma przyspieszac joby, nie je dogrywac.
        "$HOME/.venv/bin/pip" install --upgrade pip
    fi
    rdb_venv_on_path
    # shellcheck source=/dev/null
    source ~/.venv/bin/activate
}

# Nazwa historyczna (patrz ensure_single_bashrc_line): plik rc wskazuje
# rdb_shell_rc, wiec na macOS bedzie to ~/.zshrc albo ~/.bash_profile. Na
# Linuksie jest to ~/.bashrc i komunikaty brzmia dokladnie tak jak dotad.
add_venv_to_bashrc() {
    local bashrc
    local shown
    bashrc=$(rdb_shell_rc)
    shown=$(rdb_display_path "$bashrc")
    local desired="source ~/.venv/bin/activate"
    local regex='^(source|\.)[[:space:]]+(.*/)?\.venv/bin/activate$'
    if grep -qF "$desired" "$bashrc" 2>/dev/null; then
        echo "-- venv activation already in $shown, skipping"
        return 0
    fi
    if grep -qE "$regex" "$bashrc" 2>/dev/null; then
        echo "-- Updating venv activation line in $shown"
    else
        echo "-- Adding venv activation to $shown"
    fi
    ensure_single_bashrc_line "$bashrc" "$desired" "$regex"
}

install_conan_if_missing() {
    if command_exists conan; then
        return 0
    fi

    if [ -x "$HOME/.venv/bin/conan" ]; then
        export PATH="$HOME/.venv/bin:$PATH"
        return 0
    fi

    ensure_venv
    pip install conan
    command_exists conan
}

# pip poza Linuksem odmawia instalacji do srodowiska zarzadzanego przez
# menedzer pakietow (PEP 668, "externally-managed-environment") - na macOS
# dotyczy to i pythona z Homebrew, i systemowego. Kierujemy wiec te instalacje
# do projektowego ~/.venv. Na Linuksie zostaje goly `pip3 install`, jak dotad.
rdb_pip_install() {
    if [ "$(rdb_os)" = "macos" ]; then
        ensure_venv
        pip install "$@"
    else
        pip3 install "$@"
    fi
}

# PyInstaller dla binarki rql2svg (tools/rql2svg, D46): przypiete wersje z
# requirements-build.txt do ~/.venv, a na Debianie/Ubuntu jeszcze libpythonX.Y,
# ktorej PyInstaller potrzebuje, a pakiet python3 jej nie niesie.
install_pyinstaller_if_missing() {
    local pyver
    ensure_venv
    if ! rdb_venv_has_libpython; then
        pyver=$("$HOME/.venv/bin/python" -c 'import sys; print("%d.%d" % sys.version_info[:2])')
        echo "-- Installing libpython${pyver} for PyInstaller..."
        sudo apt-get -y install "libpython${pyver}" || return 1
    fi
    "$HOME/.venv/bin/pip" install -r "$rdb_source_dir/tools/rql2svg/requirements-build.txt" || return 1
    tool_installed pyinstaller
}

install_gcovr_if_missing() {
    if command_exists gcovr; then
        return 0
    fi

    rdb_pip_install gcovr
    command_exists gcovr
}

# CMake z apt jest tak stary (albo tak nowy), jak akurat wypadlo dystrybucji.
# Przypieta wersja ladowana jest do ~/.venv, ktore i tak jest aktywowane przez
# ~/.bashrc i przez CI, wiec `cmake` z PATH staje sie ta sama wersja, ktorej uzywa
# conan. Systemowego cmake to nie rusza.
install_pinned_cmake_if_needed() {
    ensure_venv
    # --only-binary: PyPI ma dla cmake takze sdist, a jego budowa to kompilacja
    # calego CMake ze zrodel. Na platformie bez kola ma sie nie udac od razu,
    # zamiast zajmowac CI na godziny. Kola sa dla x86_64 i aarch64, wiec job ARM
    # jest pokryty.
    if ! pip install --only-binary=:all: "cmake>=$RDB_CMAKE_MIN_VERSION"; then
        echo "-- WARNING: brak koła cmake>=$RDB_CMAKE_MIN_VERSION dla tej platformy."
        echo "-- WARNING: build nadal zadziala - conan wciaga wlasnego cmake - ale"
        echo "--          'cmake' wolane wprost z PATH bedzie starsza wersja."
        return 0
    fi
    if ! tool_installed cmake-pinned; then
        echo "-- WARNING: 'cmake' z PATH jest nadal starszy niz $RDB_CMAKE_MIN_VERSION."
        echo "--          Sprawdz, czy ~/.venv jest aktywowane przed systemowym cmake."
    fi
    return 0
}

install_cmake_format_if_missing() {
    if command_exists cmake-format; then
        return 0
    fi

    rdb_pip_install cmakelang
    command_exists cmake-format
}

install_lean_if_missing() {
    local toolchain
    export PATH="${ELAN_HOME:-$HOME/.elan}/bin:$PATH"
    if ! command_exists elan; then
        echo "-- Installing elan..."
        curl -sSfL https://elan.lean-lang.org/elan-init.sh | sh -s -- -y --default-toolchain none
        command_exists elan || return 1
    fi
    toolchain=$(tr -d '[:space:]' < "$rdb_source_dir/math_proofs/lean-toolchain") || return 1
    echo "-- Installing Lean toolchain $toolchain..."
    elan toolchain install "$toolchain" || return 1
    tool_installed lean
}

install_missing_special_tool() {
    local cmd="$1"
    case "$cmd" in
        python3-venv)
            install_python_venv_support
            ;;
        conan)
            install_conan_if_missing
            ;;
        pyinstaller)
            install_pyinstaller_if_missing
            ;;
        gcovr)
            install_gcovr_if_missing
            ;;
        cmake-format)
            install_cmake_format_if_missing
            ;;
        cmake-pinned)
            install_pinned_cmake_if_needed
            ;;
        lean)
            install_lean_if_missing
            ;;
        gcc|g++|cc|c++)
            # Na macOS kompilator nie jest pakietem menedzera (cmd_to_brew_package
            # zwraca tu puste), tylko czescia Xcode Command Line Tools.
            if [ "$(rdb_os)" = "macos" ]; then
                echo "-- macOS: the C/C++ compiler comes with the Xcode command line tools."
                echo "-- Run: xcode-select --install"
                return 1
            fi
            command_exists "$cmd"
            ;;
        *)
            command_exists "$cmd"
            ;;
    esac
}

# Install the highest available GCC from a descending version ladder,
# switch system alternatives to it, and verify C++23 support.
# macOS has neither the ladder nor an alternatives system: the compiler is
# AppleClang from the Xcode command line tools, apt-cache/update-alternatives
# and /usr/bin/gcc-N simply do not exist there.  All that can be done - and all
# that needs to be done - is to say whether that compiler speaks C++23.
install_best_gcc_for_cxx23() {
    local ver priority cxx
    if [ "$(rdb_os)" = "macos" ]; then
        cxx=$(rdb_cxx23_probe_compiler)
        echo "-- macOS: no GCC ladder and no update-alternatives here; verifying AppleClang instead."
        if check_cxx23; then
            echo "-- C++23 OK - $cxx $(rdb_cxx_version "$cxx") (AppleClang)."
            return 0
        fi
        echo "-- $cxx cannot compile the C++23 probe. Update the Xcode command line tools: xcode-select --install"
        return 1
    fi
    for ver in 20 19 18 17 16 15 14; do
        if ! apt-cache show "gcc-$ver" >/dev/null 2>&1 || ! apt-cache show "g++-$ver" >/dev/null 2>&1; then
            continue
        fi

        echo "-- Attempting GCC $ver (highest available candidate)..."
        if ! sudo apt-get -y install "gcc-$ver" "g++-$ver"; then
            echo "-- Install failed for GCC $ver, trying lower version..."
            continue
        fi

        priority=$((100 + ver))
        if [ -x "/usr/bin/gcov-$ver" ]; then
            sudo update-alternatives \
                --install /usr/bin/gcc  gcc  "/usr/bin/gcc-$ver"  "$priority" \
                --slave   /usr/bin/g++  g++  "/usr/bin/g++-$ver" \
                --slave   /usr/bin/gcov gcov "/usr/bin/gcov-$ver"
        else
            sudo update-alternatives \
                --install /usr/bin/gcc  gcc  "/usr/bin/gcc-$ver"  "$priority" \
                --slave   /usr/bin/g++  g++  "/usr/bin/g++-$ver"
        fi

        if check_cxx23; then
            echo "-- Selected GCC $ver with working C++23 support."
            return 0
        fi

        echo "-- GCC $ver installed, but C++23 probe failed. Trying lower version..."
    done

    return 1
}

# Verify C++23 support (probe) and, if missing, install the best available GCC
# via the ladder above. Exits the script on failure.
ensure_cxx23_gcc() {
    local gcc_ver cxx cxx_ver
    echo "-- Verifying C++23 support..."
    if [ "$(rdb_os)" = "macos" ]; then
        # Nie ma czego instalowac: albo AppleClang z Xcode CLT umie C++23, albo
        # trzeba zaktualizowac same CLT. Progu "GCC >= 14" nie da sie tu
        # przelozyc na nic sensownego, wiec kryterium jest sama sonda.
        cxx=$(rdb_cxx23_probe_compiler)
        if ! check_cxx23; then
            cxx_ver=$(rdb_cxx_version "$cxx")
            echo "-- C++23 not supported by $cxx ${cxx_ver:-unknown}."
            echo "Error: update the Xcode command line tools (xcode-select --install) and re-run."
            exit 1
        fi
        echo "-- C++23 OK - $cxx $(rdb_cxx_version "$cxx") (AppleClang; nothing to install)"
        return 0
    fi
    if ! check_cxx23; then
        gcc_ver=$(gcc -dumpversion 2>/dev/null | cut -d. -f1)
        echo "-- C++23 not supported (GCC ${gcc_ver:-unknown}). Minimum required: GCC 14."
        echo "-- Attempting GCC ladder install (highest available first)..."
        install_best_gcc_for_cxx23 || { echo "Error: Could not install a C++23-capable GCC (tried versions 20..14). Please install one manually."; exit 1; }
    fi
    echo "-- C++23 OK - g++ $(g++ -dumpversion)"
}

# Faza instalacyjna: zamienia listy brakow policzone przez ensure_tools_for_option
# na jedno wywolanie apt i na instalatory specjalne. Czyta `missing_*` i
# `use_noninteractive_defaults` z zasiegu wywolujacego.
install_missing_tools() {
    local opt="$1"

    if [ ${#missing_required[@]} -gt 0 ]; then
        echo "-- Installing missing REQUIRED tools for '$opt': ${missing_required[*]}"
        for pkg in "${missing_required_apt[@]}"; do
            if append_unique "$pkg" "${apt_to_install[@]}"; then
                apt_to_install+=("$pkg")
            fi
        done
        for cmd in "${missing_required_special[@]}"; do
            if append_unique "$cmd" "${special_to_install[@]}"; then
                special_to_install+=("$cmd")
            fi
        done
    fi

    if [ ${#missing_recommended[@]} -gt 0 ]; then
        echo "-- Missing RECOMMENDED tools for '$opt': ${missing_recommended[*]}"
        if [ "$use_noninteractive_defaults" -eq 1 ]; then
            reply=""
            echo "-- Applying default for recommended tools (Y)."
        else
            read -r -p "-- Install missing recommended tools? [Y/n] " reply
        fi
        if [ -z "$reply" ] || [[ "$reply" =~ ^[Yy]$ ]]; then
            for pkg in "${missing_recommended_apt[@]}"; do
                if append_unique "$pkg" "${apt_to_install[@]}"; then
                    apt_to_install+=("$pkg")
                fi
            done
            for cmd in "${missing_recommended_special[@]}"; do
                if append_unique "$cmd" "${special_to_install[@]}"; then
                    special_to_install+=("$cmd")
                fi
            done
        else
            echo "-- Skipping recommended tools install."
        fi
    fi

    if [ ${#missing_optional[@]} -gt 0 ]; then
        echo "-- Missing OPTIONAL tools for '$opt': ${missing_optional[*]}"
        if [ "$use_noninteractive_defaults" -eq 1 ]; then
            reply=""
            echo "-- Applying default for optional tools (N)."
        else
            read -r -p "-- Install missing optional tools? [y/N] " reply
        fi
        if [[ "$reply" =~ ^[Yy]$ ]]; then
            for pkg in "${missing_optional_apt[@]}"; do
                if append_unique "$pkg" "${apt_to_install[@]}"; then
                    apt_to_install+=("$pkg")
                fi
            done
            for cmd in "${missing_optional_special[@]}"; do
                if append_unique "$cmd" "${special_to_install[@]}"; then
                    special_to_install+=("$cmd")
                fi
            done
        else
            echo "-- Skipping optional tools install."
        fi
    fi

    if [ ${#apt_to_install[@]} -gt 0 ]; then
        # Menedzer pakietow i jego obsluga bledow siedza w rdb_pkg_install
        # (common.sh): apt-get na Linuksie - te same dwa wywolania, co tu stalo -
        # brew na macOS. Tablica nadal nazywa sie `apt_to_install`, bo czyta ja
        # takze dependencies.sh; zmiana nazwy przeszlaby przez trzy moduly.
        rdb_pkg_install "${apt_to_install[@]}" || exit 1
    fi

    for cmd in "${special_to_install[@]}"; do
        if ! install_missing_special_tool "$cmd"; then
            echo "Error: failed to install $cmd"
            exit 1
        fi
    done

    echo "-- Dependency check complete for option '$opt'."
}
