# make install && ctest -R issue766_commutative_source -V

# cmake-format: off
# #766: przestawiona suma nie daje zapytaniu wartosci innego zapytania. Wartosci nie zaleza od RDB_OPT_*, wiec test
# biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.34~1
add_test(
  NAME ${TestID}-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash run.sh)
set_tests_properties(${TestID}-run PROPERTIES TIMEOUT 120)
