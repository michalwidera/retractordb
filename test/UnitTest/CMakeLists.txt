cmake_minimum_required(VERSION 3.20...4.4 FATAL_ERROR)

include_directories(AFTER ${CMAKE_SOURCE_DIR}/src/include
                    ${CMAKE_SOURCE_DIR}/src)

# Release bez LTO w testach jednostkowych - uzasadnienie przy RDB_UT_WITHOUT_IPO
# w korzeniu CMakeLists.txt. Obiekty bibliotek niosa obok zwyklego kodu takze
# IR, a -fno-lto przy linkowaniu jawnie wybiera zwykly kod.
if(RDB_UT_WITHOUT_IPO)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
  add_link_options($<$<CONFIG:Release>:-fno-lto>)
endif()

file(
  GLOB V_GLOB CONFIGURE_DEPENDS
  LIST_DIRECTORIES false
  "*.cpp")

# Kazdy test jednostkowy biegnie bezposrednio w zwyklym zestawie. Osobna kopia
# pod Valgrindem sprawdza wycieki i odczyty niezainicjowanej pamieci lokalnie.
# Na platformie bez Valgrinda kopia nie jest rejestrowana; straz pamieci
# zapewnia konfiguracja z -DRDB_SANITIZE=address,undefined.
#
# --fair-sched=yes: Valgrind wykonuje watki po jednym pod wspolnym zamkiem, a
# domyslny zamek (no) oddaje go zwykle watkowi, ktory go wlasnie zwolnil. Watek
# krecacy sie w petli (czytelnik w BusRepairSeqlock) glodzil wtedy watek glowny
# na dziesiatki sekund i ut_busFallback-valgrind przekraczal limit (nightly
# 2026-10-25, job 1229). Pod kwota 4 CPU z trzema sasiadami proba z budzetem 3 s
# trwala do 9,1 s bez opcji i 3,1 s z nia.
if(PROG_VALGRIND)
  set(RDB_UT_VALGRIND ${PROG_VALGRIND} --vgdb=no --error-exitcode=1
                      --leak-check=full --fair-sched=yes)
endif()

# Limit chroni zwykly zestaw przed zawieszeniem. Pod Valgrindem czasy sa o rzad
# wielkosci wieksze i zalezne od obciazenia, wiec tam limitu nie ustawiamy.
set(RDB_UT_TIMEOUT 120)

# Kopia -valgrind sprawdza kod, nie testy (2026-11-28, nightly job 1298: jeden
# przypadek milczal pod Valgrindem ponad 10 min i CircleCI zabil krok).
# Przypadek wypada z kopii, gdy jego koszt idzie w kod testu (niezalezny model,
# tablice wyroczni) albo w powtorzenie sciezki juz sprawdzonej na wiekszych
# danych, a suma wierszy src/ pokrytych przez binarki z kopia -valgrind sie nie
# zmienia (gcovr w build/Coverage, zob. CONTRIBUTING.md). Zwykly zestaw biegnie
# w calosci.
#
# h10aGate: kazdy przypadek liczy model zdarzeniowy w kodzie testu; zaden wiersz
# src/ nie jest pokryty tylko przez nie.
set(RDB_UT_VALGRIND_SKIP h10aGate)
# --gtest_filter kopii -valgrind, klucz to nazwa binarki bez przedrostka test_.
# compiler: plan o 65536 polach, kompilacja 4,4 s natywnie i ~11 min pod
# Valgrindem; ten sam komunikat originBeyondInt pokrywa
# agse_logical_origin_beyond_int_is_a_plan_error.
set(RDB_UT_VALGRIND_FILTER_compiler
    -xcompiler.shift_and_record_window_origin_beyond_int_is_a_plan_error)
# exprSimplify: macierz stalych i operatorow powtarza te sama sciezke (90 s).
set(RDB_UT_VALGRIND_FILTER_exprSimplify
    -exprSimplify.constant_tail_matrix_preserves_values_and_null_at_boundaries)
