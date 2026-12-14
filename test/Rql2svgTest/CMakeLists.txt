# Testy narzedzia rql2svg (tools/rql2svg/tests): jeden test ctest na plik
# testow, etykieta `rql2svg` (`ctest -L rql2svg`). xretractor z tego buildu, a
# RQL2SVG_REQUIRE_XRETRACTOR=1 zamienia jego brak w blad zamiast cichego
# pominiecia testow kompilujacych przyklady. rql2svg_contract pilnuje formatu
# listingu `xretractor -c`: zmiana presenter::onlyCompileShowProgram() bez
# zmiany tools/rql2svg/plan.py czerwieni go w tym samym pull requescie.
#
# Testy modulow biegna na zrodlach (python3 z PATH, minimum z D44).
# rql2svg_binary sprawdza zbudowana binarke PyInstallera (D46): rejestrowany
# tylko przy RDB_RQL2SVG=ON, kiedy binarka jest w `all`; sciezka przez
# RQL2SVG_BINARY, bo cel PyInstallera nie ma $<TARGET_FILE>.

set(RQL2SVG_DIR ${CMAKE_SOURCE_DIR}/tools/rql2svg)
set(RQL2SVG_TESTS
    contract
    drawio_lib
    graph
    launcher
    layout
    plan
    render
    rql2svg
    state)

foreach(rql2svg_test IN LISTS RQL2SVG_TESTS)
  add_test(
    NAME rql2svg_${rql2svg_test}
    COMMAND python3 -B -I -m unittest discover -s ${RQL2SVG_DIR}/tests -p
            test_${rql2svg_test}.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(
    rql2svg_${rql2svg_test}
    PROPERTIES
      LABELS
      rql2svg
      ENVIRONMENT
      "RQL2SVG_XRETRACTOR=$<TARGET_FILE:xretractor>;RQL2SVG_REQUIRE_XRETRACTOR=1"
  )
endforeach()

if(RDB_RQL2SVG)
  add_test(
    NAME rql2svg_binary
    COMMAND python3 -B -I -m unittest discover -s ${RQL2SVG_DIR}/tests -p
            test_binary.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(
    rql2svg_binary
    PROPERTIES
      LABELS
      rql2svg
      ENVIRONMENT
      "RQL2SVG_BINARY=${RQL2SVG_BINARY};RQL2SVG_XRETRACTOR=$<TARGET_FILE:xretractor>;RQL2SVG_REQUIRE_XRETRACTOR=1"
  )
endif()
