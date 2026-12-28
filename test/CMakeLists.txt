cmake_minimum_required(VERSION 3.20...4.4 FATAL_ERROR)

enable_testing()

# message(STATUS ${CMAKE_CURRENT_BINARY_DIR}) message(STATUS
# ${CMAKE_BINARY_DIR}) message(STATUS ${CMAKE_PREFIX_PATH}) message(STATUS
# ${CMAKE_CURRENT_SOURCE_DIR})

message(STATUS "Remove folder " ${CMAKE_BINARY_DIR}/test)
file(REMOVE_RECURSE ${CMAKE_BINARY_DIR}/test)

message(STATUS "Copy folder " ${CMAKE_CURRENT_SOURCE_DIR} " to "
               ${CMAKE_CURRENT_BINARY_DIR}/..)
file(
  COPY ${CMAKE_CURRENT_SOURCE_DIR}
  DESTINATION ${CMAKE_CURRENT_BINARY_DIR}/..
  PATTERN "CMakeLists.txt" EXCLUDE)

# Manifest tresci i bitow wykonywalnosci zrodel test/IntegrationTest/ z chwili
# kopiowania - tylko kopie tego katalogu czytaja testy z oprawa it_provenance.
# Oprawa (provenance_guard.py) porownuje z nim biezace zrodla i odmawia testow
# integracyjnych, gdy kopia jest stara. Kopii z manifestem nie porownuje, bo
# testy nadpisuja i kasuja wlasne kopie. Brak python3 zostawia manifest
# niezapisany, a straznik zglasza to jawnie.
set(IT_PROVENANCE_MANIFEST ${CMAKE_CURRENT_BINARY_DIR}/.provenance-manifest)
find_program(RDB_TEST_PYTHON3 python3)
if(RDB_TEST_PYTHON3)
  execute_process(
    COMMAND ${RDB_TEST_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/provenance_guard.py
            --write-manifest ${CMAKE_SOURCE_DIR} ${IT_PROVENANCE_MANIFEST}
    RESULT_VARIABLE _it_manifest_rc)
  if(NOT _it_manifest_rc EQUAL 0)
    message(
      WARNING "provenance_guard: manifest kopii test/ nie zostal zapisany")
  endif()
else()
  message(WARNING "python3 not found - integration tests will refuse to run")
endif()

file(
  GLOB V_GLOB
  LIST_DIRECTORIES true
  "*")
foreach(item ${V_GLOB})
  if(IS_DIRECTORY ${item})
    add_subdirectory(${item})
  endif()
endforeach()

# Straznik oprawy. Pilnuje, ze kazdy zarejestrowany test wykonuje CALY swoj
# skrypt: po `-c` ma stac dokladnie jeden argument. Makro add_test z
# IntegrationTest przekazuje argumenty przez `_add_test(${ARGV})`, co tnie je po
# wewnetrznych srednikach - tak cztery testy naraz stalo sie zawsze-zielonymi
# no-opami. Objaw jest odwrotny do awarii, wiec potrzebna jest osobna bramka.
# Samotest idzie pierwszy: straznik, ktory nie umie oblac, niczego nie pilnuje.
add_test(
  NAME harness_guard-selftest
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash harness_guard_selftest.sh)

add_test(
  NAME harness_command_integrity
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND python3 harness_command_integrity.py ${CMAKE_BINARY_DIR})

set_tests_properties(harness_command_integrity
                     PROPERTIES DEPENDS harness_guard-selftest)

# Dryft dokumentacji. Lista funkcji skalarnych stoi w rqlFunctions.hpp, ale
# dokumentacja uzytkownika powtarza ja wlasnym tekstem w dwoch osobnych
# repozytoriach i cicho sie z nia rozjezdza. Ani bramka `-c`, ani `test_drift`
# tego nie widza: pierwsza nie kompiluje tekstow, druga konfrontuje silnik z
# modelem zdarzeniowym.
#
# Dokumentacja jest POZA tym drzewem, wiec test rejestruje sie tylko wtedy, gdy
# oba pliki sa na dysku. Bezwarunkowa rejestracja zapalilaby `ninja test` i
# kazdy kontener CI, ktory kopiuje wylacznie to repozytorium.
set(RDB_DOCS_PL
    "$ENV{HOME}/github/dokumentacja-rdb"
    CACHE PATH "Repozytorium dokumentacji PL (dryft listy funkcji)")
set(RDB_DOCS_EN
    "$ENV{HOME}/github/documentation-rdb"
    CACHE PATH "Repozytorium dokumentacji EN (dryft listy funkcji)")

set(RDB_DOC_PL_FUNCTIONS
    "${RDB_DOCS_PL}/konstrukcja-jezyka-zapytan/polecenie-select/wyrazenia-pol-i-funkcje-skalarne.md"
)
set(RDB_DOC_EN_FUNCTIONS
    "${RDB_DOCS_EN}/query-language-construction/select-command/field-expressions-and-scalar-functions.md"
)

if(EXISTS "${RDB_DOC_PL_FUNCTIONS}" AND EXISTS "${RDB_DOC_EN_FUNCTIONS}")
  add_test(
    NAME doc_drift_scalar_functions
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND
      python3 doc_drift_scalar_functions.py
      ${CMAKE_SOURCE_DIR}/src/include/rqlFunctions.hpp
      "PL=${RDB_DOC_PL_FUNCTIONS}" "EN=${RDB_DOC_EN_FUNCTIONS}")
else()
  message(
    STATUS
      "doc_drift_scalar_functions: NIESPRAWDZONY - brak dokumentacji (RDB_DOCS_PL/RDB_DOCS_EN)"
  )
endif()

# Bramka fazy 2 (#446, C2): warstwa osadzalna (biblioteka rdb + jej naglowki
# publiczne) nie trzyma stanu procesu, nie konfiguruje logera i konczy proces
# tylko przez detail::terminateProcess. Uzasadnienie i lista swiadomych wyjatkow
# stoja w samym skrypcie; znany dlug jest wypisywany, ale nie oblewa.
add_test(NAME embedding_boundary
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/embedding_boundary.py
                 ${CMAKE_SOURCE_DIR})

# Tryb wyjatkow rdzenia (#511): cele wydawane bez -fno-exceptions (jednostki z
# wyjatkami i bez nich w jednym programie lamaly ODR), a rdzen sprawdzony przez
# biblioteki kontrolne RDB_NOEXCEPT_CHECK. Czyta compile_commands.json, wiec
# widzi flagi, ktorymi build naprawde kompiluje. Samotest wewnatrz skryptu.
add_test(NAME exception_mode_guard
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/exception_mode_guard.py
                 ${CMAKE_BINARY_DIR})

# Straznicy regul repozytorium (#665, A1): reguly, ktore dotad staly tylko w
# prozie instrukcji dla agentow - galaz platformowa przez RDB_HAS_*, naglowki
# C++, compare.sh, przestarzale RQL (zapadka), bez Haiku, DISABLED tylko pod
# ablacja, function_call bez COMMA, nazwy funkcji poza tokenami leksera. Od #326
# takze powloka przenosna (zapadka): skrypt nie uzywa konstrukcji spoza Basha
# 3.2, pod set -u nie rozwija golo tablicy, ktora moze byc pusta, i podaje
# `paste` wejscie jawnie. Czyta drzewo zrodlowe; samotest wewnatrz skryptu.
add_test(NAME rule_guards
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/rule_guards.py
                 ${CMAKE_SOURCE_DIR})

# Skrypty Flinka z bramki H9 pod powloka i narzedziami systemu (#326). Wymagaja
# JDK 17 i Flinka, wiec poza kampania nikt ich nie uruchamia; straznik wyzej
# czyta tylko ich tekst. Ten test wykonuje cztery prawdziwe skrypty z atrapami
# `java` i `javac` i sprawdza classpath, ktory dostala Java: na Linuksie pod
# Bashem 5 i GNU paste, na macOS pod Bashem 3.2 i BSD paste. Czyta drzewo
# zrodlowe, jak sama bramka.
add_test(NAME research_gate_flink_shell
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/research_gate_flink_shell.sh
                 ${CMAKE_SOURCE_DIR})

# Pliki .antlr/ sa wynikiem gramatyk, nie edycji recznej (#665, A3): ANTLR z tej
# samej Javy i jara co cele descgrammar/rqlgrammar generuje do katalogu
# tymczasowego, a skrypt porownuje wynik bajtowo z .antlr/.
add_test(
  NAME antlr_regen_guard
  COMMAND
    python3 ${CMAKE_CURRENT_SOURCE_DIR}/antlr_regen_guard.py ${javaPath}/java
    ${antlr4Path}/res/antlr-complete.jar
    ${CMAKE_SOURCE_DIR}/src/rdb/lib/DESC.g4
    ${CMAKE_SOURCE_DIR}/src/retractor/lib/RQL.g4)

# Profile scripts/test-ci.sh odwzorowuja joby .circleci/config.yml (#665, A4):
# pokrycie instancji, executor, kroki, flagi, ctest, srodowisko i artefakty. Bez
# PyYAML (macOS: conan z brew) straznik konczy sie kodem 77 - Skipped.
add_test(NAME ci_mirror_guard
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/ci_mirror_guard.py
                 ${CMAKE_SOURCE_DIR})
set_tests_properties(ci_mirror_guard PROPERTIES SKIP_RETURN_CODE 77)

# Hooki sesji agenta (.claude/hooks) i scripts/pre-handoff.py (#665, etap B):
# reguly gita, jeden build naraz, stan na starcie sesji, licznik wywolan,
# kontrole przed handoffem. W sesjach dzialaja tylko u agenta, ale ich logika
# biegnie tutaj, takze w CI. Skan znakow wodnych (B1) potrzebuje
# watermarks-remover, ktorego CI nie ma - bez niego SKIP.
add_test(NAME claude_hooks-selftest
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/claude_hooks_selftest.py
                 ${CMAKE_SOURCE_DIR})
add_test(NAME claude_hooks-watermark-selftest
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/claude_hooks_selftest.py
                 ${CMAKE_SOURCE_DIR} --watermark)
set_tests_properties(claude_hooks-watermark-selftest PROPERTIES SKIP_RETURN_CODE
                                                                77)

# Dryft wobec dowodow Lean (math_proofs). Wartosci sprawdza ut_proofOracle na
# tablicach z proofOracle.hpp; ten test pilnuje, ze kazde twierdzenie z Profs ma
# wiersz w proof_manifest.tsv i ze tablice nie sa starsze od dowodow. Czyta
# tylko pliki .lean, wiec nie wymaga Lean i biegnie takze w CI.
add_test(
  NAME proof_drift
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND
    python3 ${CMAKE_CURRENT_SOURCE_DIR}/proof_drift.py
    ${CMAKE_SOURCE_DIR}/math_proofs
    ${CMAKE_CURRENT_SOURCE_DIR}/proof_manifest.tsv
    ${CMAKE_CURRENT_SOURCE_DIR}/UnitTest/test_proofOracle.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/UnitTest/proofOracle.hpp)

# Binding Pythona (#447) w zwyklym `ninja test` buildu z RDB_PYTHON=ON - bez
# drugiej kompilacji silnika w osobnym drzewie. python_stage odswieza kopie .py
# i .pyi, bo POST_BUILD _core nie odpala, gdy zmieniono tylko pakiet. Tryb jawny
# conftest.py (RDB_PYTHON_MODULE_DIR, RDB_XRETRACTOR) zamienia brak zaleznosci,
# nieaktualna kopie i obcy xretractor/xqry w PATH w blad, nie w skip. Pusty
# PYTEST_ADDOPTS: ustawienia uzytkownika nie moga zawezic zestawu np. przez -k.
# Bez etykiety valgrind, wiec poza `ninja test-valgrind`.
if(TARGET _core)
  get_directory_property(
    RDB_PYTHON_INTERPRETER DIRECTORY ${CMAKE_SOURCE_DIR}/src/python DEFINITION
                                     Python_EXECUTABLE)
  add_test(
    NAME python_stage
    COMMAND
      ${CMAKE_COMMAND} -E copy_directory
      ${CMAKE_SOURCE_DIR}/api/python/retractordb
      ${RDB_PYTHON_MODULE_DIR}/retractordb)
  add_test(
    NAME python_binding
    COMMAND
      ${RDB_PYTHON_INTERPRETER} -m pytest -q -ra
      ${CMAKE_SOURCE_DIR}/api/python/tests
      --junitxml=${CMAKE_BINARY_DIR}/python-test-results.xml)
  set_tests_properties(python_stage PROPERTIES LABELS python FIXTURES_SETUP
                                               python_package)
  set_tests_properties(
    python_binding
    PROPERTIES
      LABELS
      python
      FIXTURES_REQUIRED
      python_package
      ENVIRONMENT
      "RDB_PYTHON_MODULE_DIR=${RDB_PYTHON_MODULE_DIR};RDB_XRETRACTOR=$<TARGET_FILE:xretractor>;PYTEST_ADDOPTS="
      ENVIRONMENT_MODIFICATION
      "PATH=path_list_prepend:$<TARGET_FILE_DIR:xqry>;PATH=path_list_prepend:$<TARGET_FILE_DIR:xretractor>"
  )
endif()

# Srodowisko kontroli higieny IPC dla skryptow testowych. Generowane PO
# file(COPY ...) wyzej, bo trafia do tego samego katalogu w drzewie budowy i
# kopia skasowalaby plik wygenerowany wczesniej. Tresc i uzasadnienie: patrz
# IntegrationTest/shmEnv.sh.in oraz blok RDB_BOOST_POSIX_SHM w korzeniu.
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/IntegrationTest/shmEnv.sh.in
               ${CMAKE_CURRENT_BINARY_DIR}/IntegrationTest/shmEnv.sh @ONLY)
