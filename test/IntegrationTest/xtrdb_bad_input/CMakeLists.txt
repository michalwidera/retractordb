# make install && ctest -R xtrdb_bad_input -V
add_test(
  NAME it_xtrdb_bad_input-run
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND python3 verify.py)
set_tests_properties(it_xtrdb_bad_input-run PROPERTIES TIMEOUT 120)

# Wariant -vg-: te same przypadki, ale w jednej sesji. Jedyny scenariusz dla
# cmdArgs.cpp i dla odmow setpos i getpos, ktore wczesniej czytaly poza
# rekordem.
it_add_vg_test(
  NAME
  it_xtrdb_bad_input-vg-run
  WORKING_DIRECTORY
  ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND
  python3
  verify.py
  --one-session)
set_tests_properties(it_xtrdb_bad_input-vg-run PROPERTIES TIMEOUT 300)
