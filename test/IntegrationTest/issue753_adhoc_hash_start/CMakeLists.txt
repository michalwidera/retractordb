# make install && ctest -R issue753_adhoc_hash_start -V

# cmake-format: off
# #753: przeplot dolaczony ad hoc, ktorego skladowe zaczynaja sie w roznych chwilach.
#   -equal   zapytania ze zgloszenia, skladowe o rownym interwale, obie kolejnosci
#   -rates   skladowe co 1/20 s oraz co 1/7 s albo 1/2 s: do #753 wynik zalezal od chwili dolaczenia
#   -slow    druga skladowa co 1/2 s: do #753 rekordy NULL w wyniku bez zadnego bledu
# Wartosci dla kazdej fazy dolaczenia sprawdza ut-test_dataModel (DataModelAdHocHash); tu pracuje caly serwer.
# cmake-format: on

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: datamodel.data-model.6~2
foreach(scenario equal rates slow)
  add_test(
    NAME ${TestID}-${scenario}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND bash run.sh ${scenario})
  set_tests_properties(${TestID}-${scenario} PROPERTIES TIMEOUT 120)
endforeach()
