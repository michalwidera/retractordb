# Zakres `<min>...<max>`, nie jedna liczba: dolna granica mowi, czym da sie ten
# projekt skonfigurowac (3.20), gorna - z ktorej wersji brane sa DOMYSLNE
# ZACHOWANIA polityk (4.4). Nowszy cmake dostaje wiec zachowanie NEW zamiast
# ostrzegac, a starszy nadal konfiguruje projekt.
#
# Powod historyczny: `tool_requires("cmake/[>=3.25]")` nie byl przypiety, wiec
# CI w swiezym kontenerze pobieral nowsza wersje niz deweloper. 2026-08-18
# rozjazd ujawnil sie jako CMP0219 (od 4.4) w testach integracyjnych, gdzie
# `add_test` jest przeslonione makrem: przy zachowaniu OLD ginal backslash i
# `grep '\.shadow$'` stawal sie `grep '.shadow$'`. Podloga wersji stoi teraz w
# conanfile.py i w RDB_CMAKE_MIN_VERSION w scripts/buildrdb.sh - dryft w gore
# jest dozwolony, a te trzy miejsca podnosi sie razem i swiadomie.
cmake_minimum_required(VERSION 3.20...4.4 FATAL_ERROR)

# Jedyne źródło prawdy o wersji: plik VERSION w korzeniu repo. Czytany też przez
# conanfile.py (set_version) i Dockerfile (--build-arg). NIE wpisywać wersji
# tutaj na sztywno - zmieniać wyłącznie plik VERSION.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" RDB_VERSION)

project(
  retractordb
  VERSION ${RDB_VERSION}
  LANGUAGES CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Cel wdrozeniowy macOS. NIE jest tu ustawiany - decyduje o nim profil Conana
# (os.version) albo, przy jego braku, wersja hosta - ale jest SPRAWDZANY.
# std::print i std::println sa w libc++ Apple'a oznaczone dostepnoscia: dla celu
# starszego niz macOS 14.4 kazde z ~150 wywolan w tym drzewie jest twardym
# bledem kompilacji ("introduced in macOS 14.4"). Blad z tego miejsca mowi, co
# zmienic; blad z libc++ mowi to samo sto piecdziesiat razy.
if(APPLE
   AND CMAKE_OSX_DEPLOYMENT_TARGET
   AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 14.4)
  message(
    FATAL_ERROR
      "CMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET} jest za niski: std::print/std::println wymagaja macOS 14.4+. Ustaw os.version>=14.4 w profilu Conana albo -DCMAKE_OSX_DEPLOYMENT_TARGET=14.4."
  )
endif()

set(CMAKE_SKIP_BUILD_RPATH FALSE)
set(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)

# Domyślny prefiks instalacji: katalog użytkownika (~/.local), aby `ninja
# install` działał bez sudo (domyślny /usr/local wymaga roota → Permission
# denied). Warunek łapie: świeżą konfigurację (INITIALIZED_TO_DEFAULT),
# istniejący cache z nietkniętym /usr/local oraz prefiks wskazujący w drzewo
# źródeł (CMAKE_SOURCE_DIR) - instalacja do korzenia repo zaśmieca bin/ lib/
# share/ i jest zawsze błędna. Własny sensowny prefiks (dowolny inny) jest
# uszanowany. Pakiety CPack używają CPACK_PACKAGING_INSTALL_PREFIX (/usr) - bez
# zmian.
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT
   OR CMAKE_INSTALL_PREFIX STREQUAL "/usr/local"
   OR CMAKE_INSTALL_PREFIX STREQUAL CMAKE_SOURCE_DIR)
  set(CMAKE_INSTALL_PREFIX
      "$ENV{HOME}/.local"
      CACHE PATH "Install prefix (user-local, no sudo)" FORCE)
endif()

add_definitions(-DSPDLOG_FMT_EXTERNAL)
add_definitions(-DFMT_HEADER_ONLY)
# Polityka logowania per konfiguracja: na urządzeniu pomiarowym (rpi400) /tmp
# leży na karcie SD, a logger flushuje każdą linię - w Release do logu mogą
# trafiać wyłącznie błędy (makra poniżej ERROR są wycinane w kompilacji). W
# Debug pełna diagnostyka łącznie z SPDLOG_DEBUG (m.in. rotacja segmentów).
# Poziom runtime dopasowuje setupLoggerMain() na podstawie SPDLOG_ACTIVE_LEVEL.
add_compile_definitions(
  $<IF:$<CONFIG:Release>,SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_ERROR,SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_DEBUG>
)
add_definitions(-Wno-deprecated-declarations)
add_definitions(-DHAS_BOOST)

option(ENABLE_COVERAGE "Enable code coverage" OFF)
# Unity Build łączy wiele .cpp w jedną jednostkę kompilacji, zmniejszając liczbę
# uruchomień kompilatora i wielokrotne parsowanie nagłówków. Może ujawnić
# konflikty nazw między TU (np. anonimowe namespace, statyczne zmienne) - testuj
# przed włączeniem. Użycie: scripts/buildrdb.sh debug -DENABLE_UNITY_BUILD=ON
option(ENABLE_UNITY_BUILD "Enable unity build for faster compilation" OFF)

# Konsumenci osadzeni
# (https://documentation.retractordb.com/system-installation/python-build.html).
# Kazdy jest opt-in i domyslnie OFF: przy wylaczonej fladze konfiguracja nie
# tworzy zadnego celu ani nie szuka zaleznosci, wiec build kogos, kto nie osadza
# silnika, nie placi za to niczym. Rodzina jest wspolna - RDB_IOS (host: macOS)
# i RDB_ANDROID (host: Linux) wejda tak samo, gdy powstana.
#
# Platforma hosta jest KONSEKWENCJA celu, nie jego wyborem, i flaga zadana na
# niewlasciwym hoscie zatrzymuje konfiguracje zamiast zostac po cichu pominieta
# - inaczej dostaje sie zielony build bez artefaktu. Sprawdzenie siedzi w
# src/python/CMakeLists.txt, przy celu, ktorego dotyczy.
option(RDB_PYTHON "Build the retractordb._core Python extension (nanobind)" OFF)

# Binarka rql2svg (tools/rql2svg, D46): budowana PyInstallerem w `all` i
# instalowana w komponencie `portable` obok xretractor. ON bez PyInstallera
# zatrzymuje konfiguracje (tools/rql2svg/CMakeLists.txt); OFF to jawna
# rezygnacja - wtedy package-portable odmawia, bo wydanie ma zawierac polecenie.
option(RDB_RQL2SVG "Build and install the rql2svg binary (PyInstaller)" ON)

# Rdzen silnika bez wyjatkow C++. Biblioteki rdb, retractorcore i rdbembed - to,
# co laduje osadzony Engine - zglaszaja bledy wartoscia (rdb::Result,
# src/include/rdb/error.hpp), a zlamany niezmiennik konczy sie rdb::fatal().
# Gwarancje daje KONTROLA: rdb_noexcept_check() kompiluje zrodla rdzenia drugi
# raz z -fno-exceptions, wiec `throw`, `try` i `catch` w rdzeniu sa bledem
# KOMPILACJI. Wydawane programy kompiluja rdzen Z wyjatkami, jak cala reszte, bo
# programu wolnego od wyjatkow i tak nie ma: parser ANTLR, Boost.Interprocess,
# program_options i nanobind steruja nimi. Rdzen bez wyjatkow w programie z
# wyjatkami (#511) lamal ODR - funkcje inline Boosta i spdloga maja w obu
# trybach inna tresc, a linker zostawial jedna kopie zaleznie od kolejnosci
# obiektow - a wyjatek biblioteki standardowej (bad_alloc) przechodzil przez
# ramki rdzenia bez destruktorow, zostawiajac zablokowany core_mutex. Celowo
# POZA `xretractor --build-info`: zbior kluczy tego wypisu sprawdza korpus
# bramki H9.
option(
  RDB_NOEXCEPT_CHECK
  "Compile the engine core (rdb, retractorcore, rdbembed) once more with -fno-exceptions as a check"
  ON)

