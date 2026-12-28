# make install && ctest -R issue280_plan_order -V

# Kolejnosc wezlow planu ma byc ta sama na kazdej bibliotece standardowej
# (#280).
#
# Wzorzec jest JEDEN dla Linuksa i macOS - i to jest tresc testu. Plan ma 44
# wezly i wiele remisow interwalu; przy porzadku "sam interwal" libstdc++ i
# libc++ ukladaly je kazda po swojemu (zmierzone 2026-12-24: dwa rozne listingi
# tego planu, oba rozne od wzorca), wiec test nie mogl przejsc na obu naraz.
# Listing niesie komplet tego, co od kolejnosci zalezy: kolejnosc przetwarzania,
# numery pol rozwinietych z `*` i miejsce substratow.
#
# Test nie zalezy od zadnego przelacznika RDB_OPT_*: uzasadnienie w query.rql.

get_filename_component(TestID ${CMAKE_CURRENT_SOURCE_DIR} NAME)
set(TestID "it_${TestID}")

# covers: query.operator-less.1~2, qtree.q-tree.6~2
add_test(
  NAME ${TestID}-compile
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMAND bash -c "set -e && \
    xretractor query.rql -c > out-compile.txt && \
    bash ../compare.sh pattern.txt out-compile.txt")
