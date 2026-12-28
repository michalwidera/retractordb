# make install && ctest -R xqry_influx_fields -V

# cmake-format: off
# `xqry -f`: napisy w cudzyslowie, pola NaN i nieskonczone pominiete, RATIONAL jako liczba (#707; szczegoly
# w run.sh).
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: formatters.formatter.8~2
add_test(
  NAME ${TestID}-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash run.sh)

set_tests_properties(${TestID}-run PROPERTIES TIMEOUT 60)