# rdb_noexcept_check(<target> [ISLANDS <source>...]): biblioteka OBJECT
# <target>_noexcept_check z tymi samymi zrodlami, katalogami naglowkow i
# definicjami co <target>, skompilowana z -fno-exceptions. Niczego nie linkuje -
# istnieje tylko po to, zeby kompilacja padla. SPDLOG_NO_EXCEPTIONS jest
# wymagane, bo naglowki spdlog maja `try` w funkcjach inline i nie wykrywaja
# trybu same. ISLANDS to pliki rdzenia, ktore wolaja kod sterowany wyjatkami
# (parser ANTLR, Boost.Stacktrace, TOML) i lapia wszystko na granicy - funkcja
# wystawiona reszcie rdzenia zwraca status. Kontrola je pomija.
function(rdb_noexcept_check target)
  if(NOT RDB_NOEXCEPT_CHECK)
    return()
  endif()
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "ISLANDS")
  set(islands)
  foreach(island IN LISTS ARG_ISLANDS)
    cmake_path(ABSOLUTE_PATH island NORMALIZE OUTPUT_VARIABLE island)
    list(APPEND islands ${island})
  endforeach()
  get_target_property(sources ${target} SOURCES)
  set(checked)
  foreach(source IN LISTS sources)
    cmake_path(ABSOLUTE_PATH source NORMALIZE OUTPUT_VARIABLE source)
    if(NOT source IN_LIST islands)
      list(APPEND checked ${source})
    endif()
  endforeach()
  # Wlasne katalogi i definicje celu w chwili wywolania (stad wywolanie PO
  # target_include_directories i target_compile_definitions celu), a reszta
  # przez te same biblioteki - tak zostaja ich naglowki -isystem.
  get_target_property(includes ${target} INCLUDE_DIRECTORIES)
  get_target_property(definitions ${target} COMPILE_DEFINITIONS)
  get_target_property(libraries ${target} LINK_LIBRARIES)
  foreach(property includes definitions libraries)
    if(NOT ${property})
      set(${property})
    endif()
  endforeach()
  set(check ${target}_noexcept_check)
  add_library(${check} OBJECT ${checked})
  target_include_directories(${check} PRIVATE ${includes})
  target_compile_definitions(${check} PRIVATE ${definitions}
                                              SPDLOG_NO_EXCEPTIONS)
  target_link_libraries(${check} PRIVATE ${libraries})
  target_compile_options(${check}
                         PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>)
  # Kontrola dotyczy frontendu kompilatora, wiec kompiluje z -fsyntax-only:
  # cmake/syntaxOnly.sh dokleja flage i tworzy pusty plik obiektowy, bez ktorego
  # ninja przebudowywalby kontrole przy kazdym wywolaniu. Launcher ccache idzie
  # za nim, bo ccache -fsyntax-only buforuje. Zmierzone 2026-10-25 w obrazie CI
  # (GCC 14.2): `throw` w szablonie naglowka rdb/descriptor.hpp instancjonowanym
  # z pliku rdzenia pada tak samo jak przy -c, a praca kontroli spada o polowe.
  # Wlasciwosc _RELEASE, bo CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ustawia
  # wlasnie ja i przy niej INTERPROCEDURAL_OPTIMIZATION nie dziala.
  set(launcher ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/cmake/syntaxOnly.sh
               ${CMAKE_CXX_COMPILER_LAUNCHER})
  set_target_properties(
    ${check} PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
                        CXX_COMPILER_LAUNCHER "${launcher}")
endfunction()

# Przełączniki optymalizatora planu używane w kontrolowanych badaniach
# ablacyjnych. Domyślna konfiguracja zachowuje dotychczasowe działanie.
option(RDB_OPT_DEDUP_SUBSTRATES
       "Deduplicate structurally identical compiler substrates" ON)
option(RDB_OPT_SHARE_EQUIVALENT_SELECTS
       "Share equivalent public SELECT computations" ON)
option(RDB_OPT_COMMUTATIVE_ADD
       "Use A+B == B+A when fingerprinting equivalent SELECT plans" ON)
option(RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES
       "Factor matched time moves across the stream hash operator" ON)
option(RDB_OPT_SIMPLIFY_EXPRESSIONS
       "Fold constants and simplify algebraic field expressions" ON)

# Agresywne przepisania wyrazenia - regula D w R3 (`a*a` -> `a^2`). CELOWO poza
# rodzina RDB_OPT_*: tamte piec przelacznikow tworzy macierz ablacyjna i sa
# wypisywane przez `xretractor --build-info`, a korpus H9 weryfikuje ZBIOR
# kluczy tego wypisu dokladnie (test/research_gate/h9/validate_corpus.py). Nowy
# klucz zapalilby bramke badawcza.
#
# Domyslnie OFF, i nie z powodu poprawnosci: regula D nie zmienia wyniku (patrz
# exactPower w expressionEvaluator). Powodem jest APARATURA - mierzone plany H9
# stoja na normie `Sqrt(A[0]*A[0]+B[0]*B[0])`, a bramka wymaga, zeby R3 nie
# ruszyla ich ani razu. Wlaczenie: scripts/buildrdb.sh release
# -Daggressive_expr_optimization=ON
option(aggressive_expr_optimization
       "Aggressive field-expression rewrites (rule D: a*a -> a^2)" OFF)

# Indeks NULL strumieni VOLATILE i STORAGE MEMORY tylko w pamieci, bez pliku
# `.meta` (#711): bez otwarcia, zapisu i zamkniecia pliku przy kazdym rekordzie.
# Domyslnie OFF, czyli plik powstaje jak dotad. Poza rodzina RDB_OPT_* i poza
# `xretractor --build-info` z tego samego powodu co opcja wyzej.
#
# Opcja jest tymczasowa. Przy usuwaniu starego zachowania zostaje galaz ON, a
# wszystkie miejsca wskazuje `git grep RDB_MEMORY_INDEX_IN_RAM`.
option(RDB_MEMORY_INDEX_IN_RAM
       "Keep the NULL index of in-memory streams in RAM, without a .meta file"
       OFF)

# Wejscie z procesu gospodarza (push ingest, #718): Engine::compile przyjmuje
# liste strumieni, ktore zasila host, a silnik czyta je na poczatku slotu.
# Domyslnie OFF: xretractor nie ma takiego wejscia, a kod slotu zostaje bez
# zmian. Poza rodzina RDB_OPT_* i poza `xretractor --build-info` z tego samego
# powodu co opcje wyzej.
#
# Opcja jest tymczasowa. Przy jej usuwaniu zostaje galaz ON, a wszystkie miejsca
# wskazuje `git grep RDB_HOST_INPUT`.
option(RDB_HOST_INPUT
       "Let the embedding process push records into declared streams" OFF)

if(NOT RDB_OPT_SHARE_EQUIVALENT_SELECTS AND RDB_OPT_COMMUTATIVE_ADD)
  message(
    FATAL_ERROR
      "Invalid optimizer configuration: RDB_OPT_COMMUTATIVE_ADD=ON requires RDB_OPT_SHARE_EQUIVALENT_SELECTS=ON."
  )
endif()

# Sondy pomiarowe benchmarku (E1 czas slotu, E3 rozmiar planu, E4 praca na slot,
# K6 materializacja). Domyślnie WYŁĄCZONE: kod sond jest wtedy wycinany przez
# kompilator (if constexpr na stałych rdb_probe_* z probeConfig.h), zero kosztu
# - ale nadal PRZECHODZI przez kompilator, więc nie może zgnić niezauważony.
# Włączenie tylko do pomiarów wydajności - NIE dla produkcji. Użycie:
# scripts/buildrdb.sh probe
#
# Jedna opcja steruje wszystkimi sondami, bo tak wprowadzają je eksperymenty.
# Stałe są osobne, żeby dało się w przyszłości zbudować wariant z jedną sondą.
option(
  RDB_BENCH_PROBE
  "Build with benchmark measurement probes (E1/E3/E4/K6); NOT for production"
  OFF)
