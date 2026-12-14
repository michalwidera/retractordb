# rql2svg: rysunek planu zapytania RQL jako SVG (README.md w tym katalogu).
#
# Zrodlem sa moduly Pythona w tym katalogu (tylko biblioteka standardowa).
# Instalowana jest samodzielna binarka PyInstallera (D46, plik rql2svg.spec) w
# komponencie `portable`: `ninja install`, paczka przenosna i .deb. Uzytkownik
# nie potrzebuje Pythona; budowa potrzebuje PyInstallera w wersji z
# requirements-build.txt. Binarka bierze xretractor z tego samego katalogu bin
# (D43), wiec oba programy musza zostac sasiadami w jednym prefiksie.
#
# RDB_RQL2SVG (glowny CMakeLists.txt) ON bez PyInstallera to blad konfiguracji,
# nie ciche pominiecie: inaczej `ninja install` i paczka po cichu tracilyby
# polecenie. OFF: brak binarki, instalacji i testu binarki; testy modulow
# (test/Rql2svgTest) biegna dalej, a package-portable odmawia. Testy rejestruje
# test/Rql2svgTest.

if(NOT RDB_RQL2SVG)
  message(
    STATUS
      "rql2svg: RDB_RQL2SVG=OFF - binarka nie jest budowana ani instalowana")
  return()
endif()

file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/requirements-build.txt
     RQL2SVG_PYINSTALLER_PIN REGEX "^pyinstaller==")
string(REPLACE "pyinstaller==" "" RQL2SVG_PYINSTALLER_PIN
               "${RQL2SVG_PYINSTALLER_PIN}")

find_program(
  RDB_PYINSTALLER pyinstaller
  HINTS $ENV{HOME}/.venv/bin /opt/retractordb-venv/bin
  DOC "PyInstaller do budowy binarki rql2svg")
if(NOT RDB_PYINSTALLER)
  message(
    FATAL_ERROR
      "rql2svg: brak PyInstallera, potrzebnego do budowy binarki rql2svg.\n"
      "Zainstaluj: pip install -r ${CMAKE_CURRENT_SOURCE_DIR}/requirements-build.txt "
      "(albo scripts/buildrdb.sh toolchain), albo konfiguruj z -DRDB_RQL2SVG=OFF."
  )
endif()
execute_process(
  COMMAND ${RDB_PYINSTALLER} --version
  OUTPUT_VARIABLE RQL2SVG_PYINSTALLER_VERSION
  OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE RQL2SVG_PYINSTALLER_RESULT)
if(NOT RQL2SVG_PYINSTALLER_RESULT EQUAL 0)
  message(FATAL_ERROR "rql2svg: ${RDB_PYINSTALLER} --version nie dziala")
endif()
message(
  STATUS
    "rql2svg: PyInstaller ${RQL2SVG_PYINSTALLER_VERSION} (${RDB_PYINSTALLER})")
# Inna wersja buduje dzialajaca binarke, ale nie te sama bajtowo (D46):
# ostrzezenie, nie blad.
if(NOT RQL2SVG_PYINSTALLER_VERSION STREQUAL RQL2SVG_PYINSTALLER_PIN)
  message(
    WARNING "rql2svg: PyInstaller ${RQL2SVG_PYINSTALLER_VERSION}, przypiety "
            "${RQL2SVG_PYINSTALLER_PIN} (requirements-build.txt)")
endif()

# Powtarzalnosc bajtowa (D46): stala data i ziarno hasha. SOURCE_DATE_EPOCH ze
# srodowiska konfiguracji ma pierwszenstwo; bez niego 1980-01-01,
# najwczesniejsza data w archiwach ZIP.
if(DEFINED ENV{SOURCE_DATE_EPOCH})
  set(RQL2SVG_SOURCE_DATE_EPOCH $ENV{SOURCE_DATE_EPOCH})
else()
  set(RQL2SVG_SOURCE_DATE_EPOCH 315532800)
endif()

set(RQL2SVG_MODULES
    graph.py
    layout.py
    plan.py
    render.py
    rql2svg.py
    source.py
    state.py)
# Sciezka binarki dla testow i install(); cel nie jest programem CMake, wiec
# $<TARGET_FILE> go nie zna. Binarka jest w `all`, dlatego test nie trafia na
# niezbudowany cel (CTest 4.5 na macOS).
set(RQL2SVG_BINARY
    ${CMAKE_CURRENT_BINARY_DIR}/dist/rql2svg
    CACHE INTERNAL "Binarka rql2svg z PyInstallera")

# VERSION trafia do binarki (D48, rql2svg.spec): zmiana wersji ja przebudowuje.
add_custom_command(
  OUTPUT ${RQL2SVG_BINARY}
  COMMAND
    ${CMAKE_COMMAND} -E env PYTHONDONTWRITEBYTECODE=1 PYTHONHASHSEED=0
    SOURCE_DATE_EPOCH=${RQL2SVG_SOURCE_DATE_EPOCH} ${RDB_PYINSTALLER}
    ${CMAKE_CURRENT_SOURCE_DIR}/rql2svg.spec --distpath
    ${CMAKE_CURRENT_BINARY_DIR}/dist --workpath
    ${CMAKE_CURRENT_BINARY_DIR}/pyinstaller --noconfirm --log-level WARN
  DEPENDS rql2svg.spec bin/rql2svg ${RQL2SVG_MODULES}
          ${CMAKE_SOURCE_DIR}/VERSION
  COMMENT "PyInstaller: rql2svg"
  VERBATIM)
add_custom_target(rql2svg ALL DEPENDS ${RQL2SVG_BINARY})

install(
  PROGRAMS ${RQL2SVG_BINARY}
  DESTINATION ${CMAKE_INSTALL_BINDIR}
  COMPONENT portable)
install(
  FILES README.md
  DESTINATION share/doc/retractordb/rql2svg
  COMPONENT portable)
