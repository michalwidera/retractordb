# make install && ctest -R xtrdb_remove_on_exit -V
add_test(
  NAME it_xtrdb_remove_on_exit-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND python3 verify.py)
set_tests_properties(it_xtrdb_remove_on_exit-run PROPERTIES TIMEOUT 60)
