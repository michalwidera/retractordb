# Przestrzenie nazw dla rownoczesnych testow integracyjnych.
#
# Uruchomienie xretractora zajmuje cztery zasoby globalne DLA MASZYNY, a nie dla
# katalogu roboczego: plik blokady instancji, obiekty IPC w /dev/shm, plik logu
# w katalogu tymczasowym i slot na magistrali xrdbbus. Ostatni z nich decyduje,
# bo magistrala wymusza rozlacznosc nazw strumieni miedzy WSZYSTKIMI zywymi
# instancjami, a nazwy powtarzaja sie w testach masowo (`core0` w czternastu
# katalogach, `src` w trzynastu, `dst` w jedenastu). Osobne katalogi robocze nie
# pomagaja: drugi rownoczesny start odpada z ClaimStatus::Conflict.
#
# RDB_NAMESPACE (servername::environmentNamespace) rozdziela wszystkie cztery
# naraz - nadaje instancji nazwe, przez co blokada i obiekty IPC dostaja sufiks,
# i dokleja sie do nazwy segmentu magistrali (bus::segmentName). Wlasny TMPDIR
# odsuwa plik blokady i logi.
#
# Pula, a nie jedna przestrzen na katalog, bo kazdy zywy serwer trzyma w
# /dev/shm okolo 5,1 MiB: segment magistrali swojej przestrzeni (~2 MiB, kasuje
# go ostatni proces, ktory go mapuje - bus.hpp), kolejke komend (~1 MiB) i
# segment odpowiedzi (~2 MiB). Szesnascie przestrzeni to wiec do ~83 MiB naraz
# niezaleznie od liczby katalogow, plus segmenty testow jednostkowych spoza
# puli. Zmierzone 2026-10-24 (#574): CircleCI (executor large) ma /dev/shm 48
# GiB i miesci to z zapasem; przy 64 MiB (domyslnym dockera) juz nie - szczyt 63
# MiB w pierwszych sekundach `ctest -j 20` i kilkadziesiat porazek, kazda jawna
# (odmowa startu "shared memory too small" albo "No space left on device").
# Szesnascie to nadal wiecej rownoczesnych serwerow, niz ctest uruchamia naraz
# (do 15 przy `ctest -j 36`, jak w CI).
#
# Nazwa z puli niesie skrot sciezki drzewa budowy (it09_fe75). Obiekty IPC sa
# wspolne dla maszyny, wiec przy samym it09 dwa drzewa testowane obok siebie
# (np. Debug i floor ablacji) zabieraly sobie serwery: 37 z 423 i 76 z 569
# testow czerwonych (#746). Cztery cyfry, bo na Darwinie nazwa instancji wchodzi
# do nazw obiektow IPC doslownie tylko do 11 znakow (ipc::serverNameToken), a
# testy szukaja tych obiektow po nazwie i doklejaja do niej do dwoch znakow
# (ipc_security: "-b"). Dwa przebiegi TEGO SAMEGO drzewa nadal sie wykluczaja:
# dziela katalogi robocze.
#
# Stale ida do pamieci podrecznej, a nie do zmiennych katalogu: makro jest
# globalne od chwili zdefiniowania, wiec wolaja je takze katalogi dodane pozniej
# (UnitTest, ScriptTest, samo test/CMakeLists.txt), gdzie zmienne tego katalogu
# juz nie istnieja.
set(IT_NAMESPACE_POOL_SIZE
    16
    CACHE INTERNAL "liczba przestrzeni nazw testow integracyjnych")
string(MD5 _it_tree_digest "${CMAKE_BINARY_DIR}")
string(SUBSTRING "${_it_tree_digest}" 0 4 _it_tree_digest)
set(IT_NAMESPACE_TREE
    ${_it_tree_digest}
    CACHE INTERNAL "skrot sciezki drzewa budowy w nazwie przestrzeni")
unset(_it_tree_digest)
set(IT_NAMESPACE_ROOT
    ${CMAKE_CURRENT_BINARY_DIR}/.namespaces
    CACHE INTERNAL "katalog tymczasowy przestrzeni nazw")
set(IT_TREE_ROOT
    ${CMAKE_CURRENT_SOURCE_DIR}
    CACHE INTERNAL "korzen drzewa testow integracyjnych")
