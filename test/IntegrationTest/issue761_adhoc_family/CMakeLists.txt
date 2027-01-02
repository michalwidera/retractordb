# make install && ctest -R issue761_adhoc_family -V

# cmake-format: off
# #761: zapytanie ad hoc wskazuje instancje dzialajacej rodziny generatora przez `FROM ch[1]`, tak jak plan z pliku.
# Odmowa i wybor serwera nie zaleza od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

# Klient wybiera serwer po magistrali tylko bez RDB_NAMESPACE, a scenariusz sam
# nadaje instancjom nazwy (jak it_multiserver_routing).
set(IT_NO_NAMESPACE TRUE)

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.36~1, serverrouting.for-ad-hoc.5~1
add_test(
  NAME ${TestID}
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash run.sh)

set_tests_properties(${TestID} PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)
