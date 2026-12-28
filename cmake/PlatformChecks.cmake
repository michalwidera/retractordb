# Wykrywanie mozliwosci platformy przez PROBE, nie przez nazwe systemu.
#
# Apple zaleca wprost (Porting UNIX/Linux Applications to macOS, rozdzial
# "Compiling Your Code in OS X"): nie rozgalezaj kodu na `#ifdef __APPLE__`,
# tylko sprawdzaj OBECNOSC funkcji. Powod jest praktyczny - `clock_nanosleep`
# albo `PTHREAD_MUTEX_ROBUST` moga sie na Darwinie pojawic w dowolnym wydaniu, a
# warunek na nazwe systemu nigdy tego nie zauwazy. Probe zauwaza przy pierwszej
# rekonfiguracji.
#
# Wynik trafia do generated/platformConfig.h (src/platformConfig.h.in) jako
# rodzina stalych RDB_HAS_*. Kod uzywa `#if RDB_HAS_X`, nigdy `#ifdef
# __linux__`.
#
# Wyjatki od reguly probe, swiadome: /proc i sysctl KERN_PROC nie sa funkcjami
# biblioteki, tylko kontraktami jadra, wiec dla nich zostaje RDB_OS_LINUX /
# RDB_OS_DARWIN ustawiane nizej z CMAKE_SYSTEM_NAME.

include(CheckCXXSourceCompiles)
include(CheckIncludeFileCXX)
include(CMakePushCheckState)
cmake_push_check_state()

# Probe kompilacyjne musza widziec rozszerzenia POSIX-owe glibc
# (sched_getaffinity, PTHREAD_MUTEX_ROBUST, MCL_ONFAULT). Bez _GNU_SOURCE czesc
# z nich jest ukryta i probe wyszedlby FALSZYWIE ujemny na Linuksie.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
endif()
list(APPEND CMAKE_REQUIRED_LIBRARIES ${CMAKE_THREAD_LIBS_INIT})

# Na Apple SDK deklaruje takze funkcje NOWSZE niz cel wdrozenia
# (CMAKE_OSX_DEPLOYMENT_TARGET; bez jawnego ustawienia clang bierze wersje
# systemu budujacego). Taka funkcja jest dla kompilatora WIDOCZNA, wiec probe
# wychodzi falszywie dodatni, a konsolidator dowiazuje ja SLABO: pod starszym
# systemem symbol rozwiazuje sie na NULL i wywolanie konczy sie SIGSEGV, a nie
# bledem. Tak wlasnie padalo pipe2 (macOS 27) zbudowane SDK 27 pod macOS 26.
# -Werror=unguarded-availability-new zamienia to ostrzezenie w blad kompilacji
# proby, dzieki czemu probe odpowiada na pytanie "czy WOLNO to wywolac", a nie
# "czy naglowek o tym wie".
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  string(APPEND CMAKE_REQUIRED_FLAGS " -Werror=unguarded-availability-new")
endif()

# check_* nie powtarza proby, ktorej wynik jest juz w pamieci podrecznej - nawet
# gdy zmienil sie kompilator, standard albo linker, z ktorymi ja wykonano.
# Istniejacy katalog build trzymalby wtedy odpowiedz udzielona INNEMU buildowi.
# Podpis wejsc prob kasuje zapamietane wyniki przy kazdej ich zmianie.
set(_rdb_probe_signature
    "callable-v2|${CMAKE_CXX_COMPILER}|${CMAKE_CXX_COMPILER_VERSION}|${CMAKE_CXX_FLAGS}|${CMAKE_CXX_STANDARD}|${CMAKE_CXX_EXTENSIONS}|${CMAKE_EXE_LINKER_FLAGS}|${CMAKE_REQUIRED_DEFINITIONS}|${CMAKE_REQUIRED_FLAGS}|${CMAKE_REQUIRED_LIBRARIES}|${CMAKE_REQUIRED_INCLUDES}|${CMAKE_REQUIRED_LINK_OPTIONS}|${CMAKE_OSX_DEPLOYMENT_TARGET}|${CMAKE_OSX_SYSROOT}"
)
if(NOT _rdb_probe_signature STREQUAL RDB_PLATFORM_PROBE_SIGNATURE)
  foreach(
    _rdb_probe_result
    RDB_HAS_CLOCK_NANOSLEEP
    RDB_HAS_MACH_TIME_H
    RDB_HAS_SCHED_SETSCHEDULER
    RDB_HAS_SCHED_AFFINITY
    RDB_HAS_MLOCKALL
    RDB_HAS_MCL_ONFAULT
    RDB_HAS_PTHREAD_SCHEDPARAM_CALLABLE
    RDB_HAS_ROBUST_MUTEX
    RDB_HAS_SYSCTL_KERN_PROC
    RDB_HAS_LD_WRAP
    RDB_HAS_STATVFS_CALLABLE)
    unset(${_rdb_probe_result} CACHE)
  endforeach()
  set(RDB_PLATFORM_PROBE_SIGNATURE
      "${_rdb_probe_signature}"
      CACHE INTERNAL "Wejscia prob PlatformChecks, z ktorymi policzono wyniki w pamieci podrecznej")
  message(STATUS "PlatformChecks: proby liczone od nowa (zmienione wejscia albo pierwsza konfiguracja)")
