# make install && ctest -R xtrdb_open_archive -V
add_test(
  NAME it_xtrdb_open_archive-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND python3 verify.py)
set_tests_properties(it_xtrdb_open_archive-run PROPERTIES TIMEOUT 60)
