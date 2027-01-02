# make install && ctest -R issue746_adhoc_ring -V

# cmake-format: off
# #746: zapytanie ad hoc siegajace glebiej niz pierscien dzialajacego strumienia w pamieci dostaje odmowe.
#   -stream     strumien uzytkownika VOLATILE (pierscien o jednym rekordzie)
#   -substrate  strumien posredni utworzony przez kompilator przy SUBSTRAT 'memory'
#   -enough     pierscien, ktory wystarcza, i strumien na dysku: zapytania sa przyjmowane
# Wynik nie zalezy od RDB_OPT_*, wiec test biegnie w kazdej konfiguracji przelacznikow.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: executorsm.executorsm.13~1, executorsm.executorsm.26~1
foreach(scenario stream substrate enough)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
