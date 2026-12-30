# make install && ctest -R issue763_duplicate_name -V

# cmake-format: off
# #763: druga definicja strumienia o tej samej nazwie dostaje odmowe, zamiast po cichu nie dzialac.
#   -file    plan z pliku: dwa SELECT, SELECT i DECLARE, dwa DECLARE - kazda para w obu kolejnosciach
#   -reload  xqry -q: odmowa z powodem, dotychczasowy plan liczy dalej
#   -attach  xqry -a: SELECT i DECLARE o zajetej nazwie; rodzina generatora obok strumienia o jej nazwie jest przyjmowana
# Odmowa nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.29~1, executorsm.executorsm.27~1
foreach(scenario file reload attach)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
