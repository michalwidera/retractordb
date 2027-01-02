# make install && ctest -R issue738_star_names -V

# cmake-format: off
# #738: nazwa pola z `SELECT *` zalezy tylko od zapytania, w ktorym stoi `*`.
#   -values   wartosci odczytane przez nazwe: kazdy uklad planu ze zgloszenia, warunek RULE, odmowa
#             nazwy obecnej w obu zrodlach sumy i ostrzezenie na stderr (szczegoly w values.sh)
#   -service  to samo ostrzezenie w dzienniku uslugi: zapytanie i regula ad hoc oraz `--reset`
# Zaden scenariusz nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.18~1, compiler.compiler.19~1, compiler.compiler.20~1
add_test(
  NAME ${TestID}-values
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash values.sh)

# covers: compiler.compiler.20~1
add_test(
  NAME ${TestID}-service
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash service.sh)

set_tests_properties(${TestID}-values ${TestID}-service PROPERTIES TIMEOUT 120)