# executorsmCommands: najszerszy plan nie pokrywa zadnego wiersza src/ ponad
# pozostale przypadki (7,5 s).
set(RDB_UT_VALGRIND_FILTER_executorsmCommands
    -ExecutorsmCommandsTest.get_for_the_widest_plan_with_long_names_fits_a_response_slot
)
# proofOracle: tablice z Lean sprawdzaja arytmetyke pokryta takze przez inne
# testy. Zostaje tylko przypadek, ktory jako jedyny w testach jednostkowych
# wykonuje okna rekordowe w dataModel (computeWindowAggregates). Filtr jest
# pozytywny, wiec nowy przypadek ProofOracle trafia pod Valgrind tylko po
# dopisaniu tutaj.
set(RDB_UT_VALGRIND_FILTER_proofOracle ProofOracle.plan_emission_schedule)

list(FILTER V_GLOB EXCLUDE REGEX ".*test_qry\\.cpp$")

# Wlasny TMPDIR kazdego testu w drzewie budowy. Kilkanascie testow zaklada tam
# katalog o stalej nazwie i na poczatku go kasuje, wiec ten sam test puszczony z
# dwoch drzew naraz zabieral sobie pliki (ut_fagrp, #746). Kopia -valgrind
# dzieli katalog ze zwyklym testem; rozdziela je RESOURCE_LOCK.
set(RDB_UT_TMPDIR ${CMAKE_BINARY_DIR}/test/UnitTest/.tmp)

# ut_ipcServer kasuje globalne nazwy IPC (segment odpowiedzi i kolejka komend),
# wiec nie moze biec obok testu, ktory ich uzywa. ut_ipcClient przy `ctest -j 8`
# rzucal boost::interprocess_exception::library_error (2026-09-14), a
# samodzielnie przechodzil; przyczyny nie badano.
#
# ut_bus i ut_lockManager: testy sprzatacza zakladaly w /tmp porzucone blokady i
# segmenty, a kazdy xretractor konczacy test integracyjny sprzata /tmp przy
# wyjsciu - zabieral je pierwszy (nightly 2026-09-19: licznik sprzatacza 0
# zamiast 1). Od #276 pracuja na wlasnym katalogu. Ponadto okno wlasciciela
# przejsciowego (kTransientHolderGrace, lockFile.cpp) mialo 50 ms i nie
# wytrzymywalo kwoty CPU kontenera CI: przy `ctest -j` kwota zamrazala caly
# cgroup na dluzej. Od f22cffe0 okno ma 500 ms; czy to pozwala zdjac RUN_SERIAL,
# nie sprawdzono.
#
# RUN_SERIAL dziala w jednym przebiegu ctest, wiec te testy biora takze zamek
# wspolny dla drzew budowy (IT_MACHINE_LOCK, IntegrationTest/CMakeLists.txt).
set(RDB_SERIAL_UNIT_TESTS
    ut_rdb
    ut_xqry
    ut_dataModel
    ut_dataModel-compile
    ut_dataModel-compare
    ut_soperations
    ut_ipcServer
    ut_ipcClient
    ut_bus
    ut_lockManager)

# foreach(item ${V_GLOB}) message( ${item}) endforeach()

# qry PRZED retractor: ipcClient.cpp (qry) siega po sloty odpowiedzi z
# ipcResponses.cpp, ktore mieszkaja w bibliotece uslugi `retractor`. Do podzialu
# na retractorcore/retractor (C3) kolejnosc nie miala znaczenia; teraz rdbembed
# linkuje wylacznie rdzen, wiec biblioteka statyczna musi stac za swoim
# uzytkownikiem jawnie.
set(LIBRARY_TEST_SET
    boost::boost
    gtest::gtest
    spdlog::spdlog_header_only
    magic_enum::magic_enum
    antlr4_static
    qry
    retractor
    rdbembed
    rdb
    rqlparser
    descparser)

# launch/main.cpp kompilowany raz jako OBJECT library - reużywany przez
# wszystkie testy zamiast być kompilowany 26× oddzielnie.
add_library(test_main_obj OBJECT launch/main.cpp)
target_link_libraries(test_main_obj PRIVATE gtest::gtest
                                            spdlog::spdlog_header_only)

