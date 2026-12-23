# make install && ctest -R xtrdb_meta_mismatch -V
add_test(
  NAME it_xtrdb_meta_mismatch-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND python3 verify.py)
set_tests_properties(it_xtrdb_meta_mismatch-run PROPERTIES TIMEOUT 60)