if(RDB_BENCH_PROBE)
  set(RDB_PROBE_SLOT true)
  set(RDB_PROBE_PLAN true)
  set(RDB_PROBE_MATERIALIZE true)
  set(RDB_PROBE_WORK true)
  message(
    WARNING
      "RDB_BENCH_PROBE=ON - benchmark probes compiled in; NOT a production build."
  )
else()
  set(RDB_PROBE_SLOT false)
  set(RDB_PROBE_PLAN false)
  set(RDB_PROBE_MATERIALIZE false)
  set(RDB_PROBE_WORK false)
endif()

message(STATUS "RDB_OPT_DEDUP_SUBSTRATES=${RDB_OPT_DEDUP_SUBSTRATES}")
message(
  STATUS "RDB_OPT_SHARE_EQUIVALENT_SELECTS=${RDB_OPT_SHARE_EQUIVALENT_SELECTS}")
message(STATUS "RDB_OPT_COMMUTATIVE_ADD=${RDB_OPT_COMMUTATIVE_ADD}")
message(
  STATUS
    "RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES=${RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES}"
)
message(STATUS "RDB_OPT_SIMPLIFY_EXPRESSIONS=${RDB_OPT_SIMPLIFY_EXPRESSIONS}")
message(STATUS "RDB_BENCH_PROBE=${RDB_BENCH_PROBE}")
message(STATUS "RDB_MEMORY_INDEX_IN_RAM=${RDB_MEMORY_INDEX_IN_RAM}")
message(STATUS "RDB_HOST_INPUT=${RDB_HOST_INPUT}")

# mold jest domyślnym linkerem (szybszy niż ld/lld), ale na platformach z
# ograniczoną pamięcią (np. RPi) potrafi zgłaszać błędy alokacji przy
# linkowaniu. RDB_USE_MOLD=OFF w env wymusza (FORCE) wyłączenie przy każdej
# konfiguracji - działa też przez 'conan build', które nie pozwala wstrzyknąć -D
# (patrz scripts/buildrdb.sh: opcje 'mold'/'nomold'). Domyslna wartosc zalezy od
# systemu, bo mold linkuje WYLACZNIE ELF. Na Darwinie formatem wykonywalnym jest
# Mach-O i -fuse-ld=mold odbija sie od ld64 bledem "invalid linker name", wiec
# ON byloby tam gwarantowana awaria linkowania.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(RDB_MOLD_DEFAULT ON)
else()
  set(RDB_MOLD_DEFAULT OFF)
endif()
if(DEFINED ENV{RDB_USE_MOLD})
  set(RDB_USE_MOLD
      $ENV{RDB_USE_MOLD}
      CACHE BOOL "Use mold linker" FORCE)
else()
  option(RDB_USE_MOLD "Use mold linker" ${RDB_MOLD_DEFAULT})
