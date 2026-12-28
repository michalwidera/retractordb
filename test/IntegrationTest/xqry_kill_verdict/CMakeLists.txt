# make install && ctest -R xqry_kill_verdict -V

# cmake-format: off
# Kod wyjscia `xqry -k` i `xqry -s X -k -m N`, gdy serwer nie potwierdzil zatrzymania (#707; szczegoly
# w run.sh). Bez wariantu -vg-: scenariusz jest czasowy.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: qry.qry.20~1
add_test(
  NAME ${TestID}-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash run.sh)

set_tests_properties(${TestID}-run PROPERTIES TIMEOUT 90)
