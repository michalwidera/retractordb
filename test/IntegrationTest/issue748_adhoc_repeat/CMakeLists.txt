# make install && ctest -R issue748_adhoc_repeat -V

# cmake-format: off
# #748: zapytanie ad hoc powtarzajace podwyrazenie dzialajacego zapytania czyta z dzialajacego strumienia posredniego.
#   -copy        obok stoi kopia `m`, z ktorej ten strumien czyta zamiast ze swojego zrodla
#   -interleave  program strumienia posredniego przepisala faktoryzacja przeplotu
#   -refused     odmowy, ktore zostaja: za krotki pierscien (#746) i rowna nazwa roznych programow (#474)
# Wynik nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.31~1
foreach(scenario copy interleave refused)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
