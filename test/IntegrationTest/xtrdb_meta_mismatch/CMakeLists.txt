# make install && ctest -R xtrdb_meta_mismatch -V
add_test(
  NAME it_xtrdb_meta_mismatch-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND python3 verify.py $<BOOL:${RDB_MEMORY_INDEX_IN_RAM}>)
set_tests_properties(it_xtrdb_meta_mismatch-run PROPERTIES TIMEOUT 60)
