# make install && ctest -R xqry_stream_silent -V

# cmake-format: off
# Cisza strumienia przy zywym serwerze i zapisanym kliencie ma byc nazwana jako cisza strumienia,
# a nie jako milczenie serwera (#659, kierunek B; szczegoly w run.sh). Bez wariantu -vg-: scenariusz czasowy.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: qry.qry.19~1
add_test(
  NAME ${TestID}-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash run.sh)

set_tests_properties(${TestID}-run PROPERTIES TIMEOUT 90)
