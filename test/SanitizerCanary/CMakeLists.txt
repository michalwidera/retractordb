cmake_minimum_required(VERSION 3.20...4.4 FATAL_ERROR)

# Kanarek sanitizera (#258). Build z UBSan ma zglaszac zachowanie nieokreslone I
# zatrzymywac proces, na kazdym kompilatorze tak samo. Rozjazd jest cichy: g++
# nie ma float-cast-overflow w grupie `undefined`, a bez wpisu w
# -fno-sanitize-recover trafienie wypisuje `runtime error` i konczy sie kodem 0,
# wiec ctest zostaje zielony. Kanarek wykonuje taka konwersje naprawde, a
# expect_stop.cmake wymaga raportu oraz zatrzymania.
#
# Drugi przypadek, przepelnienie liczby ze znakiem, pilnuje samej grupy
# `undefined`: blad w linii flag w korzeniu nie moze po cichu zrobic z calego
# UBSan ostrzezen.
#
# Poza buildem z UBSan katalog nie rejestruje niczego. Lista pochodzi z
# RDB_SANITIZE_EFFECTIVE, czyli z flag, ktorymi build naprawde kompiluje.
if(NOT "${RDB_SANITIZE_EFFECTIVE}" MATCHES
   "(^|,)(undefined|float-cast-overflow)(,|$)")
  return()
endif()

add_executable(sanitizer_canary canary.cpp)

if("${RDB_SANITIZE_EFFECTIVE}" MATCHES "(^|,)float-cast-overflow(,|$)")
  add_test(
    NAME sanitizer_canary-float_cast_overflow
    COMMAND
      ${CMAKE_COMMAND} -DCANARY=$<TARGET_FILE:sanitizer_canary>
      -DCASE=float-cast-overflow
      "-DEXPECT=runtime error: .*outside the range of representable values" -P
      ${CMAKE_CURRENT_SOURCE_DIR}/expect_stop.cmake)
  set_tests_properties(sanitizer_canary-float_cast_overflow PROPERTIES TIMEOUT
                                                                       60)
endif()

if("${RDB_SANITIZE_EFFECTIVE}" MATCHES "(^|,)undefined(,|$)")
  add_test(
    NAME sanitizer_canary-signed_integer_overflow
    COMMAND
      ${CMAKE_COMMAND} -DCANARY=$<TARGET_FILE:sanitizer_canary>
      -DCASE=signed-integer-overflow
      "-DEXPECT=runtime error: signed integer overflow" -P
      ${CMAKE_CURRENT_SOURCE_DIR}/expect_stop.cmake)
  set_tests_properties(sanitizer_canary-signed_integer_overflow
                       PROPERTIES TIMEOUT 60)
endif()
