# make install && ctest -R meta_bounded -V
add_test(
  NAME it_meta_bounded-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND python3 verify.py)
set_tests_properties(it_meta_bounded-run PROPERTIES TIMEOUT 60)
