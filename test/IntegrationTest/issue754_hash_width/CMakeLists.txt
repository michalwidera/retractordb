# make install && ctest -R issue754_hash_width -V

# cmake-format: off
# #754: przeplot skladowych o roznej liczbie pol dostaje odmowe takze przy jawnej liscie pol.
#   -adhoc   xqry -a: odmowa z powodem, serwer liczy dalej
#   -reload  xqry -q: odmowa z powodem, dotychczasowy plan liczy dalej
#   -file    plan z pliku: odmowa zamiast FATAL
# Odmowa nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.24~1
foreach(scenario adhoc reload file)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