set_property(GLOBAL PROPERTY IT_NAMESPACE_NEXT 0)
# Poczatek polecenia testu, ktory uzywa nazw globalnych maszyny: zamek wspolny
# dla wszystkich drzew budowy (uzasadnienie w machine_lock.py). Dostaja go
# katalogi IT_NO_NAMESPACE (makro nizej) i szeregowe testy jednostkowe
# (UnitTest).
set(IT_MACHINE_LOCK
    python3 ${CMAKE_CURRENT_BINARY_DIR}/machine_lock.py
    CACHE INTERNAL "opakowanie testow na nazwach globalnych maszyny")

# Testy integracyjne wolaja xretractor / xqry / xtrdb GOLA NAZWA, czyli z PATH-u
# - i celowo, bo sprawdzaja binarium ZAINSTALOWANE, a nie to z drzewa budowy
# (patrz CONTRIBUTING.md). Katalog instalacji (${CMAKE_INSTALL_PREFIX}/bin,
# domyslnie ~/.local/bin) nie zawsze jest jednak w PATH - na macOS i w powloce
# nielogowanej zwykle go nie ma - i wtedy WSZYSTKIE te testy padaja na "command
# not found", bez zwiazku z tym, co badaja.
#
# Dlatego katalog instalacji jest DOPISYWANY NA KONIEC PATH-u w chwili
# uruchomienia testu (ENVIRONMENT_MODIFICATION, path_list_append w makrze
# ponizej). Pierwsza wersja (a0082a34) wpisywala do testu PATH zamrozony w
# chwili konfiguracji, z instalacja Z PRZODU, i przez to nadpisywala kazdy PATH
# ustawiony swiadomie przez uruchamiajacego - m.in. `buildrdb.sh coverage`,
# ktory kieruje testy na binaria z drzewa budowy, zeby zebrac z nich pokrycie.
# Teraz o wyborze binarki decyduje PATH uruchamiajacego, tak jak przed portem, a
# katalog instalacji jest tylko ostatnia pozycja, gdy tamten PATH nie zna
# zadnej.

# Opakowanie valgrindem dla tych testow integracyjnych, ktore sprawdzaja nie
# tylko wynik, ale i czystosc pamieci silnika. PUSTE tam, gdzie valgrinda nie ma
# (Apple silicon nie ma go i miec nie bedzie). Testy -vg-* (etykieta valgrind)
# nie biegna tam wtedy w `ninja test` ani w test-valgrind, ktorego bez valgrinda
# nie ma; wykonuje je tylko jawne `ctest` (pelne albo -L valgrind) - bez
# opakowania, czyli sprawdzaja samo zachowanie, a straz pamieci przechodzi na
# konfiguracje z -DRDB_SANITIZE=address,undefined. Lepsze to niz "command not
# found" w dziewieciu testach, ktore z pamiecia nie maja nic wspolnego.
if(PROG_VALGRIND)
  set(IT_VALGRIND
      ${PROG_VALGRIND} --vgdb=no --error-exitcode=1 --leak-check=full
      --suppressions=${CMAKE_CURRENT_SOURCE_DIR}/../valgrind.supp
      CACHE INTERNAL "opakowanie valgrindem dla testow integracyjnych")
else()
  set(IT_VALGRIND
      ""
      CACHE INTERNAL "opakowanie valgrindem dla testow integracyjnych")
endif()

# Podkladki .vgshim/{xretractor,xqry,xtrdb} dla wariantow -vg- calych
# scenariuszy (it_add_vg_test nizej). Valgrind sprawdza kod silnika, a nie
# testy: wariant dostaje ten scenariusz, ktory jako jedyny prowadzi przez kod
# niewidziany przez kopie ut_*-valgrind, i wtedy pod valgrindem ma biec KAZDY
# program projektu, ktory scenariusz uruchamia - takze xqry i xtrdb, ktore w
# starszych testach -vg- biegly obok valgrinda (pomiar 2026-11-28: 279 z 848
# wierszy "pokrytych" przez tamte testy szlo spoza valgrinda). Wywolanie z nazwy
# trafia na podkladke przez PATH, wywolanie sciezka z drzewa budowy wariant
# zapisuje jako ${IT_VG_SHIM}/<program>. Podkladka uruchamia binarium z drzewa
# budowy, nie zainstalowane. --child-silent-after-fork wycisza dzieci po fork
# (komenda `system` xtrdb, procesy pomocnicze uslugi): ich logi nie maja
# podsumowania, bo dziecko od razu wykonuje exec, i myliloby to vg_check.sh.
set(IT_VG_SHIM
    ${CMAKE_CURRENT_BINARY_DIR}/.vgshim
    CACHE INTERNAL "katalog podkladek valgrinda dla wariantow -vg-")
