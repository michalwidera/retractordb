# Uruchamia kanarka sanitizera i wymaga OBU rzeczy naraz: raportu UBSan na
# stderr i zakonczenia procesu bledem. Sam raport to za malo - bez wpisu w
# -fno-sanitize-recover proces wypisuje `runtime error`, konczy sie kodem 0 i
# test zostaje zielony (#258).
#
# Wywolanie: cmake -DCANARY=<program> -DCASE=<przypadek> -DEXPECT=<regex> -P
# expect_stop.cmake
#
# Opcje sanitizera z otoczenia zostaja, a dwie sa dopisane na koncu, wiec
# wygrywaja. log_path=stderr: raport ma trafic tutaj, nie do pliku - krok CI
# "Sanitizer reports" traktuje kazdy plik raportu jak trafienie, a ten raport
# jest zamierzony. abort_on_error=0: zatrzymanie kodem wyjscia, nie sygnalem -
# na macOS domyslne jest SIGABRT, ktore zostawia w systemie raport awarii z
# kazdego przebiegu.
foreach(_required CANARY CASE EXPECT)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "expect_stop.cmake: brak -D${_required}=...")
  endif()
endforeach()

set(ENV{ASAN_OPTIONS} "$ENV{ASAN_OPTIONS}:log_path=stderr:abort_on_error=0")
set(ENV{UBSAN_OPTIONS} "$ENV{UBSAN_OPTIONS}:log_path=stderr:abort_on_error=0")
execute_process(
  COMMAND "${CANARY}" "${CASE}"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _stdout
  ERROR_VARIABLE _stderr)

message(STATUS "kanarek ${CASE}: wynik procesu '${_result}'")
message(STATUS "stdout: ${_stdout}")
message(STATUS "stderr: ${_stderr}")

if(NOT _stderr MATCHES "${EXPECT}")
  message(
    FATAL_ERROR
      "Kanarek ${CASE}: brak raportu UBSan pasujacego do '${EXPECT}'. "
      "Build z RDB_SANITIZE nie sprawdza tej klasy bledow.")
endif()
if(_result STREQUAL "0")
  message(
    FATAL_ERROR
      "Kanarek ${CASE}: UBSan zglosil blad, ale proces skonczyl sie kodem 0. "
      "Trafienie nie zatrzymuje przebiegu - kontroli brakuje w "
      "-fno-sanitize-recover.")
endif()
message(STATUS "kanarek ${CASE}: zgloszone i zatrzymane - OK")
