# make install && ctest -R stale_records -V

# Rekordy zastane na dysku nie moga zmienic wyniku nowej sesji (#707, etap 1).
# Scenariusze i przyczyna sa w naglowku run.sh, kontrola rekordow w check.py.

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

foreach(
  scenario
  rotation_killed
  rotation_added
  adhoc_restart
  adhoc_reset
  adhoc_rotation
  adhoc_type
  adhoc_retention
  archive_source
  archive_taken)
  # covers: executorsm.executorsm.25~1
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 60)
endforeach()