set(IT_VG_CHECK
    ${CMAKE_CURRENT_BINARY_DIR}/vg_check.sh
    CACHE INTERNAL "straznik logow valgrinda dla wariantow -vg-")
# Termin odpowiedzi serwera dla xqry w wariantach -vg-: 10 s zamiast domyslnych
# 3 s. Pierwszy plan swiezo uruchomionej uslugi serwer pod valgrindem parsuje i
# kompiluje ok. 1,4 s na szybkim PC; na CI trwalo to raz ponad 3 s i klient
# konczyl sie przed odpowiedzia (job 1478). Wariant sprawdza pamiec, a termin
# domyslny zostaje w zwyklych testach tych samych scenariuszy.
set(IT_VG_CONFIG
    ${CMAKE_CURRENT_BINARY_DIR}/.vgconfig
    CACHE INTERNAL "katalog konfiguracji (XDG) dla wariantow -vg-")
file(WRITE ${IT_VG_CONFIG}/retractor/retractor.toml
     "[ipc]\nclient_response_max_fails = 1000\n")
string(JOIN " " _it_vg_command ${IT_VALGRIND})
foreach(_it_vg_program xretractor xqry xtrdb)
  if(IT_VALGRIND)
    set(_it_vg_exec
        "exec ${_it_vg_command} --child-silent-after-fork=yes --log-file=\"\${RDB_VG_LOG_DIR:?}/${_it_vg_program}.%p.log\" $<TARGET_FILE:${_it_vg_program}> \"$@\""
    )
  else()
    set(_it_vg_exec "exec $<TARGET_FILE:${_it_vg_program}> \"$@\"")
  endif()
  file(
    GENERATE
    OUTPUT ${IT_VG_SHIM}/${_it_vg_program}
    CONTENT
      "#!/bin/bash\n# Wygenerowane przez test/IntegrationTest/CMakeLists.txt.\n${_it_vg_exec}\n"
      FILE_PERMISSIONS
      OWNER_READ
      OWNER_WRITE
      OWNER_EXECUTE
      GROUP_READ
      GROUP_EXECUTE
      WORLD_READ
      WORLD_EXECUTE)
endforeach()
unset(_it_vg_command)
unset(_it_vg_exec)