foreach(item ${V_GLOB})
  get_filename_component(OUTPUT_FILE_NOEXT ${item} NAME_WLE)
  string(REGEX REPLACE "^test_" "" TEST_SHORT ${OUTPUT_FILE_NOEXT})
  set(SOURCES_${OUTPUT_FILE_NOEXT}_TEST ${item})
  add_executable(${OUTPUT_FILE_NOEXT} ${SOURCES_${OUTPUT_FILE_NOEXT}_TEST}
                                      $<TARGET_OBJECTS:test_main_obj>)
  target_link_libraries(${OUTPUT_FILE_NOEXT} PRIVATE ${LIBRARY_TEST_SET})
  file(MAKE_DIRECTORY
       ${CMAKE_BINARY_DIR}/test/UnitTest/Data/${OUTPUT_FILE_NOEXT})
  # Przejecie wywolan systemowych w testach. Opcja --wrap jest rozszerzeniem GNU
  # ld/lld; konsolidatory bez niej dostaja to samo przez definicje symbolu o
  # nazwie systemowej w pliku obiektowym testu (makro RDB_WRAP_SYSCALL,
  # test/UnitTest/syscallWrap.hpp) i wtedy nie ma tu nic do dodania na linii
  # konsolidacji.
  if(RDB_HAS_LD_WRAP)
    if(OUTPUT_FILE_NOEXT STREQUAL "test_embedStorageGuard")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=fstat
                          -Wl,--wrap=flock -Wl,--wrap=lstat -Wl,--wrap=mkdtemp)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_faccbindev")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=read
                          -Wl,--wrap=poll)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_persistentCounter")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=read
                          -Wl,--wrap=write -Wl,--wrap=fsync -Wl,--wrap=close)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_shmBudget")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=fstatvfs
                          -Wl,--wrap=statvfs)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_executor_rt"
       AND RDB_HAS_SCHED_SETSCHEDULER
       AND RDB_HAS_MLOCKALL)
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=mlockall
                          -Wl,--wrap=sched_setscheduler)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_executor_rt" AND RDB_HAS_SCHED_AFFINITY)
      target_link_options(
        ${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=sched_getaffinity
        -Wl,--wrap=sysconf -Wl,--wrap=pthread_setaffinity_np)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_descriptorIO")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=fstat
                          -Wl,--wrap=pread -Wl,--wrap=write -Wl,--wrap=pwrite)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_lockManager")
      target_link_options(
        ${OUTPUT_FILE_NOEXT}
        PRIVATE
        -Wl,--wrap=open
        -Wl,--wrap=fstat
        -Wl,--wrap=lstat
        -Wl,--wrap=flock
        -Wl,--wrap=ftruncate
        -Wl,--wrap=lseek
        -Wl,--wrap=write
        -Wl,--wrap=fsync
        -Wl,--wrap=fork
        -Wl,--wrap=waitpid)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_ipcResponses")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=getenv)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_busSlotCount" AND RDB_HAS_ROBUST_MUTEX)
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE
                          -Wl,--wrap=pthread_mutex_consistent)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_ipcServer")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=shm_open
                          -Wl,--wrap=fstatvfs -Wl,--wrap=statvfs)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_ipcSecurity")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=fstat
                          -Wl,--wrap=lstat -Wl,--wrap=stat)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_storageRotation")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=rename
                          -Wl,--wrap=open -Wl,--wrap=fsync -Wl,--wrap=close)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_faccposix"
       OR OUTPUT_FILE_NOEXT STREQUAL "test_faccposixshd")
      target_link_options(
        ${OUTPUT_FILE_NOEXT}
        PRIVATE
        -Wl,--wrap=pread
        -Wl,--wrap=write
        -Wl,--wrap=stat
        -Wl,--wrap=ftruncate
        -Wl,--wrap=fsync)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_metaData" OR OUTPUT_FILE_NOEXT STREQUAL
                                                     "test_metaShadow_usage")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=write
                          -Wl,--wrap=pwrite)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_faccfs")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=write
                          -Wl,--wrap=ftruncate)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_fagrp")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=fsync)
    endif()
    if(OUTPUT_FILE_NOEXT STREQUAL "test_dumpManager")
      target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=lseek
                          -Wl,--wrap=write -Wl,--wrap=unlink)
    endif()
    # test_bus i test_busFallback udaja wpis procesu nieczytelny (hidepid /
    # ProtectProc) - test/UnitTest/unreadableProcess.hpp.
    if(OUTPUT_FILE_NOEXT STREQUAL "test_bus"
       OR OUTPUT_FILE_NOEXT STREQUAL "test_busFallback"
       OR OUTPUT_FILE_NOEXT STREQUAL "test_osPlatform")
      if(RDB_HAS_PROCFS)
        target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=kill)
      else()
        target_link_options(${OUTPUT_FILE_NOEXT} PRIVATE -Wl,--wrap=sysctl)
      endif()
    endif()
  endif()
  # test_uxSysTermTools: symbole uxSysTermTools dostępne przez retractor →
  # common (PUBLIC) test_formatter i test_ipcClient: symbole dostępne przez
  # bibliotekę qry (w LIBRARY_TEST_SET)
  add_test(
    NAME ut_${TEST_SHORT}-setup
    WORKING_DIRECTORY
      ${CMAKE_BINARY_DIR}/test/UnitTest/Data/${OUTPUT_FILE_NOEXT}
    COMMAND bash -c "rm -f *.meta *.desc")
  set_tests_properties(ut_${TEST_SHORT}-setup
                       PROPERTIES FIXTURES_SETUP ut_${TEST_SHORT}-fixture)

  set(_ut_lock)
  if("ut_${TEST_SHORT}" IN_LIST RDB_SERIAL_UNIT_TESTS)
    set(_ut_lock ${IT_MACHINE_LOCK})
  endif()
  file(MAKE_DIRECTORY ${RDB_UT_TMPDIR}/${TEST_SHORT})
  add_test(
    NAME ut_${TEST_SHORT}
    WORKING_DIRECTORY
      ${CMAKE_BINARY_DIR}/test/UnitTest/Data/${OUTPUT_FILE_NOEXT}
    COMMAND ${_ut_lock} ${CMAKE_BINARY_DIR}/test/UnitTest/${OUTPUT_FILE_NOEXT})
  set_tests_properties(
    ut_${TEST_SHORT}
    PROPERTIES FIXTURES_REQUIRED
               ut_${TEST_SHORT}-fixture
               RESOURCE_LOCK
               ut_${TEST_SHORT}
               TIMEOUT
               ${RDB_UT_TIMEOUT}
               ENVIRONMENT
               "TMPDIR=${RDB_UT_TMPDIR}/${TEST_SHORT}")
  if(PROG_VALGRIND AND NOT TEST_SHORT IN_LIST RDB_UT_VALGRIND_SKIP)
    set(UT_VALGRIND_FILTER)
    if(DEFINED RDB_UT_VALGRIND_FILTER_${TEST_SHORT})
      set(UT_VALGRIND_FILTER
          --gtest_filter=${RDB_UT_VALGRIND_FILTER_${TEST_SHORT}})
    endif()
    add_test(
      NAME ut_${TEST_SHORT}-valgrind-setup
      WORKING_DIRECTORY
        ${CMAKE_BINARY_DIR}/test/UnitTest/Data/${OUTPUT_FILE_NOEXT}
      COMMAND bash -c "rm -f *.meta *.desc")
    set_tests_properties(
      ut_${TEST_SHORT}-valgrind-setup
      PROPERTIES LABELS valgrind FIXTURES_SETUP
                 ut_${TEST_SHORT}-valgrind-fixture RESOURCE_LOCK
                 ut_${TEST_SHORT})
    add_test(
      NAME ut_${TEST_SHORT}-valgrind
      WORKING_DIRECTORY
        ${CMAKE_BINARY_DIR}/test/UnitTest/Data/${OUTPUT_FILE_NOEXT}
      COMMAND
        ${_ut_lock} ${RDB_UT_VALGRIND}
        ${CMAKE_BINARY_DIR}/test/UnitTest/${OUTPUT_FILE_NOEXT}
        ${UT_VALGRIND_FILTER})
    set_tests_properties(
      ut_${TEST_SHORT}-valgrind
      PROPERTIES LABELS
                 valgrind
                 FIXTURES_REQUIRED
                 ut_${TEST_SHORT}-valgrind-fixture
                 RESOURCE_LOCK
                 ut_${TEST_SHORT}
                 ENVIRONMENT
                 "TMPDIR=${RDB_UT_TMPDIR}/${TEST_SHORT}")
    # W pelnym ctest druga oprawa sprzata dopiero po zwyklym tescie, a nie przed
    # nim. Sam RESOURCE_LOCK daje wylacznosc, ale nie ustala kolejnosci.
    set_tests_properties(ut_${TEST_SHORT}-valgrind-setup
                         PROPERTIES DEPENDS ut_${TEST_SHORT})
  endif()
