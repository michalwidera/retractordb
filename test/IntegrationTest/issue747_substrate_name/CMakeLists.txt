# make install && ctest -R issue747_substrate_name -V

# cmake-format: off
# #747: strumien uzytkownika nazwany jak strumien posredni kompilatora dostaje odmowe, zamiast podmieniac dane innego
# zapytania.
#   -file    plan z pliku: odmowa w obu kolejnosciach; ta sama nazwa bez zderzenia dziala
#   -reload  xqry -q: odmowa z powodem, dotychczasowy plan liczy dalej
#   -attach-reader  xqry -a: zapytanie, ktorego podwyrazenie ma nazwe dzialajacego strumienia uzytkownika
#   -attach-stream  xqry -a: strumien o nazwie dzialajacego strumienia posredniego
# Odmowa nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.28~1
foreach(scenario file reload attach-reader attach-stream)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
