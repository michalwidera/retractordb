# make install && ctest -R xqry_gnuplot_coalesce -V

# cmake-format: off
# xqry -p przy odbiorcy wolniejszym od strumienia ma laczyc zalegle wiersze w jeden kadr,
# zamiast wysylac kadr na kazdy wiersz i tracic subskrypcje (#659, szczegoly w run.sh).
# Bez wariantu -vg-: asercja jest czasowa, a pod Valgrindem klient nie nadazylby z samym odbiorem.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: qry.qry.18~1
add_test(
  NAME ${TestID}-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash run.sh)

set_tests_properties(${TestID}-run PROPERTIES TIMEOUT 90)