endforeach()

add_executable(test_xqry test_qry.cpp $<TARGET_OBJECTS:test_main_obj>)
target_link_libraries(test_xqry PRIVATE ${LIBRARY_TEST_SET})
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/test/UnitTest/Data/test_qry
     ${RDB_UT_TMPDIR}/xqry)
add_test(
  NAME ut_xqry
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/test/UnitTest/Data/test_qry
  COMMAND ${IT_MACHINE_LOCK} ${CMAKE_BINARY_DIR}/test/UnitTest/test_xqry)
set_tests_properties(
  ut_xqry PROPERTIES TIMEOUT ${RDB_UT_TIMEOUT} RESOURCE_LOCK ut_xqry
                     ENVIRONMENT "TMPDIR=${RDB_UT_TMPDIR}/xqry")
if(PROG_VALGRIND)
  add_test(
    NAME ut_xqry-valgrind
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/test/UnitTest/Data/test_qry
    COMMAND ${IT_MACHINE_LOCK} ${RDB_UT_VALGRIND}
            ${CMAKE_BINARY_DIR}/test/UnitTest/test_xqry)
  set_tests_properties(
    ut_xqry-valgrind PROPERTIES LABELS valgrind RESOURCE_LOCK ut_xqry
                                ENVIRONMENT "TMPDIR=${RDB_UT_TMPDIR}/xqry")
