# make install && ctest -R issue760_generator_rules -V

# cmake-format: off
# #760: regula na rodzinie generatora i na jednej jej instancji.
#   -family    `ON ch` w pliku planu: zrzuty rowne planowi z recznie wypisanymi strumieniami i regulami, a kanal ponizej
#              progu nie ma zrzutu
#   -set       `DO SET` na `ch$k`: osobna zmienna na kanal, wartosci rowne planowi recznemu
#   -instance  `ON ch$1` w pliku planu daje ten sam zrzut co przez xqry -a, a xqry -t nie podaje reguly jako zapytania
# Znaczenie reguly nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: compiler.compiler.35~1, rqlparser.parser-rql-string.23~1
foreach(scenario family set instance)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
