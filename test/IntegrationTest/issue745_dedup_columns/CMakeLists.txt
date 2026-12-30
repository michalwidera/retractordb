# make install && ctest -R issue745_dedup_columns -V

# cmake-format: off
# #745: strumien uzytkownika o takim samym FROM jak podwyrazenie w innym zapytaniu nie zmienia jego wyniku.
#   -values   plan z pliku: kolumny, odwolania po nazwie, RETENTION i odmowa (szczegoly w values.sh)
#   -service-<scenariusz>  zapytanie dolaczone do dzialajacego serwera (szczegoly w service.sh)
# Oczekiwane wartosci nie zaleza od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.10~1, compiler.compiler.21~1
add_test(
  NAME ${TestID}-values
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash values.sh)
set_tests_properties(${TestID}-values PROPERTIES TIMEOUT 120)

# covers: compiler.compiler.22~1
foreach(scenario history ring slots shared)
  add_test(
    NAME ${TestID}-service-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash service.sh ${scenario})
  set_tests_properties(${TestID}-service-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