macro(add_test)
  # Poza drzewem IntegrationTest makro ma byc przezroczyste - testy jednostkowe
  # i skryptowe rzadza sie wlasnymi zasadami i nie startuja silnika przez to
  # makro.
  string(FIND "${CMAKE_CURRENT_SOURCE_DIR}" "${IT_TREE_ROOT}" _it_in_tree)
  if(_it_in_tree EQUAL 0 AND IT_NO_NAMESPACE)
    # Podstawienie w napisie, a nie operacja na liscie: `set(x ${ARGV})` gubi
    # `\;` i tnie skrypt po `-c` na kawalki (harness_command_integrity).
    string(REPLACE ";COMMAND;" ";COMMAND;${IT_MACHINE_LOCK};" _it_args
                   "${ARGV}")
    if(_it_args STREQUAL "${ARGV}")
      message(FATAL_ERROR "add_test bez COMMAND w katalogu IT_NO_NAMESPACE")
    endif()
    _add_test(${_it_args})
  else()
    _add_test(${ARGV})
  endif()
  cmake_parse_arguments(_at "" "NAME" "" ${ARGV})
  if(_at_NAME)
    set(_it_test_name ${_at_NAME})
  else()
    set(_it_test_name ${ARGV0})
  endif()

  if(_it_in_tree EQUAL 0)
    # Konfiguracja operatora nie moze zmieniac wyniku testow. Scenariusze
    # konfiguracji moga ustawic wlasny XDG_CONFIG_HOME wewnatrz skryptu.
    # RDB_SANITIZE mowi skryptowi, ze programy maja sanitizer: ASan nie znosi
    # `ulimit -v` (rezerwacja pamieci cienia), a LeakSanitizer - ptrace.
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/.config")
    # Jawne proby pamieci maja osobny cel; nazwy -vg-* sa ich konwencja.
    if(_it_test_name MATCHES "-vg-")
      set_tests_properties(${_it_test_name} PROPERTIES LABELS valgrind)
    endif()
    if(IT_NO_NAMESPACE)
      # Katalog badajacy tozsamosc globalna maszyny: instancja bezimienna albo
      # nazwy nadawane przez sam scenariusz (alfa, beta, ...). Przestrzen nazw
      # zmienilaby tu przedmiot badania, wiec zamiast niej zostaje wylacznosc na
      # czas testu: RUN_SERIAL w tym przebiegu, IT_MACHINE_LOCK miedzy
      # przebiegami.
      #
      # Probowany byl slabszy srodek - wspolny RESOURCE_LOCK zamiast RUN_SERIAL,
      # bo z testem w przestrzeni nazw taki test nie dzieli zadnego zasobu. Nie
      # dal nic mierzalnego (94,65 s wobec 94,34 s: ogon i tak konczy sie po
      # najdluzszym tescie jednostkowym), a multiserver_routing mierzy czas
      # `--bus` z progiem 1 s, wiec obciazenie sasiadow moglo mu tylko
      # zaszkodzic. Zostaje mocniejsza gwarancja.
      set_tests_properties(
        ${_it_test_name}
        PROPERTIES
          RUN_SERIAL
          TRUE
          FIXTURES_REQUIRED
          it_provenance
          ENVIRONMENT_MODIFICATION
          "PATH=path_list_append:${CMAKE_INSTALL_PREFIX}/bin;XDG_CONFIG_HOME=set:${CMAKE_CURRENT_BINARY_DIR}/.config;RDB_SANITIZE=set:${RDB_SANITIZE}"
      )
    else()
      # Przydzial jest per KATALOG, nie per test. Makro jest wolane wielokrotnie
      # w jednym CMakeLists, a testy jednego katalogu i tak nie moga biec obok
      # siebie: dziela katalog roboczy i podkatalog magazynu (`temp/`), wiec
      # pisza po tych samych artefaktach. RESOURCE_LOCK na nazwie przestrzeni
      # zalatwia oba wykluczenia naraz - wewnatrz katalogu i miedzy katalogami,
      # ktore trafily na ten sam slot puli. Makro nie tworzy zakresu, wiec
      # _it_namespace zostaje ustawione dla calego CMakeLists tego katalogu.
      if(NOT DEFINED _it_namespace)
        get_property(_it_slot GLOBAL PROPERTY IT_NAMESPACE_NEXT)
        math(EXPR _it_next "(${_it_slot} + 1) % ${IT_NAMESPACE_POOL_SIZE}")
        set_property(GLOBAL PROPERTY IT_NAMESPACE_NEXT ${_it_next})
        if(_it_slot LESS 10)
          set(_it_namespace "it0${_it_slot}_${IT_NAMESPACE_TREE}")
        else()
          set(_it_namespace "it${_it_slot}_${IT_NAMESPACE_TREE}")
        endif()
        set(_it_tmpdir ${IT_NAMESPACE_ROOT}/${_it_namespace})
        file(MAKE_DIRECTORY ${_it_tmpdir})
      endif()
      # FIXTURES_REQUIRED wiaze test z jednym zadaniem sprzatajacym: CTest
      # uruchamia test oznaczony FIXTURES_CLEANUP dopiero po WSZYSTKICH testach
      # wymagajacych tej oprawy, wiec kasowanie segmentow puli nie ma jak trafic
      # w biegnaca instancje. Oprawa nie ma czesci SETUP -- pule zaklada sam
      # start pierwszego serwera.
      #
      # Druga oprawa, it_provenance, jest tylko czescia SETUP: straznik
      # pochodzenia (nizej) biegnie przed testem i przy odmowie zostawia go jako
      # Not Run. Wymaga jej takze galaz IT_NO_NAMESPACE.
      set_tests_properties(
        ${_it_test_name}
        PROPERTIES
          RESOURCE_LOCK
          ${_it_namespace}
          FIXTURES_REQUIRED
          "it_namespace_pool;it_provenance"
          ENVIRONMENT
          "RDB_NAMESPACE=${_it_namespace};TMPDIR=${_it_tmpdir}"
          ENVIRONMENT_MODIFICATION
          "PATH=path_list_append:${CMAKE_INSTALL_PREFIX}/bin;XDG_CONFIG_HOME=set:${CMAKE_CURRENT_BINARY_DIR}/.config;RDB_SANITIZE=set:${RDB_SANITIZE}"
      )
    endif()
  endif()
  unset(_it_test_name)
