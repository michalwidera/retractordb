# make install && ctest -R issue764_mixed_reference -V

# cmake-format: off
# #764: odwolanie do pol zmieszanych oknem albo reduktorem i do slotu spoza rekordu FROM dostaje odmowe.
#   -adhoc   xqry -a: odmowa z powodem, serwer liczy dalej; ten sam strumien posredni czytany nazwa wlasna zapytania
#   -file    plan z pliku: odmowa zamiast FATAL; wartosci odwolan, ktore zostaja
# Odmowa nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.32~1
foreach(scenario adhoc file)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