endif()

file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/test/UnitTest/Data/test_dataModel)
add_test(
  NAME ut_dataModel-compile
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/test/UnitTest/Data/test_dataModel
  COMMAND ${IT_MACHINE_LOCK} bash run_compile.sh ${CMAKE_BINARY_DIR})

add_test(
  NAME ut_dataModel-compare
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/test/UnitTest/Data/test_dataModel
  COMMAND ${IT_MACHINE_LOCK} bash run_compare.sh ${CMAKE_BINARY_DIR})

set_tests_properties(ut_dataModel-compare
                     PROPERTIES DEPENDS "ut_dataModel-compile;ut_dataModel")
set_tests_properties(ut_dataModel-compile ut_dataModel-compare
                     PROPERTIES ENVIRONMENT "TMPDIR=${RDB_UT_TMPDIR}/dataModel")

foreach(_ut_serial IN LISTS RDB_SERIAL_UNIT_TESTS)
  set_tests_properties(${_ut_serial} PROPERTIES RUN_SERIAL TRUE)
  if(PROG_VALGRIND AND NOT _ut_serial MATCHES "-compile$|-compare$")
    set_tests_properties(${_ut_serial}-valgrind PROPERTIES RUN_SERIAL TRUE)
  endif()
endforeach()

# Takze z valgrindem musi byc ograniczenie dla regresji zakleszczenia.
set_tests_properties(ut_busFallback PROPERTIES TIMEOUT 60)
if(PROG_VALGRIND)
  set_tests_properties(ut_busFallback-valgrind PROPERTIES TIMEOUT 60)
endif()
# test_busFallback i test_busSlotCount dolaczaja bus.cpp; GCC ostrzega o typach
# z przestrzeni anonimowej uzytych w polach Bus::Impl, choc w tej jednostce
# kompilacji sa jedyne.
foreach(_bus_impl_test test_busFallback test_busSlotCount)
  target_compile_options(
    ${_bus_impl_test} PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-subobject-linkage>)
endforeach()