endif()
if(RDB_USE_MOLD AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(
    STATUS
      "RDB_USE_MOLD=ON pominiete: mold linkuje tylko ELF, a ten system uzywa innego formatu."
  )
  set(RDB_USE_MOLD OFF)
endif()

# Standard jezyka przez wlasciwosc CMake, a nie przez PRZYPISANIE do
# CMAKE_CXX_FLAGS. Przypisanie kasowalo wszystko, co wlozyl tam toolchain: na
# Darwinie sa to -arch, -isysroot i -mmacosx-version-min, czyli flagi, bez
# ktorych nie kompiluje sie ani jeden plik. CMAKE_CXX_EXTENSIONS=OFF daje
# -std=c++23 - i jest to ZMIANA, nie kontynuacja. Przed portem linia kompilacji
# niosla dwie flagi: -std=c++23 z CMAKE_CXX_FLAGS i dopisane za nia -std=gnu++23
# (toolchain Conana ustawia CMAKE_CXX_EXTENSIONS=ON dla compiler.cppstd=gnu23),
# a wygrywa ostatnia, wiec efektywnym standardem bylo gnu++23. Przejscie na
# c++23 sprawdzono przy przegladzie portu (2026-09-19): drzewo buduje sie i
# przechodzi testy, a atrybuty [[gnu::...]], np. always_inline, nie zaleza od
# trybu gnu.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Bez skanowania modulow C++20. CMake wlacza je sam przy C++20+ z Ninja, a
# projekt modulow nie uzywa (zero `export module`/`import`) - skanowanie
# dokladalo tylko przebieg preprocesora na kazda jednostke i flagi -fmodules-ts
# oraz -fmodule-mapper, przy ktorych ccache nie buforuje niczego ("Unsupported
# compiler option"; zmierzone 2026-09-19 w obrazie CI).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(RDB_USE_MOLD)
  # Bez tego sprawdzenia brak mold wychodzi dopiero w PlatformChecks: kazda
  # proba sie nie linkuje, wiec konfiguracja staje na "niezadeklarowanych
  # sciezkach zapasowych" z lista wszystkich prob, a przyczyna jest tylko w
  # CMakeConfigureLog.yaml. Proba idzie przy KAZDEJ konfiguracji (wynik z
  # pamieci podrecznej jest kasowany), zeby po doinstalowaniu mold wystarczyla
  # ponowna konfiguracja.
  include(CheckLinkerFlag)
  unset(RDB_MOLD_LINKS CACHE)
  check_linker_flag(CXX "-fuse-ld=mold" RDB_MOLD_LINKS)
  if(NOT RDB_MOLD_LINKS)
    message(
      FATAL_ERROR
        "RDB_USE_MOLD=ON, ale kompilator nie linkuje z -fuse-ld=mold (brak ld.mold?). Zainstaluj mold (scripts/buildrdb.sh toolchain) albo wylacz go: scripts/buildrdb.sh nomold, RDB_USE_MOLD=OFF w env lub -DRDB_USE_MOLD=OFF."
    )
  endif()
  string(APPEND CMAKE_CXX_FLAGS " -fuse-ld=mold")
  # mold startuje tyle watkow, ile rdzeni podaje nproc, a nie tyle, ile daje
  # kwota cgroup. W kontenerze CI (4 vCPU, nproc 36) wspolbiezne linkowania
  # wypieraly wtedy kompilatory: zmierzone 2026-10-25 w obrazie CI, profil
  # commit, czas dlawienia cgroup 450 s -> 6 s, budowa Debug -8 %.
  # RDB_MOLD_THREADS w env ustawia --thread-count; ustawia go tylko CI
  # (.circleci/config.yml, scripts/test-ci.sh), lokalnie mold linkuje rownolegle
  # jak dotad.
  if(DEFINED ENV{RDB_MOLD_THREADS})
    string(APPEND CMAKE_EXE_LINKER_FLAGS
           " -Wl,--thread-count=$ENV{RDB_MOLD_THREADS}")
  endif()
  # mold < 2.37 przy LTO wpisuje do --dependency-file tymczasowy plik
  # ccXXXX.ltrans0.ltrans.o, ktory gcc kasuje po linkowaniu. CMake czyta te
  # zaleznosci (CMAKE_LINK_DEPENDS_USE_LINKER), wiec brakujacy plik robil kazdy
  # program nieaktualnym: kazdy przebieg `all` linkowal wszystko od nowa. Na CI
  # (Ubuntu noble, mold 2.30.0) cpack wola `preinstall` = `all` bez -j i
  # it_packaging przekroczyl TIMEOUT 60 (2026-10-20, build-release).
  execute_process(
    COMMAND ${CMAKE_CXX_COMPILER} -fuse-ld=mold -Wl,--version
    OUTPUT_VARIABLE RDB_MOLD_VERSION_OUTPUT
    ERROR_QUIET)
  if(RDB_MOLD_VERSION_OUTPUT MATCHES "mold ([0-9]+\\.[0-9]+\\.[0-9]+)"
     AND CMAKE_MATCH_1 VERSION_LESS 2.37)
    message(
      STATUS "mold ${CMAKE_MATCH_1} < 2.37: link dependencies from linker OFF")
    set(CMAKE_LINK_DEPENDS_USE_LINKER OFF)
  endif()
endif()

# Watki sa potrzebne samym probom z PlatformChecks (pthread_mutexattr_setrobust,
# pthread_setschedparam, pthread_getschedparam): bez biblioteki watkow probe
# wyszlaby falszywie ujemna na Linuksie. Na Darwinie Threads::Threads jest
# pusty, bo pthreads siedza w libSystem.
find_package(Threads REQUIRED)

# Wykrywanie mozliwosci platformy PROBAMI KOMPILACYJNYMI, nie nazwa systemu.
# Wynik: zmienne RDB_HAS_* / RDB_OS_*, podstawiane do generated/platformConfig.h
# przez src/CMakeLists.txt. Uzasadnienie doboru metody stoi w samym module.
#
# Miejsce jest celowe: ZA standardem jezyka i mold, PRZED sanitizerami i
# coverage. try_compile dziedziczy CMAKE_CXX_STANDARD/EXTENSIONS (CMP0067, NEW
# od 3.8) oraz CMAKE_CXX_FLAGS, wiec proba kompiluje sie jako -std=c++23 i
# linkuje tym samym linkerem co build. Proba w innym trybie jezyka albo z innym
# linkerem to droga dla falszywego 0 - i dla falszywego 1, ktorego kontrola
# RDB_PLATFORM_FALLBACKS w ogole nie widzi. Flag sanitizera i --coverage proba
# widziec NIE ma: ich biblioteki uruchomieniowe dokladaja wlasne symbole i
# przechwytuja funkcje libc (m.in. pthread_*), wiec odpowiedz zalezalaby od
# wariantu diagnostycznego, a build z sanitizerem ma sprawdzac TE SAME galezie
# co build wysylkowy.
include(PlatformChecks)

# Sanitizery: odpowiednik valgrinda tam, gdzie valgrinda nie ma (Apple Silicon).
# Pusta wartosc = wylaczone, czyli dotychczasowe zachowanie na kazdej
# platformie. Uzycie: scripts/buildrdb.sh debug -DRDB_SANITIZE=address,undefined
#
# `undefined` ma znaczyc to samo na kazdym kompilatorze (#258). Clang ma
# float-cast-overflow - konwersje zmiennoprzecinkowa poza zakres typu
# calkowitego - w grupie `undefined`. g++ jej tam nie ma, a jego
# -fno-sanitize-recover=undefined tej kontroli nie obejmuje nawet po jawnym
# wlaczeniu: trafienie wypisywalo `runtime error` i proces konczyl sie kodem 0.
# Kontrola jest wiec dopisywana jawnie, do listy sanitizerow i do listy
# zatrzymujacej przebieg. Gdzie grupa juz ja zawiera, dopisanie niczego nie
# zmienia. Pilnuje tego test/SanitizerCanary, ktory czyta
# RDB_SANITIZE_EFFECTIVE.
set(RDB_SANITIZE
    ""
    CACHE
      STRING
      "Lista sanitizerow dla -fsanitize= (np. address,undefined). undefined dolacza float-cast-overflow. Pusta = bez sanitizerow."
)
set(RDB_SANITIZE_EFFECTIVE "")
if(RDB_SANITIZE)
  set(RDB_SANITIZE_EFFECTIVE "${RDB_SANITIZE}")
  if(RDB_SANITIZE_EFFECTIVE MATCHES "(^|,)undefined(,|$)"
     AND NOT RDB_SANITIZE_EFFECTIVE MATCHES "(^|,)float-cast-overflow(,|$)")
    string(APPEND RDB_SANITIZE_EFFECTIVE ",float-cast-overflow")
  endif()
  set(_rdb_sanitize_fatal "undefined")
  if(RDB_SANITIZE_EFFECTIVE MATCHES "(^|,)float-cast-overflow(,|$)")
    string(APPEND _rdb_sanitize_fatal ",float-cast-overflow")
  endif()
  message(
    STATUS
      "RDB_SANITIZE=${RDB_SANITIZE} (-fsanitize=${RDB_SANITIZE_EFFECTIVE} -fno-sanitize-recover=${_rdb_sanitize_fatal})"
  )
  add_compile_options(
    -fsanitize=${RDB_SANITIZE_EFFECTIVE}
    -fno-sanitize-recover=${_rdb_sanitize_fatal} -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${RDB_SANITIZE_EFFECTIVE})

  # Python laduje modul przez dlopen, za pozno dla inicjalizacji runtime ASan.
  # Runtime trzeba zaladowac przed startem interpretera. Z GCC potrzebny jest
  # tez libstdc++, aby ASan znalazl __cxa_throw przed pierwszym wyjatkiem.
  if(RDB_PYTHON AND RDB_SANITIZE MATCHES "address")
    # mach/mach_time.h jest tylko na jadrze Mach, gdzie ladowaczem jest dyld, a
    # biblioteke laduje sie z wyprzedzeniem przez DYLD_INSERT_LIBRARIES.
    if(RDB_HAS_MACH_TIME_H)
      execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" -print-resource-dir
        OUTPUT_VARIABLE _rdb_asan_resource_dir
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      set(_rdb_asan_preload
          "DYLD_INSERT_LIBRARIES=\"${_rdb_asan_resource_dir}/lib/darwin/libclang_rt.asan_osx_dynamic.dylib\" ASAN_OPTIONS=detect_container_overflow=0"
      )
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libasan.so
        OUTPUT_VARIABLE _rdb_asan_runtime
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libstdc++.so
        OUTPUT_VARIABLE _rdb_asan_libstdcxx
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      set(_rdb_asan_preload
          "LD_PRELOAD=\"${_rdb_asan_runtime} ${_rdb_asan_libstdcxx}\" ASAN_OPTIONS=detect_leaks=0"
      )
    else()
      set(_rdb_asan_preload
          "LD_PRELOAD=<the ASan runtime of ${CMAKE_CXX_COMPILER}> ASAN_OPTIONS=detect_leaks=0"
      )
    endif()
    message(
      WARNING
        "RDB_PYTHON=ON with RDB_SANITIZE=${RDB_SANITIZE}: retractordb._core links the "
        "AddressSanitizer runtime, and a Python interpreter that was not started with that "
        "runtime aborts while importing the module (under pytest the reason is swallowed and "
        "you only see \"Fatal Python error: Aborted\"). Either build the module in a separate "
        "build directory without RDB_SANITIZE, or start Python with the runtime preloaded:\n"
        "  ${_rdb_asan_preload} <python> -m pytest api/python/tests\n"
        "See https://documentation.retractordb.com/system-installation/python-build.html."
    )
  endif()
endif()

# ccache buforuje wyniki kompilacji, przyspieszając powtórne budowanie (np.
# iteracja dev/test, przełączanie branchy) -- szczególnie odczuwalne na
# maszynach z ograniczoną mocą/RAM (np. RPi), gdzie pełna rekompilacja
# Boost+antlr4+GTest jest kosztowna. Wykrywane automatycznie: brak ccache w
# systemie nie blokuje budowy, po prostu nic nie przyspiesza. Wyłączenie:
# RDB_USE_CCACHE=OFF w env (patrz scripts/buildrdb.sh, analogicznie do
# RDB_USE_MOLD/mold/nomold).
if(DEFINED ENV{RDB_USE_CCACHE})
  set(RDB_USE_CCACHE
      $ENV{RDB_USE_CCACHE}
      CACHE BOOL "Use ccache compiler launcher" FORCE)
else()
  option(RDB_USE_CCACHE "Use ccache compiler launcher if available" ON)
endif()
if(RDB_USE_CCACHE)
  find_program(CCACHE_PROGRAM ccache)
  if(CCACHE_PROGRAM)
    # Sloppiness pod precompiled headers (rdb, retractor): bez niej ccache
    # odrzuca kazda jednostke z PCH jako "Could not use precompiled header" -
    # zmierzone 57 z 68 wywolan celu xretractor. time_macros jest bezpieczne, bo
    # kod nie uzywa __DATE__/__TIME__. Przez cmake -E env, nie przez argument
    # ccache KEY=VALUE, bo tej formy nie maja starsze wersje ccache.
    set(CMAKE_CXX_COMPILER_LAUNCHER
        ${CMAKE_COMMAND} -E env CCACHE_SLOPPINESS=pch_defines,time_macros
        ${CCACHE_PROGRAM})
    message(
      STATUS "ccache found, enabling as compiler launcher: ${CCACHE_PROGRAM}")
  else()
    message(
      STATUS
        "ccache not found, skipping (install: scripts/buildrdb.sh toolchain, or apt install ccache)"
    )
  endif()
endif()

# IPO tylko w produkcyjnym Release (takze ablacyjnym), bez zmiany aparatury
# Release-Probe. Wylaczenie do powtorzenia pomiaru A/B: -DRDB_USE_IPO=OFF.
option(RDB_USE_IPO "Use supported IPO/LTO in production Release builds" ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
if(RDB_USE_IPO AND NOT RDB_BENCH_PROBE)
  include(CheckIPOSupported)
  check_ipo_supported(
    RESULT RDB_IPO_SUPPORTED
    OUTPUT RDB_IPO_ERROR
    LANGUAGES CXX)
  if(RDB_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    # Testy jednostkowe linkuja sie bez LTO (test/UnitTest/CMakeLists.txt), wiec
    # obiekty niosa obok IR zwykly kod (fat LTO objects). Z LTO kazdy z ok. 67
    # testow optymalizowal przy linkowaniu caly silnik od nowa: zmierzone
    # 2026-10-25 w obrazie CI (4 vCPU), linkowania testow = 53 % pracy budowy
    # Release. Programy linkuja sie z LTO jak dotad, wiec testy integracyjne
    # nadal sprawdzaja kod po LTO; jednostkowe - juz nie (decyzja czlowieka z
    # 2026-10-25). Tylko GCC, bo od niego sa te flagi IPO (CMake,
    # Modules/Compiler/GNU.cmake); inny kompilator zostaje przy LTO testow.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      set(CMAKE_CXX_COMPILE_OPTIONS_IPO -flto=auto -ffat-lto-objects)
      set(RDB_UT_WITHOUT_IPO ON)
    endif()
  else()
    message(STATUS "IPO for Release is not supported: ${RDB_IPO_ERROR}")
  endif()
endif()
message(STATUS "IPO for Release: ${CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE}")

find_package(Boost CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(antlr4-runtime CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
find_package(antlr4 CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

# Czym sa dla Boost.Interprocess "obiekty pamieci dzielonej" na TEJ platformie.
#
# Gdy biblioteka ma do dyspozycji obiekty POSIX-owe, segmenty i kolejki powstaja
# przez shm_open i na Linuksie widac je jako pliki w /dev/shm. Gdy nie ma (macOS
# deklaruje _POSIX_SHARED_MEMORY_OBJECTS jako wartosc UJEMNA, wiec Boost nawet
# nie probuje), sa to ZWYKLE PLIKI w katalogu roboczym biblioteki pod /tmp.
#
# Rozstrzygamy to proba kompilacyjna na realnym makrze biblioteki, a nie nazwa
# systemu: gdyby Boost kiedykolwiek zmienil te decyzje, sprawdzenie zauwazy to
# przy pierwszej rekonfiguracji. Wynik trafia do shmEnv.sh, ktory czytaja
# kontrole higieny IPC w testach integracyjnych
# (test/IntegrationTest/portable.sh), oraz do platformConfig.h jako
# RDB_HAS_BOOST_POSIX_SHM (sonda budzetu w shmBudget.cpp).
get_target_property(_rdb_boost_includes boost::boost
                    INTERFACE_INCLUDE_DIRECTORIES)
if(NOT _rdb_boost_includes)
  # Nazwa wlasciwosci zalezy od tego, jak generator Conana zlozyl cel. Gdy jej
  # nie ma, zostaje zmienna z find_package; a gdy i tej nie ma, proba pojdzie
  # bez dodatkowych katalogow i sie nie powiedzie - a niezadeklarowane 0
  # zatrzymuje konfiguracje ponizej.
  set(_rdb_boost_includes ${Boost_INCLUDE_DIRS})
endif()
set(CMAKE_REQUIRED_INCLUDES ${_rdb_boost_includes})
# Bez pamieci podrecznej: wynik zalezy od wersji Boosta, a ta zmienia sie bez
# zmiany wejsc z podpisu prob w PlatformChecks.cmake.
unset(RDB_BOOST_POSIX_SHM CACHE)
check_cxx_source_compiles(
  "#include <boost/interprocess/detail/workaround.hpp>
   #if !defined(BOOST_INTERPROCESS_POSIX_SHARED_MEMORY_OBJECTS)
   #error brak obiektow POSIX
   #endif
   int main() { return 0; }"
  RDB_BOOST_POSIX_SHM)
unset(CMAKE_REQUIRED_INCLUDES)
if(RDB_BOOST_POSIX_SHM)
  set(RDB_BOOST_POSIX_SHM_01 1)
  set(RDB_SHM_DIR_HINT "/dev/shm")
else()
  set(RDB_BOOST_POSIX_SHM_01 0)
  set(RDB_SHM_DIR_HINT "/tmp")
  # Ta sama dyscyplina co w PlatformChecks.cmake: znikniete albo przemianowane
  # makro nie moze po cichu przelaczyc builda na wariant plikowy.
  if(NOT "BOOST_POSIX_SHM" IN_LIST RDB_PLATFORM_FALLBACKS)
    message(
      FATAL_ERROR
        "Boost.Interprocess nie definiuje BOOST_INTERPROCESS_POSIX_SHARED_MEMORY_OBJECTS, a sciezka zapasowa BOOST_POSIX_SHM nie jest zadeklarowana.\n"
        "Najpierw sprawdz, czy makro nie zniknelo lub nie zmienilo nazwy po aktualizacji Boosta - wynik proby jest w CMakeFiles/CMakeConfigureLog.yaml. "
        "Jesli wariant plikowy jest zamierzony, zadeklaruj go: -DRDB_PLATFORM_FALLBACKS=\"<nazwy oddzielone srednikiem>\" (obecnie: '${RDB_PLATFORM_FALLBACKS}')."
    )
  endif()
endif()
message(
  STATUS
    "RDB_BOOST_POSIX_SHM=${RDB_BOOST_POSIX_SHM_01} (obiekty IPC pod ${RDB_SHM_DIR_HINT})"
)

# Limit czasu zajecia muteksu Boost.Interprocess tam, gdzie smierci jego
# wlasciciela nie da sie wykryc (#410).
#
# message_queue trzyma w segmencie kolejki interprocess_mutex i bierze go
# bezwarunkowo w kazdej operacji, takze w try_send i try_receive. Z robust
# mutexem proces zabity z nim w reku zostawia stan, ktory nastepne zajecie
# zglasza od razu wyjatkiem not_recoverable. Bez robust mutexa Boost bierze
# spin_mutex (Darwin) i nastepne zajecie krecilo sie bez konca: martwy klient
# zatrzymywal emisje w watku przetwarzania albo odbior komend, az do restartu
# serwera. Z makrami ponizej zajecie konczy sie po RDB_IPC_LOCK_TIMEOUT_MS
# wyjatkiem timeout_when_locking_error, ktory ipcServer.cpp obsluguje tak samo
# jak not_recoverable.
#
# Warunek pochodzi z proby (RDB_HAS_ROBUST_MUTEX), nie z nazwy systemu.
# Platforma z robust mutexem makr nie dostaje, wiec Boost kompiluje sie na niej
# tak jak dotad.
#
# Makra zmieniaja tresc funkcji inline w naglowkach Boosta, wiec musza byc te
# same w KAZDEJ jednostce kompilacji: w silniku, xqry, testach i module Pythona.
# Dlatego stoja tutaj, przed pierwszym add_subdirectory, a nie przy jednym celu:
# ustawione tylko w czesci celow lamalyby ODR bez ostrzezenia kompilatora i
# konsolidatora.
#
# Limit to jednorazowy przestoj toru emisji na martwego klienta; potem jego
# kolejka jest porzucana. Klient zatrzymany z muteksem w reku (SIGSTOP,
# debugger) na dluzej niz limit zostanie uznany za martwego i straci kolejke.
# Muteks jest trzymany tylko przez czas kopiowania jednego komunikatu, wiec
# domyslne 200 ms zostawia zapas na wywlaszczenie wlasciciela. Wartosc domyslna
# Boosta, 10 s, oznaczalaby 10 s przestoju slotu.
set(RDB_IPC_LOCK_TIMEOUT_MS
    200
    CACHE
      STRING
      "Limit czasu (ms) zajecia muteksu kolejki Boost.Interprocess na platformie bez robust mutexa"
)

# Ta sama galaz na platformie Z robust mutexem: Boost budowany z emulacja ogolna
# bierze spin_mutex jak na Darwinie, wiec obsluge martwego klienta bez robust
# mutexa da sie sprawdzic na Linuksie (ut_ipcServer). Opcja obejmuje wszystkie
# cele z tego samego powodu co makra limitu. Uzycie: scripts/buildrdb.sh debug
# -DRDB_IPC_GENERIC_EMULATION=ON
option(
  RDB_IPC_GENERIC_EMULATION
  "Build Boost.Interprocess locks as the generic spin emulation (the path of platforms without robust mutexes); NOT for production"
  OFF)
if(RDB_IPC_GENERIC_EMULATION)
  add_compile_definitions(BOOST_INTERPROCESS_FORCE_GENERIC_EMULATION)
  message(
    WARNING
      "RDB_IPC_GENERIC_EMULATION=ON - Boost.Interprocess locks are spin mutexes; NOT a production build."
  )
endif()
if(RDB_IPC_GENERIC_EMULATION OR NOT RDB_HAS_ROBUST_MUTEX)
  if(NOT RDB_IPC_LOCK_TIMEOUT_MS MATCHES "^[1-9][0-9]*$")
    message(
      FATAL_ERROR
        "RDB_IPC_LOCK_TIMEOUT_MS='${RDB_IPC_LOCK_TIMEOUT_MS}' nie jest dodatnia liczba calkowita milisekund. Bez limitu martwy klient zatrzymuje serwer na platformie bez robust mutexa (#410)."
    )
  endif()
  add_compile_definitions(
    BOOST_INTERPROCESS_ENABLE_TIMEOUT_WHEN_LOCKING
    BOOST_INTERPROCESS_TIMEOUT_WHEN_LOCKING_DURATION_MS=${RDB_IPC_LOCK_TIMEOUT_MS}
  )
  message(
    STATUS
      "Limit zajecia muteksu kolejek IPC: ${RDB_IPC_LOCK_TIMEOUT_MS} ms (brak robust mutexa albo RDB_IPC_GENERIC_EMULATION)"
  )
else()
  message(STATUS "Limit zajecia muteksu kolejek IPC: wylaczony (robust mutex)")
endif()

# Za ostatnia proba kompilacyjna: --coverage w CMAKE_CXX_FLAGS przeszedlby do
# try_compile, a proby maja odpowiadac za build wysylkowy (patrz
# include(PlatformChecks)).
if(ENABLE_COVERAGE)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} --coverage")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} --coverage")
endif()

# cmake --preset conan-debug -DENABLE_COVERAGE=ON cd build/Debug ninja clean &&
# ninja ctest cd ../.. gcovr --root . --filter 'src/' --gcov-executable gcov-14
# --exclude '.*\.antlr.*' build/Debug --html-details coverage/coverage.html
# --xml coverage/coverage.xml --print-summary

# Oznacz wszystkie importowane targety (Conan) jako systemowe - clang-tidy z
# SystemHeaders:false pomija ich nagłówki (brak ostrzeżeń i notatek z .conan2/).
get_property(
  _imported_targets
  DIRECTORY .
  PROPERTY IMPORTED_TARGETS)
foreach(_target ${_imported_targets})
  if(TARGET ${_target})
    get_target_property(_inc ${_target} INTERFACE_INCLUDE_DIRECTORIES)
    if(_inc)
      set_target_properties(
        ${_target} PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc}")
    endif()
  endif()
endforeach()

# Na Linuksie osobny cel test-valgrind wymaga narzedzia. Na Apple Silicon straz
# pamieci przechodzi na sanitizery (RDB_SANITIZE). REQUIRED zostaje, choc `ninja
# test` valgrinda nie uzywa: bez niego cel test-valgrind po cichu by nie
# powstal, a lokalny przebieg pamieci jest obowiazkowy przed kazdym commitem
# (scripts/pre-handoff.py) - brak narzedzia ma zatrzymac konfiguracje, a nie
# zdjac kontrole.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_program(PROG_VALGRIND valgrind REQUIRED)
else()
  find_program(PROG_VALGRIND valgrind)
endif()
if(PROG_VALGRIND)
  message(STATUS "Memory checker: ${PROG_VALGRIND}")
else()
  message(STATUS "Memory checker: brak - uzyj -DRDB_SANITIZE=address,undefined")
endif()

if(DEFINED antlr4_PACKAGE_FOLDER_DEBUG)
  set(antlr4Path ${antlr4_PACKAGE_FOLDER_DEBUG})
else()
  set(antlr4Path ${antlr4_PACKAGE_FOLDER_RELEASE})
endif()

if(DEFINED openjdk_BIN_DIRS_DEBUG)
  set(javaPath ${openjdk_BIN_DIRS_DEBUG})
else()
  set(javaPath ${openjdk_BIN_DIRS_RELEASE})
endif()

# message(STATUS "CMAKE_PREFIX_PATH: ${CMAKE_PREFIX_PATH}") message(STATUS
# "antlr4Path: ${antlr4Path}") message(STATUS "javaPath: ${javaPath}")

include(CTest)
enable_testing()

file(WRITE ${CMAKE_BINARY_DIR}/CTestCustom.cmake
     "set(CTEST_PARALLEL_LEVEL 0)\n")

include_directories(
  ${Boost_INCLUDE_DIR}
  ${Boost_LIBRARY_DIRS}
  ${spdlog_INCLUDE_DIR}
  ${fmt_INCLUDE_DIR}
  ${magic_enum_INCLUDE_DIR}
  ${antlr4-runtime_INCLUDE_DIR}
  ${PROJECT_BINARY_DIR}/generated # config.h, serviceDefaults.h, probeConfig.h -
                                  # per katalog build
  src/include)

# toml++ jako include SYSTEMOWY (-isystem) - wycisza ostrzeżenia z jego
# nagłówków (np. -Wdeprecated-literal-operator pod C++23). To kod zewnętrzny,
# header-only, nie chcemy go diagnozować jak własnego (-I).
include_directories(SYSTEM ${tomlplusplus_INCLUDE_DIR})

link_directories(${Boost_LIBRARY_DIRS})

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # compileCommands req. from
                                      # .vsccode/c_cpp_properties.json

# Jedno źródło prawdy dla kanonicznego pliku zapytań serwisu. Podstawiane
# (configure_file) do: jednostki systemd (ExecStart), nagłówka serviceDefaults.h
# (domyślna wartość AppConfig) oraz postinst (utworzenie pliku). Dystrybutor
# może nadpisać -D...
set(RETRACTOR_QUERY_FILE
    "/etc/retractor/startup.rql"
    CACHE
      PATH
      "Kanoniczny plik zapytań serwisu xretractor (ExecStart / fallback AppConfig)"
)

# API klienckie (api/) jest rozwijane i testowane RAZEM z silnikiem, ale nie
# WEWNATRZ niego: zaden cel z src/ nie linkuje niczego z api/. Katalog jest
# konfigurowany zawsze (koszt konfiguracji, nie budowania); z `all`, z `ninja
# install` i z pakietu wypada dwiema osobnymi drogami ponizej. Wejscia opt-in:
# install-withapi, test-api oraz -DRDB_WITH_API=ON dla cpack.
#
# api/cpp jest tez samodzielnym projektem (README opisuje add_subdirectory z
# obcego drzewa), wiec decyzja o komponencie nalezy do NAS, nie do niego:
# przekazujemy ja zmienna, ktora u samodzielnego konsumenta jest pusta.
set(RDB_API_INSTALL_COMPONENT COMPONENT api EXCLUDE_FROM_ALL)
add_subdirectory(api/cpp)

# EXCLUDE_FROM_ALL na celach, nie na katalogu: add_subdirectory z opcja
# EXCLUDE_FROM_ALL odcina rowniez reguly install() od nadrzednego
# cmake_install.cmake, przez co `cmake --install --component api` nie mialby
# czego zainstalowac.
set_target_properties(rdb_client rdb_api_json rdb_monitor
                      PROPERTIES EXCLUDE_FROM_ALL TRUE)
add_subdirectory(src)
add_subdirectory(scripts)
add_subdirectory(tools/rql2svg)
add_subdirectory(test)

option(RDB_WITH_API "Dolacz API klienckie (api/) do pakietow cpack" OFF)

# Etykiety pozostaja w rejestrze CTest, ale wypadaja z domyslnego `ninja test`.
# Osobne cele uruchamiaja je przez -L; DISABLED uniemozliwiloby taki wybor.
set(RDB_DEFAULT_EXCLUDED_LABELS "valgrind")
if(NOT RDB_WITH_API)
  string(APPEND RDB_DEFAULT_EXCLUDED_LABELS "|api")
endif()
# Wbudowany cel Ninja sklada komende powloki bez cytowania argumentow ctest.
# Cytaty musza byc czescia wartosci, inaczej `|` staje sie potokiem powloki.
list(APPEND CMAKE_CTEST_ARGUMENTS -LE "'${RDB_DEFAULT_EXCLUDED_LABELS}'")

if(PROG_VALGRIND)
  add_custom_target(
    test-valgrind
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${CMAKE_BINARY_DIR}/test -L
            valgrind --output-on-failure --parallel 4
    COMMENT "Testy pamieci pod Valgrindem (lokalnie)"
    USES_TERMINAL)
  # Rekonfiguracja test/CMakeLists.txt usuwa binaria UnitTest z drzewa budowy.
  # Ninja odbuduje brakujace lub nieaktualne cele przed wywolaniem CTest.
  get_property(
    _rdb_unit_test_targets
    DIRECTORY ${CMAKE_SOURCE_DIR}/test/UnitTest
    PROPERTY BUILDSYSTEM_TARGETS)
  add_dependencies(test-valgrind ${_rdb_unit_test_targets})
endif()

# `ninja install-withapi` - jedyne wejscie, ktore instaluje API. Zaleznosci
# gwarantuja zbudowanie silnika i celow API przed instalacja; dwa wywolania
# `cmake --install` odpowiadaja komponentowi domyslnemu i komponentowi `api`.
add_custom_target(
  install-withapi
  COMMAND ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --component api
  COMMENT "Instalacja silnika wraz z API klienckim (komponent api)")
add_dependencies(
  install-withapi
  xretractor
  xqry
  xtrdb
  rdb_client
  rdb_api_json
  rdb_monitor)

# `ninja test-api` - testy API, budowane i uruchamiane wylacznie na zadanie.
# Raport JUnit w api-results/ (poza test/, ktore CI zbiera osobno) czyta krok
# store_test_results po `API client tests` w .circleci/config.yml.
add_custom_target(
  test-api
  COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/api-results
  COMMAND
    ${CMAKE_CTEST_COMMAND} --test-dir ${CMAKE_BINARY_DIR} -L api
    --output-on-failure --output-junit
    ${CMAKE_BINARY_DIR}/api-results/test_results.xml
  COMMENT "Testy API klienckiego (ctest -L api)")
add_dependencies(test-api xretractor xqry test_api_client test_api_spawn)

include(InstallRequiredSystemLibraries)

# Generatory pakietow zaleza od systemu. .deb ma sens wylacznie tam, gdzie
# istnieje dpkg i systemd; poza Linuksem zostaje przenosne archiwum, ktore
# rozpakowuje sie w prefiksie i nie udaje pakietu systemowego.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(CPACK_GENERATOR "DEB;TGZ")
else()
  set(CPACK_GENERATOR "TGZ")
endif()
# Pakiet ZRODLOWY jest wylaczony. Nie bylo dla niego odbiorcy, a jego zawartosc
# byla nieprawdziwa: wpisy CPACK_SOURCE_IGNORE_FILES to regexy na pelnej
# sciezce, wiec `/lib/` wycinalo `src/rdb/lib/` i `src/retractor/lib/` - 84
# pliki rdzenia silnika wraz z obiema gramatykami - a `README.md` wycinalo kazdy
# README na kazdej glebokosci. Test pakowania tego nie lapal, bo sprawdzal
# wylacznie NIEOBECNOSC artefaktow, nigdy obecnosc zrodel.
#
# Wylaczenie musi byc jawne. Samo usuniecie CPACK_SOURCE_GENERATOR wlacza
# domyslne generatory CPacka (TBZ2, TGZ, TXZ, TZ) - bez listy ignorowanych
# spakowalyby cale `build/`. Te opcje czyta include(CPack) nizej; CMP0077 (NEW
# od cmake_minimum_required powyzej) sprawia, ze option() honoruje ustawiona tu
# zmienna. Przywrocenie pakietu zrodlowego to osobne zadanie: wymaga
# zakotwiczonych wzorcow i asercji POZYTYWNEJ w tescie pakowania.
set(CPACK_SOURCE_RPM OFF)
set(CPACK_SOURCE_TBZ2 OFF)
set(CPACK_SOURCE_TGZ OFF)
set(CPACK_SOURCE_TXZ OFF)
set(CPACK_SOURCE_TZ OFF)
set(CPACK_SOURCE_ZIP OFF)

# Prefiks /usr dla pakietow BINARNYCH (DEB i TGZ): binaria -> /usr/bin,
# jednostka systemd -> /usr/lib/systemd/system (sciezka rozpoznawana przez
# systemd). TGZ rozpakowany w / daje te same sciezki.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
else()
  # Poza Linuksem /usr jest zarezerwowane dla systemu (na macOS chroni je SIP),
  # a konwencja dla oprogramowania spoza dystrybucji to /usr/local.
  set(CPACK_PACKAGING_INSTALL_PREFIX "/usr/local")
endif()

# Jednostka systemd dla xretractor: ExecStart wskazuje realną ścieżkę binarium w
# pakiecie (prefiks + bindir). Generowana z szablonu .in.
#
# Wylacznie na Linuksie. Jednostka .service jest formatem systemd i poza nim nie
# ma odbiorcy: macOS uruchamia uslugi przez launchd (plist w LaunchDaemons), a
# wstawienie pliku do <prefiks>/lib/systemd/system byloby smieciem w pakiecie.
set(RETRACTOR_BIN "${CPACK_PACKAGING_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Conan mapuje CMAKE_INSTALL_LIBEXECDIR na bin; pomocnik jednostki ma wlasne
  # miejsce w pakiecie, obok pozostalych plikow uslugi, poza publicznym CLI.
  set(RETRACTOR_SERVICE_HELPER_DIR "libexec/retractordb")
  set(RETRACTOR_LIBEXEC
      "${CPACK_PACKAGING_INSTALL_PREFIX}/${RETRACTOR_SERVICE_HELPER_DIR}")
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/systemd/xretractor.service.in
    ${CMAKE_BINARY_DIR}/xretractor.service @ONLY)
  install(
    FILES ${CMAKE_BINARY_DIR}/xretractor.service
    DESTINATION lib/systemd/system
    COMPONENT service)
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/systemd/xretractor-stop-post.sh
    ${CMAKE_BINARY_DIR}/xretractor-stop-post COPYONLY)
  install(
    PROGRAMS ${CMAKE_BINARY_DIR}/xretractor-stop-post
    DESTINATION ${RETRACTOR_SERVICE_HELPER_DIR}
    COMPONENT service)
endif()

# Pakiet zawiera wspolne noty obok licencji projektu. Zmiana ktoregokolwiek
# pliku zrodlowego ma odswiezyc wynik przy nastepnej budowie Ninja.
set(RDB_ENGINE_NOTICES "${CMAKE_CURRENT_SOURCE_DIR}/src/THIRD-PARTY-NOTICES.md")
set_property(
  DIRECTORY
  APPEND
  PROPERTY CMAKE_CONFIGURE_DEPENDS "${RDB_ENGINE_NOTICES}")
file(READ "${RDB_ENGINE_NOTICES}" RDB_THIRD_PARTY_NOTICES)
if(RDB_RQL2SVG)
  set(RDB_RQL2SVG_NOTICES
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/rql2svg/THIRD-PARTY-NOTICES.md")
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${RDB_RQL2SVG_NOTICES}")
  file(READ "${RDB_RQL2SVG_NOTICES}" RDB_RQL2SVG_NOTICES_TEXT)
  string(APPEND RDB_THIRD_PARTY_NOTICES "\n---\n\n${RDB_RQL2SVG_NOTICES_TEXT}")
endif()
set(RDB_PACKAGED_NOTICES "${CMAKE_CURRENT_BINARY_DIR}/THIRD-PARTY-NOTICES.md")
file(WRITE "${RDB_PACKAGED_NOTICES}" "${RDB_THIRD_PARTY_NOTICES}")
install(
  FILES ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE "${RDB_PACKAGED_NOTICES}"
  DESTINATION share/doc/retractordb
  COMPONENT portable)
install(
  FILES ${CMAKE_CURRENT_SOURCE_DIR}/packaging/config/retractor.toml
  DESTINATION share/retractordb
  COMPONENT portable)

# Przykładowa konfiguracja: instalowana jako .example, NIGDY jako żywy plik -
# nie nadpisuje konfiguracji administratora. DESTINATION jest WZGLĘDNY (pod
# prefiks /usr → /usr/share/retractordb), bo bezwzględny /etc łamie staging
# cpack (próba zapisu do realnego /etc). Na Debianie postinst kopiuje przykład
# do /etc/retractor.
#
# COMPONENT service + EXCLUDE_FROM_ALL: pliki .example trafiają WYŁĄCZNIE do
# pakietu (cpack), a deweloperski `ninja install`/`cmake --install` do ~/.local
# je pomija. Komponent 'service' jest jawnie wymieniony w CPACK_COMPONENTS_ALL
# poniżej, więc cpack i tak go dołącza.
install(
  FILES ${CMAKE_CURRENT_SOURCE_DIR}/packaging/config/retractor.toml.example
        ${CMAKE_CURRENT_SOURCE_DIR}/packaging/config/service.env.example
  DESTINATION share/retractordb
  COMPONENT service
  EXCLUDE_FROM_ALL)

# Skrypty maintainer DEB: tworzą usera 'retractor' i włączają jednostkę (enable,
# bez natychmiastowego startu). postinst generowany z .in (podstawienie
# @RETRACTOR_QUERY_FILE@), by ścieżka pliku zapytań pochodziła z tego samego
# źródła co ExecStart jednostki.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  configure_file(${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postinst.in
                 ${CMAKE_BINARY_DIR}/debian/postinst @ONLY)
  set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
      "${CMAKE_BINARY_DIR}/debian/postinst;${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postrm"
  )
endif()

# Komponenty pakietu: 'portable' zawiera programy (z rql2svg), a 'service'
# jednostke systemd i pliki .example oznaczone EXCLUDE_FROM_ALL. Pliki
# EXCLUDE_FROM_ALL trafiają do pakietu TYLKO przy włączonym component-install
# (DEB/ARCHIVE) i jawnym wymienieniu komponentu w CPACK_COMPONENTS_ALL - w
# trybie monolitycznym cpack je pomija. GROUPING=ALL_COMPONENTS_IN_ONE scala oba
# komponenty z powrotem w jeden .deb/.tar.gz (nie rozbija na pakiety
# per-komponent).
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_ARCHIVE_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_GROUPING ALL_COMPONENTS_IN_ONE)
# Komponent 'service' niesie jednostke systemd i pliki .example dla /etc - obie
# rzeczy istnieja tylko na Linuksie, wiec poza nim pakiet ma sam 'portable'.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(CPACK_COMPONENTS_ALL portable service)
else()
  set(CPACK_COMPONENTS_ALL portable)
endif()
# Komponent 'api' dopisywany tylko przy -DRDB_WITH_API=ON. Cpack ustala
# zawartosc pakietu na etapie konfiguracji, wiec tego jednego wejscia nie da sie
# zastapic celem ninja - bez tej flagi API nigdy nie trafia do .deb/.tar.gz.
if(RDB_WITH_API)
  list(APPEND CPACK_COMPONENTS_ALL api)
endif()

set(CPACK_PACKAGE_NAME "retractordb")
set(CPACK_PACKAGE_VERSION
    "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}"
)
set(CPACK_PACKAGE_VENDOR "Michal Widera")
set(CPACK_PACKAGE_CONTACT "michal@widera.com.pl")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "RetractorDB")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_PACKAGE_FILE_NAME
    "${CPACK_PACKAGE_NAME}-${CPACK_PACKAGE_VERSION}-${CMAKE_SYSTEM_NAME}")

