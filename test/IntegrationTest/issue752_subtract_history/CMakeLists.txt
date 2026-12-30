# make install && ctest -R issue752_subtract_history -V

# #752: `-` nad strumieniem w pamieci czyta te same wartosci co nad strumieniem
# na dysku (szczegoly w values.sh). Oczekiwane wartosci nie zaleza od RDB_OPT_*,
# wiec test biegnie w kazdej konfiguracji przelacznikow.

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.8~1
add_test(
  NAME ${TestID}-values
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash values.sh)
set_tests_properties(${TestID}-values PROPERTIES TIMEOUT 120)
