# make install && ctest -R issue758_dangling_reference -V

# cmake-format: off
# #758: odwolanie, ktorego kompilator nie umie rozwiazac, dostaje odmowe zamiast konczyc proces przy pierwszym rekordzie.
#   -adhoc   xqry -a: odmowa z powodem, serwer liczy dalej; instancja generatora czytana po nazwie pola
#   -reload  xqry -q: odmowa z powodem, dotychczasowy plan liczy dalej
#   -file    plan z pliku: odmowa zamiast FATAL; ta sama instancja czytana w planie
# Odmowa nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.25~1, compiler.compiler.26~1
foreach(scenario adhoc reload file)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