include(CPack) # include after setting variables above to take effect

# Znacznik systemu w nazwie paczki przenosnej. Wczesniej wpisany na sztywno jako
# "linux", co na innym systemie dawaloby archiwum Mach-O z nazwa obiecujaca ELF.
string(TOLOWER "${CMAKE_SYSTEM_NAME}" RDB_PACKAGE_OS_TAG)

# Archiwum CLI mozna instalowac w ~/.local albo /usr/local. Zawiera programy
# xretractor, xqry, xtrdb i rql2svg w bin/ bez sciezek systemd. CPack pakuje
# binaria z tej konfiguracji; dla AArch64 trzeba najpierw zbudowac osobna
# konfiguracje. Wydanie zawiera rql2svg, wiec przy RDB_RQL2SVG=OFF cel odmawia.
if(RDB_RQL2SVG)
  set(RDB_PACKAGE_PORTABLE_RQL2SVG rql2svg)
  set(RDB_PACKAGE_PORTABLE_GUARD)
else()
  set(RDB_PACKAGE_PORTABLE_RQL2SVG)
  set(RDB_PACKAGE_PORTABLE_GUARD
      COMMAND
      ${CMAKE_COMMAND}
      -E
      echo
      "package-portable: wydanie wymaga rql2svg - konfiguruj z -DRDB_RQL2SVG=ON"
      COMMAND
      ${CMAKE_COMMAND}
      -E
      false)
endif()
add_custom_target(
  package-portable
  ${RDB_PACKAGE_PORTABLE_GUARD}
  COMMAND
    ${CMAKE_CPACK_COMMAND} -G TGZ --config ${CMAKE_BINARY_DIR}/CPackConfig.cmake
    -D CPACK_COMPONENTS_ALL=portable -D CPACK_PACKAGING_INSTALL_PREFIX=/ -D
    CPACK_PACKAGE_FILE_NAME=retractordb-${CPACK_PACKAGE_VERSION}-${RDB_PACKAGE_OS_TAG}-${CMAKE_SYSTEM_PROCESSOR}-portable
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  DEPENDS xretractor xqry xtrdb ${RDB_PACKAGE_PORTABLE_RQL2SVG})

# Lokalna budowa ARM64 przez Docker. Cel nie nalezy do all, test ani jobow CI.
# Skrypt sprawdza architekture ELF wszystkich programow w paczce.
add_custom_target(
  package-portable-arm64
  COMMAND ${CMAKE_SOURCE_DIR}/scripts/release_package/package-portable-arm64.sh
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