endmacro()

# it_add_vg_test(NAME <nazwa z -vg-> WORKING_DIRECTORY <katalog> COMMAND ...)
# rejestruje wariant -vg- scenariusza: PATH zaczyna sie od podkladek, a komende
# obejmuje vg_check.sh, ktory po przebiegu ocenia logi valgrinda. Bez valgrinda
# (Darwin) komenda biegnie bez straznika, a podkladki uruchamiaja programy bez
# opakowania. Makro, nie funkcja: add_test przydziela przestrzen nazw w zakresie
# katalogu (_it_namespace), a funkcja zgubilaby ten przydzial i rozdzielila
# testy jednego katalogu na rozne RESOURCE_LOCK.
#
# Pomiar 2026-11-28 (po nightly job 1298): A = wiersze src/ pokryte przez
# binarki jednostkowe z kopia -valgrind, B = wiersze pokryte przez zwykly zestaw
# integracyjny, C = wiersze pokryte przez procesy, ktore naprawde biegna pod
# valgrindem w testach -vg-. Wariant -vg- istnieje, zeby wziac pod valgrind
# czesc B\A; wariant, ktorego wiersze leza w A albo w innych wariantach, odpada.
# vg_check.sh oblewa test, gdy scenariusz oblal, gdy nie powstal log valgrinda,
# gdy log nie ma ERROR SUMMARY (proces zabity albo exec, wiec nie bylo kontroli
# wyciekow) albo gdy liczy bledy. Wynik: 15 wariantow dodanych, 18 z 23
# usunietych, B\A pod valgrindem z 569 do 1838 wierszy. Z 535 wierszy B\A nadal
# poza valgrindem: 366 osiagaja tylko testy z hookami RDB_FAULT_*, SIGKILL albo
# asercjami czasowymi (valgrind jest 20-150x wolniejszy i serializuje watki), 35
# tylko testy trwajace pod nim ponad ~90 s, 32 tylko testy, ktore pod nim
# oblewaja (issue227_join_alignment-adhoc-origin porzadkuje zdarzenia przez
# sleep, device_timeout-run ma terminy poll), 102 kandydaci warci najwyzej 9
# wierszy kazdy. it_reset_memory_bucket-vg-run nie pokrywa nic ponad inne i
# zostaje jako test regresyjny defektu znalezionego valgrindem
# (memoryFile::read).
#
# Powtorzenie pomiaru w build/Coverage: pokrycie przypisac programowi, nie tylko
# testowi - kazdy test z GCOV_PREFIX=<katalog>/<test>/<znacznik> i
# GCOV_PREFIX_STRIP=0, gdzie podkladki w PATH o nazwach xretractor, xqry, xtrdb
# ustawiaja znacznik na wlasna nazwe; dla C przedrostek valgrinda z
# zarejestrowanej komendy (ctest --show-only=json-v1) zastapic opakowaniem ze
# znacznikiem vg. Przed gcovr skopiowac .gcda kazdego drzewa obok pasujacego
# .gcno; suma po drzewach musi rownac sie B, inaczej proces zgubil srodowisko.
# Nie `ninja install` z build/Coverage; programy dla wywolan z nazwy przez
# przedrostek PATH na build/Coverage/src/{retractor,qry,rdb}.
macro(it_add_vg_test)
  cmake_parse_arguments(_vg "" "NAME;WORKING_DIRECTORY" "COMMAND" ${ARGV})
  if(IT_VALGRIND)
    add_test(
      NAME ${_vg_NAME}
      WORKING_DIRECTORY ${_vg_WORKING_DIRECTORY}
      COMMAND bash ${IT_VG_CHECK} ${CMAKE_CURRENT_BINARY_DIR}/vglog-${_vg_NAME}
              ${_vg_COMMAND})
    set_property(
      TEST ${_vg_NAME}
      APPEND
      PROPERTY ENVIRONMENT_MODIFICATION "XDG_CONFIG_HOME=set:${IT_VG_CONFIG}")
  else()
    add_test(
      NAME ${_vg_NAME}
      WORKING_DIRECTORY ${_vg_WORKING_DIRECTORY}
      COMMAND ${_vg_COMMAND})
  endif()
  set_property(
    TEST ${_vg_NAME}
    APPEND
    PROPERTY ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${IT_VG_SHIM}")
endmacro()

# Warstwy uzytkownika odcina XDG_CONFIG_HOME z makra, warstwy systemowej nie da
# sie odciac - jej sciezki sa stale (appConfig.cpp). Istniejacy plik zmienia
# wynik testow, a uszkodzony zatrzymuje kazdy test uruchamiajacy programy
# (#426).
set(_it_system_configs /etc/retractor/retractor.toml)
if(RDB_OS_DARWIN)
  list(APPEND _it_system_configs /usr/local/etc/retractor/retractor.toml
       /opt/homebrew/etc/retractor/retractor.toml)
endif()
foreach(_it_system_config ${_it_system_configs})
  if(EXISTS "${_it_system_config}")
    message(
      WARNING
        "Integration tests will load the system configuration layer ${_it_system_config}"
    )
  endif()
endforeach()
unset(_it_system_configs)

file(
  GLOB V_GLOB
  LIST_DIRECTORIES true
  "*")
foreach(item ${V_GLOB})
  if(IS_DIRECTORY ${item})
    add_subdirectory(${item})
  endif()
endforeach()

# Straznik pochodzenia (#665, A2): oprawa SETUP it_provenance, ktorej wymaga
# kazdy test z makra add_test. Odmawia, gdy program wolany gola nazwa nie jest
# bajtowo celem TEGO drzewa (floor ablacji bez prefiksu PATH - #328, kopia
# Release w ~/.local/bin - service_idle) albo gdy zrodla test/IntegrationTest/
# zmienily sie po konfiguracji, a kopia w buildzie jest stara. PATH ten sam co w
# makrze: straznik ma widziec dokladnie to, co zobacza testy. Rejestracja przez
# _add_test, bo makro dokladaloby oprawie wymaganie samej siebie.
_add_test(
  NAME
  it_provenance_guard
  WORKING_DIRECTORY
  ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND
  python3
  ${CMAKE_CURRENT_SOURCE_DIR}/../provenance_guard.py
  ${CMAKE_SOURCE_DIR}
  ${IT_PROVENANCE_MANIFEST}
  xretractor=$<TARGET_FILE:xretractor>
  xqry=$<TARGET_FILE:xqry>
  xtrdb=$<TARGET_FILE:xtrdb>)
set_tests_properties(
  it_provenance_guard
  PROPERTIES FIXTURES_SETUP it_provenance ENVIRONMENT_MODIFICATION
             "PATH=path_list_append:${CMAKE_INSTALL_PREFIX}/bin")

# Zwrot pamieci dzielonej zajetej przez pule po zwyklych testach integracyjnych.
# Ten test pozostaje w normalnym zestawie: po przebiegu serwerow segmenty
# magistrali zajmowalyby pamiec /dev/shm takze po zakonczeniu CTest. CTest
# dolacza go automatycznie rowniez do filtrowanych testow uzywajacych oprawy.
# Rejestracja przez _add_test, bo makro powyzej doklada FIXTURES_REQUIRED --
# test sprzatajacy wlasna oprawe czekalby sam na siebie.
_add_test(
  NAME
  it_namespace_pool-cleanup
  WORKING_DIRECTORY
  ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND
  bash
  shm_cleanup.sh
  ${IT_NAMESPACE_POOL_SIZE}
  ${IT_NAMESPACE_TREE})
set_tests_properties(it_namespace_pool-cleanup PROPERTIES FIXTURES_CLEANUP
                                                          it_namespace_pool)