endif()

# Wyniki prob usunietych albo przemianowanych (#423, #428). Nic ich nie czyta,
# ale pamiec podreczna istniejacego katalogu build trzymalaby je bez konca.
foreach(
  _rdb_obsolete
  RDB_HAS_PTHREAD_SCHEDPARAM
  RDB_HAS_PIPE2
  RDB_HAS_PIPE2_CALLABLE
  RDB_HAS_STATVFS)
  unset(${_rdb_obsolete} CACHE)
endforeach()

# --- czas ---------------------------------------------------------------
check_cxx_source_compiles(
  "#include <ctime>
   int main() {
     timespec deadline{};
     return clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr);
   }"
  RDB_HAS_CLOCK_NANOSLEEP)
check_include_file_cxx("mach/mach_time.h" RDB_HAS_MACH_TIME_H)

# --- szeregowanie czasu rzeczywistego -----------------------------------
check_cxx_source_compiles(
  "#include <sched.h>
   int main() {
     sched_param parameters{};
     return sched_setscheduler(0, SCHED_FIFO, &parameters);
   }"
  RDB_HAS_SCHED_SETSCHEDULER)
check_cxx_source_compiles(
  "#include <sched.h>
   int main() {
     cpu_set_t cpus{};
     return sched_getaffinity(0, sizeof(cpus), &cpus);
   }"
  RDB_HAS_SCHED_AFFINITY)
check_cxx_source_compiles(
  "#include <sys/mman.h>
   int main() { return mlockall(MCL_CURRENT); }"
  RDB_HAS_MLOCKALL)
check_cxx_source_compiles("#include <sys/mman.h>
   int main() { return MCL_ONFAULT; }" RDB_HAS_MCL_ONFAULT)
check_cxx_source_compiles(
  "#include <pthread.h>
   int main() {
     struct sched_param sp{};
     int policy = 0;
     return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) +
            pthread_getschedparam(pthread_self(), &policy, &sp);
   }"
  RDB_HAS_PTHREAD_SCHEDPARAM_CALLABLE)
# Stara proba atrybutow watku nie moze przeslonic wyniku obu wywolan.
# Na Darwinie oczekiwane 1 (oba wywolania sa w libSystem), dlatego
# PTHREAD_SCHEDPARAM nie ma na liscie zer Darwina nizej: falszywe 0 zatrzyma
# konfiguracje, zamiast dac po cichu binarke bez SCHED_FIFO. Wynik tej proby na
# Darwinie nie byl jeszcze zmierzony (#423).
set(RDB_HAS_PTHREAD_SCHEDPARAM "${RDB_HAS_PTHREAD_SCHEDPARAM_CALLABLE}")

# --- muteks miedzyprocesowy ---------------------------------------------
# Sprawdzane jako para: sam PTHREAD_MUTEX_ROBUST bez pthread_mutex_consistent
# nie da sie uzyc, a Darwin nie ma zadnego z nich.
check_cxx_source_compiles(
  "#include <pthread.h>
   int main() {
     pthread_mutexattr_t a;
     pthread_mutexattr_init(&a);
     pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
     pthread_mutex_t m;
     pthread_mutex_init(&m, &a);
     return pthread_mutex_consistent(&m);
   }"
  RDB_HAS_ROBUST_MUTEX)

# --- procesy ------------------------------------------------------------
check_cxx_source_compiles(
  "#include <sys/types.h>
   #include <sys/sysctl.h>
   int main() {
     int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, 1};
     struct kinfo_proc kp;
     size_t len = sizeof(kp);
     return sysctl(mib, 4, &kp, &len, nullptr, 0);
   }"
  RDB_HAS_SYSCTL_KERN_PROC)

# --- konsolidator -------------------------------------------------------
# --wrap przekierowuje odwolania do symbolu na __wrap_<symbol>, a
# __real_<symbol> na oryginal. Uzywaja tego trzy testy jednostkowe do
# wstrzykiwania EINTR w pread i write. Opcja jest rozszerzeniem GNU ld/lld; ld64
# Apple'a odrzuca ja bledem "unknown option", wiec te trzy binaria trzeba tam
# zlozyc inaczej - patrz test/UnitTest/syscallWrap.hpp.
cmake_push_check_state()
list(APPEND CMAKE_REQUIRED_LINK_OPTIONS "-Wl,--wrap=rdb_wrap_probe")
check_cxx_source_compiles(
  "int rdb_wrap_probe() { return 0; }\nint main() { return rdb_wrap_probe(); }"
  RDB_HAS_LD_WRAP)
