# make install && ctest -R xqry_client_dropped -V

# cmake-format: off
# xqry odciety przez zywy serwer za powolny odbior ma nazwac odciecie, a nie meldowac milczenia
# serwera (#659, kierunek B; szczegoly w run.sh). Bez wariantu -vg-: scenariusz jest czasowy.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: qry.qry.19~1
add_test(
  NAME ${TestID}-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash run.sh)

set_tests_properties(${TestID}-run PROPERTIES TIMEOUT 90)