cmake_pop_check_state()

# --- rozne --------------------------------------------------------------
# Budzet pamieci dzielonej wymaga obu funkcji: statvfs dla sciezki zapasowej
# oraz fstatvfs dla deskryptora obiektu POSIX-owej pamieci dzielonej.
check_cxx_source_compiles(
  "#include <sys/statvfs.h>
   int main() {
     struct statvfs vfs{};
     return statvfs(\"/\", &vfs) + fstatvfs(0, &vfs);
   }"
  RDB_HAS_STATVFS_CALLABLE)
# Stary wynik dla samego statvfs nie moze przeslonic proby obu wywolan.
set(RDB_HAS_STATVFS "${RDB_HAS_STATVFS_CALLABLE}")

cmake_pop_check_state()

# --- narzedzia zewnetrzne wolane w czasie dzialania ---------------------
# boost::stacktrace z zapleczem ADDR2LINE uruchamia ten program przy kazdym
# zbieraniu sladu. Bez niego zaplecze musi byc inne - patrz
# src/rdb/lib/payload.cc.
find_program(PROG_ADDR2LINE addr2line)
if(PROG_ADDR2LINE)
  set(RDB_HAS_ADDR2LINE 1)
else()
  set(RDB_HAS_ADDR2LINE 0)
endif()
message(STATUS "RDB_HAS_ADDR2LINE=${RDB_HAS_ADDR2LINE}")

# --- kontrakty jadra, nie funkcje biblioteki ----------------------------
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(RDB_OS_LINUX 1)
  set(RDB_OS_DARWIN 0)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  set(RDB_OS_LINUX 0)
  set(RDB_OS_DARWIN 1)
else()
  set(RDB_OS_LINUX 0)
  set(RDB_OS_DARWIN 0)
  message(
    WARNING
      "Nieznany system '${CMAKE_SYSTEM_NAME}': zywotnosc procesow i tozsamosc uslugi beda dzialac w trybie zdegradowanym."
  )
endif()

# systemd istnieje wylacznie na Linuksie; launchd wylacznie na Darwinie.
set(RDB_HAS_SYSTEMD ${RDB_OS_LINUX})
set(RDB_HAS_LAUNCHD ${RDB_OS_DARWIN})

# /proc jest interfejsem jadra Linuksa. Darwin ma na to sysctl (probe wyzej).
set(RDB_HAS_PROCFS ${RDB_OS_LINUX})

foreach(
  _rdb_feature
  RDB_HAS_CLOCK_NANOSLEEP
  RDB_HAS_MACH_TIME_H
  RDB_HAS_SCHED_SETSCHEDULER
  RDB_HAS_SCHED_AFFINITY
  RDB_HAS_MLOCKALL
  RDB_HAS_MCL_ONFAULT
  RDB_HAS_PTHREAD_SCHEDPARAM
  RDB_HAS_ROBUST_MUTEX
  RDB_HAS_SYSCTL_KERN_PROC
  RDB_HAS_LD_WRAP
  RDB_HAS_STATVFS)
  if(${_rdb_feature})
    set(${_rdb_feature} 1)
  else()
    set(${_rdb_feature} 0)
  endif()
  message(STATUS "${_rdb_feature}=${${_rdb_feature}}")
endforeach()

# --- sciezki zapasowe: tylko z deklaracji, nigdy z przypadku ------------
# Kazda proba z listy ponizej wybiera w kodzie galaz GLOWNA (1) albo ZAPASOWA (0):
#
#   CLOCK_NANOSLEEP     sen absolutny na mach_wait_until zamiast clock_nanosleep
#   ABSOLUTE_SLEEP      sen WZGLEDNY o czas pozostaly do terminu bezwzglednego - blad sie nie
#                       kumuluje, przepada tylko wywlaszczenie miedzy odczytem zegara a zasnieciem;
#                       0 tylko wtedy, gdy nie ma ani clock_nanosleep, ani mach_time
#   SCHED_SETSCHEDULER  SCHED_FIFO przez pthread_setschedparam zamiast sched_setscheduler(0, ...);
#                       zasieg ten sam - w obu galeziach tylko watek wolajacy
#   PTHREAD_SCHEDPARAM  pthread_[gs]etschedparam w zapasowej galezi SCHED_SETSCHEDULER;
#                       bez obu interfejsow aktywacja RT zglasza niepowodzenie
#   SCHED_AFFINITY      bez rozdzielenia watku RT i watku komunikacji
#   MLOCKALL            strony pamieci nieblokowane
#   MCL_ONFAULT         samo MCL_CURRENT, bez blokowania nowych mapowan
#   ROBUST_MUTEX        zamek atomowy magistrali zamiast robust mutexa (bus.cpp); smierc wlasciciela
#                       muteksu kolejki IPC wychodzi dopiero po limicie zajecia (CMakeLists.txt, #410)
#   LD_WRAP             podmiana wywolan systemowych w testach przez dlsym
#   ADDR2LINE           slad stosu bez numerow linii (payload.cc)
#   STATVFS             brak pomiaru budzetu pamieci dzielonej; bez zamiennika,
#                       shmBudget.cpp odmawia kompilacji nawet po deklaracji
#   BOOST_POSIX_SHM     obiekty IPC Boosta jako zwykle pliki zamiast shm_open;
#                       budzet mierzony z katalogu, bez sondy shm_open. Proba
#                       siedzi w CMakeLists.txt (za find_package(Boost)) i tam
#                       sprawdza deklaracje sama
#
# Falszywe 0 - brak _GNU_SOURCE, nietypowe naglowki, inny konsolidator - nie
# daje zadnego bledu kompilacji, tylko po cichu inna binarke: na Linuksie zamek
# atomowy zamiast robust mutexa albo sen wzgledny zamiast clock_nanosleep.
# Galaz zapasowa wolno wiec wybrac WYLACZNIE z deklaracji: RDB_PLATFORM_FALLBACKS
# wylicza dopuszczone, a kazde 0 spoza tej listy zatrzymuje konfiguracje. Na
# Linuksie lista jest pusta - to platforma pomiarowa, a na master zadnej z tych
# galezi nie bylo. Na Darwinie sa to zera zmierzone przy portowaniu na Apple
# silicon (macOS 27, Apple clang 21). Proba, ktora da 1, wybiera galaz glowna i
# nie wymaga zadnej deklaracji - tak Darwin skorzysta z clock_nanosleep albo
# robust mutexa, jesli kiedys sie pojawia.
#
# ABSOLUTE_SLEEP nie trafia do platformConfig.h: to warunek na dwie proby naraz
# (galaz #else w rtAbsoluteSleep, executor_rt.cpp), potrzebny tylko tej kontroli.
if(RDB_HAS_CLOCK_NANOSLEEP OR RDB_HAS_MACH_TIME_H)
  set(RDB_HAS_ABSOLUTE_SLEEP 1)
else()
  set(RDB_HAS_ABSOLUTE_SLEEP 0)
endif()

if(RDB_OS_DARWIN)
  set(_rdb_default_fallbacks
      CLOCK_NANOSLEEP
      SCHED_SETSCHEDULER
      SCHED_AFFINITY
      MCL_ONFAULT
      ROBUST_MUTEX
      LD_WRAP
      ADDR2LINE
      BOOST_POSIX_SHM)
else()
  set(_rdb_default_fallbacks "")
endif()
set(RDB_PLATFORM_FALLBACKS
    "${_rdb_default_fallbacks}"
    CACHE STRING
          "Swiadomie dopuszczone sciezki zapasowe (lista nazw, patrz cmake/PlatformChecks.cmake)")

set(_rdb_fallback_chosen "")
set(_rdb_fallback_undeclared "")
foreach(
  _rdb_probe
  CLOCK_NANOSLEEP
  ABSOLUTE_SLEEP
  SCHED_SETSCHEDULER
  PTHREAD_SCHEDPARAM
  SCHED_AFFINITY
  MLOCKALL
  MCL_ONFAULT
  ROBUST_MUTEX
  LD_WRAP
  ADDR2LINE
  STATVFS)
  if(NOT RDB_HAS_${_rdb_probe})
    if(_rdb_probe IN_LIST RDB_PLATFORM_FALLBACKS)
      list(APPEND _rdb_fallback_chosen ${_rdb_probe})
    else()
      list(APPEND _rdb_fallback_undeclared ${_rdb_probe})
    endif()
  endif()
endforeach()

if(_rdb_fallback_undeclared)
  message(
    FATAL_ERROR
      "Proby platformy wybralyby niezadeklarowane sciezki zapasowe: ${_rdb_fallback_undeclared}\n"
      "Najpierw sprawdz, czy to nie falszywe 0 - wynik kazdej proby jest w CMakeFiles/CMakeConfigureLog.yaml. "
      "Jesli sciezka zapasowa jest zamierzona, zadeklaruj ja jawnie: "
      "-DRDB_PLATFORM_FALLBACKS=\"<nazwy oddzielone srednikiem>\" (obecnie: '${RDB_PLATFORM_FALLBACKS}').")
endif()
if(_rdb_fallback_chosen)
  message(STATUS "Swiadomie wybrane sciezki zapasowe: ${_rdb_fallback_chosen}")
endif()
