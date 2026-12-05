#include "executorsm.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <ctime>  // kotwica osi czasu pętli: clock_gettime, timespec
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include <spdlog/sinks/basic_file_sink.h>  // support for basic file logging
#include <spdlog/spdlog.h>
#include <boost/interprocess/exceptions.hpp>
#include <boost/system/error_code.hpp>

#include "bus.hpp"
#include "dataModel.hpp"
#include "executor_rt.hpp"
#include "executorsmState.hpp"
#include "fatalError.hpp"
#include "ipcServer.hpp"
#include "persistentCounter.hpp"
#include "planSource.hpp"
#include "rdb/error.hpp"
#include "rdb/probe.hpp"  // sondy E1/E2E, K6, E4
#include "serviceControl.hpp"
#include "shmBudget.hpp"
#include "uxSysTermTools.hpp"

// #include "antlr4-runtime/tree/ParseTree.h"

// extern antlr4::tree::ParseTree *pTree;

namespace IPC = boost::interprocess;

using namespace CRationalStreamMath;
// Stan wspolny wykonawcy - patrz executorsmState.hpp.
using namespace esm;

namespace {
constexpr std::chrono::milliseconds kIdleLoopSleep{100};

/// Raport bledu silnika, ktory konczy proces: zatrzask PRZED komunikatem (handler atexit ma
/// poznac prawde takze wtedy, gdy wypis sie nie uda), potem "FATAL: <tresc>" na stderr - tego
/// wiersza szuka test/IntegrationTest/fatal_exit_path - i log krytyczny. Kod wyjscia ustala
/// wolajacy (EXIT_FAILURE). Ta sama tresc co w daemonFatalExit (fatalError.hpp), ale BEZ
/// std::exit: run() ma jeszcze posprzatac IPC wlasnymi rekami.
void reportEngineFailure(const rdb::Error &error) {
  if (error.code() != rdb::Errc::IO) fatalErrorRaised.store(true, std::memory_order_release);
  std::cerr << (error.code() == rdb::Errc::IO ? "\nFATAL (environment): " : "\nFATAL: ") << error.message() << '\n';
  SPDLOG_CRITICAL("Engine error ({}): {}", rdb::errcName(error.code()), error.message());
}

/// Katalog blokad instancji dla sprzatania przy wyjsciu. Kopia, a nie odczyt przez
/// serviceGuardPtr: po normalnym powrocie z run() straznika juz nie ma, a sprzatac trzeba
/// takze wtedy. Obiekt statyczny zbudowany przed rejestracja cleanup() niszczy sie po niej.
std::string exitSweepLockDir;

/// Publikacja modelu epoki dla watku komunikacyjnego, zdejmowana przy KAZDYM wyjsciu z zakresu.
///
/// Watek komunikacyjny siega po globalny pProc bez wlasnej wiedzy o epokach (dumpManager,
/// executorsm::getAdHoc), wiec wskaznik musi zgasnac POD BLOKADA EPOKI, zanim model zostanie
/// rozebrany. Samo core_mutex nie wystarcza: zatrzymuje wylacznie komendy jeszcze
/// nieprzebudzone, a ta, ktora jest juz w srodku handlera, czyta pProc na nowo.
///
/// Dlaczego RAII, a nie blok na koncu petli - jak bylo do tej pory. Poprzednia wersja gasila
/// pProc instrukcjami na normalnej drodze wyjscia, co bylo poprawne dokladnie tak dlugo, jak
/// dlugo TA DROGA BYLA JEDYNA. Pilnowal tego komentarz zakazujacy `break` w srodku petli
/// slotow - zakaz, ktorego nie egzekwuje nic poza uwaga czytajacego. Faza 1 refaktoru zamienia
/// bledy krytyczne warstwy magazynu na wyjatki, a wyjatek jest wlasnie takim `break`: wychodzi
/// z petli z pominieciem tego bloku, niszczy `proc` przy odwijaniu stosu i zostawia watkowi
/// komunikacyjnemu wskaznik na rozebrany model. Straznik zamienia zakaz na niezmiennik.
///
/// @note Obiekt MUSI byc zadeklarowany PO `proc`: destruktory biegna w odwrotnej kolejnosci
/// deklaracji, wiec dopiero wtedy zgaszenie wskaznika wypada przed rozbiorka modelu.
class EpochPublication {
 public:
  explicit EpochPublication(dataModel &model) {
    {
      // Publikacja pod obiema blokadami: blokada epoki wpuszcza handlery dopiero do modelu
      // gotowego, core_mutex niesie powiadomienie do czekajacych na cv.
      std::scoped_lock lock(plan_epoch_mutex, core_mutex);
      pProc = &model;
    }
    cv.notify_all();
  }

  /// Zgas publikacje teraz. Idempotentne - wolane wprost na drodze normalnej, zeby ustalic
  /// kolejnosc wobec broadcastOutOfBusiness(), i przez destruktor na kazdej innej.
  void retire() {
    {
      std::scoped_lock lock(plan_epoch_mutex, core_mutex);
      if (pProc == nullptr) return;  // juz zgaszone - drugie wywolanie nic nie zmienia
      pProc             = nullptr;
      dataModelExpected = false;
    }
    cv.notify_all();
  }

  /// Destruktor nie rzuca: scoped_lock na std::mutex moze teoretycznie rzucic system_error,
  /// a wyjatek z destruktora w trakcie odwijania stosu to std::terminate. Zgaszenie wskaznika
  /// jest wazniejsze niz zgloszenie, ze nie dalo sie wziac muteksu.
  ~EpochPublication() {
    try {
      retire();
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }

  EpochPublication(const EpochPublication &)            = delete;
  EpochPublication &operator=(const EpochPublication &) = delete;
  EpochPublication(EpochPublication &&)                 = delete;
  EpochPublication &operator=(EpochPublication &&)      = delete;
};
}  // namespace

void cleanup() {
  // Blad krytyczny w usludze systemd: plan, ktory zabil proces, nie moze wrocic przy
  // restarcie. Plik zapytan zostaje oprozniony, wiec jednostka wstaje w trybie bezczynnym
  // i czeka na kolejne `xqry --reset`. Bez tego Restart=on-failure zapetla start na tym
  // samym planie - a stan zerowy jest jedynym stanem, o ktorym wiadomo, ze wstanie.
  // Pierwsza czynnosc sprzatania: dalej zwalniamy blokade, po ktorej moze juz wystartowac
  // nastepna instancja i przeczytac ten plik.
  if (fatalErrorRaised.load(std::memory_order_acquire) && !serviceQueryFilePath.empty()) {
    if (servicecontrol::writeQueryFile("", serviceQueryFilePath))
      SPDLOG_CRITICAL("Fatal error: query file '{}' cleared; the service unit will restart with no plan.", serviceQueryFilePath);
    else
      SPDLOG_CRITICAL("Fatal error: could NOT clear query file '{}'; the service unit may restart into the same plan.",
                      serviceQueryFilePath);
  }
  {
    // try_lock, nie lock. FatalError w slocie przetwarzania uruchamia ten handler W WATKU,
    // ktory trzyma core_mutex przez caly dataModel::processRows(); bezwarunkowe lock() czekalo
    // do 2026-09-14 na muteks trzymany przez samego siebie i proces wisial do SIGKILL. Licznik
    // jest atomowy, muteks sluzy tylko temu, zeby czekajacy na cv nie zgubili pobudki -- a gdy
    // go nie dostaniemy, trzyma go watek, ktory wlasnie konczy proces.
    std::unique_lock lock(core_mutex, std::try_to_lock);
    if (iLoopLimitCnt != executorsm::stop_now) {
      SPDLOG_WARN("Cleanup: Setting iLoopLimitCnt to stop_now.");
      iLoopLimitCnt = executorsm::stop_now;
      std::cout << "Cleanup!" << '\n';
    }
  }
  cv.notify_all();
  // Obiekty IPC kasujemy tylko z wnetrza run(). Po normalnym powrocie run() zrobil to sam, a straznik
  // zwolnil juz blokade tozsamosci: kasowanie po nazwie trafialoby w obiekty instancji, ktora
  // zdazyla wystartowac pod ta sama nazwa.
  if (serviceGuardPtr != nullptr) ipcServer.shutdownFromExitHandler();
  // Slot magistrali przed blokada, w tej samej kolejnosci co reszta sprzatania: dopiero
  // zwolniona blokada wpuszcza kolejna instancje, a ta czyta magistrale.
  if (busPtr != nullptr) busPtr->release();
  // Blokada uslugi na koncu: po niej moze juz wystartowac kolejna instancja, wiec
  // zwalniamy ja dopiero, gdy IPC jest posprzatane. releaseLock() jest idempotentny,
  // wiec pozniejszy destruktor straznika na sciezce normalnej nie zrobi nic drugi raz.
  if (serviceGuardPtr != nullptr) serviceGuardPtr->releaseLock();
  // Na koniec pozostalosci po instancjach zabitych, ktore same nie posprzataly (SIGKILL, OOM).
  // Bezpieczne takze obok zywych instancji - patrz sweepAbandonedResources. Wlasny segment
  // magistrali zostaje na sciezce FatalError: odwzorowanie trwa do konca procesu, wiec
  // skasuje go dopiero nastepne sprzatanie.
  if (!exitSweepLockDir.empty()) sweepAbandonedResources(exitSweepLockDir);
}

void executorsm::collectAwaitedStreams(TimeLine &tl, qTree *coreInstancePtr) {
  RDB_ASSERT(coreInstancePtr != nullptr, "executorsm::collectAwaitedStreams: coreInstancePtr is null");
  // assign/clear zamiast konstrukcji: pojemnosc obu wektorow zostaje z poprzedniego taktu,
  // wiec przy niezmienionym planie ten przebieg nie alokuje NICZEGO. Poprzednio powstawal tu
  // wezel drzewa czerwono-czarnego plus std::string na kazdy nalezny strumien - w kazdym takcie.
  dueMask_.assign(coreInstancePtr->size(), 0);
  dueNames_.clear();
  std::size_t position = 0;
  for (const auto &it : *coreInstancePtr) {
    if (tl.isThisDeltaAwaitCurrentTimeSlot(it.rInterval)) {
      dueMask_[position] = 1;
      dueNames_.emplace_back(it.id);
    }
    ++position;
  }
}

void executorsm::publishAxis(const TimeLine &tl) {
  axis_ = {.running = true, .now = tl.now(), .horizon = tl.horizon(), .fastest = tl.fastestInterval()};
}

rdb::Result<> executorsm::requestHorizonRestart() {
  // Rezerwuje ten, kto zdobyl flage wymiany (patrz planSwapInFlight). Zajeta flaga to reset
  // klienta w toku: przyjety zastapi plan biezacy, wiec restart jest zbedny; odrzucony zdejmie
  // flage po swojej walidacji i nastepna proba ja zdobedzie.
  for (bool idle = false; !planSwapInFlight.compare_exchange_strong(idle, true, std::memory_order_acq_rel); idle = false) {
    if (planResetRequested.load(std::memory_order_acquire)) return {};
    std::this_thread::yield();
  }
  std::string text;
  {
    std::scoped_lock lock(core_mutex);
    text = epochPlanText;
  }
  if (const std::string refusal = validatePlanText(text, true); !refusal.empty()) {
    planSwapInFlight.store(false, std::memory_order_release);
    return rdb::fail(rdb::Errc::Config, "restart at the time horizon refused: " + refusal);
  }
  {
    std::scoped_lock lock(core_mutex);
    pendingPlanText = std::move(text);
  }
  planResetRequested.store(true, std::memory_order_release);
  cv.notify_all();
  return {};
}

void executorsm::collectDueDevices(TimeLine &tl, dataModel &proc, const std::chrono::steady_clock::time_point wake) {
  deviceWaits_.clear();
  for (const auto &q : *coreInstancePtr) {
    if (q.kind != sourceKind::device || !tl.isThisDeltaAwaitCurrentTimeSlot(q.rInterval)) continue;
    // Wezel planu bez instancji (nieudane otwarcie) nie ma czego czytac; read() zwroci all-null.
    const auto found = proc.qSet.find(q.id);
    if (found == proc.qSet.end()) continue;
    auto *source = found->second->outputPayload->deviceSource();
    if (source == nullptr) continue;
    const auto timeout = effectiveDeviceTimeout(q, cfgSourcesTimeout, noClockMode);
    source->markAwaited(true);
    deviceWaits_.push_back({.source   = source,
                            .deadline = wake + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                   std::chrono::duration<double>(timeout.seconds))});
  }
}

int executorsm::run(qTree &coreInstance, FlockServiceGuard &guard, bus::Bus &xrdbbus, compiler &cm, vm_map &vm,
                    const AppConfig &cfg, std::string_view serverName, std::string_view systemdUnit) {
  initializationError               = {};
  executorsm::coreInstancePtr       = &coreInstance;
  executorsm::cmPtr                 = &cm;
  executorsm::cfgQueueBufferSeconds = cfg.ipcQueueBufferSeconds;
  executorsm::cfgMinQueueElements   = cfg.ipcMinQueueElements;
  executorsm::cfgRtPriority         = cfg.schedulingRtPriority;
  executorsm::cfgStorageDir         = cfg.storageDir;
  executorsm::cfgUnrestricted       = cfg.serviceUnrestricted;
  executorsm::cfgHistoryMemoryMib   = cfg.historyMemoryMib;
  executorsm::cfgDefaultRetention   = cfg.defaultRetention;
  executorsm::cfgSourcesTimeout     = cfg.sourcesTimeoutSeconds;
  executorsm::cfgHorizonRestart     = cfg.timingHorizonRestart;
  // Tryb nieograniczony zostawia slad w dzienniku ZAWSZE, nie tylko przy pierwszej regule:
  // po incydencie pytanie brzmi "czy ta instancja przyjmowala polecenia powloki", a odpowiedz
  // ma byc w logu startu, a nie do odtworzenia z pliku konfiguracyjnego, ktory mogl sie zmienic.
  if (executorsm::cfgUnrestricted)
    SPDLOG_WARN(
        "service.unrestricted = true: a plan accepted over the reset channel MAY carry DO SYSTEM rules, "
        "so anyone able to open this instance's IPC objects can run shell commands as this user.");
  // Dyrektywy sa jeszcze w drzewie: dataModel usunie je dopiero przy budowie modelu.
  executorsm::activeStorageDir = planStorageDir(coreInstance, cfg.storageDir);
  dataModelExpected            = !coreInstance.empty();
  untilEofMode                 = vm.contains("until-eof");
  verboseMode                  = vm.contains("verbose");
  noClockMode                  = vm.contains("no-clock");
  // Plik zapytan uslugi. Nadpisuje go przyjety plan i oprozniaja skutki bledu krytycznego,
  // wiec wskazuje go WYLACZNIE instancja bedaca jednostka systemd: plik `.rql` operatora,
  // ktory uruchomil xretractor z terminala, jest jego wlasnoscia, a nie stanem uslugi.
  if (!systemdUnit.empty()) {
    serviceQueryFilePath = guard.getServiceQueryFile().empty() ? cfg.serviceQueryFile : guard.getServiceQueryFile();
    SPDLOG_INFO("Service unit '{}': plan reloads are persisted to '{}'.", systemdUnit, serviceQueryFilePath);
  }

  // Zakres waznosci wskaznika na straznika - patrz komentarz przy serviceGuardPtr.
  // RAII, a nie zerowanie przy kazdym `return`, bo run() ma ich kilka.
  struct LockGuardScope {
    explicit LockGuardScope(FlockServiceGuard &g) { serviceGuardPtr = &g; }
    ~LockGuardScope() { serviceGuardPtr = nullptr; }
  } lockGuardScope(guard);

  struct BusScope {
    explicit BusScope(bus::Bus &b) { busPtr = &b; }
    ~BusScope() { busPtr = nullptr; }
  } busScope(xrdbbus);

  exitSweepLockDir = guard.lockDirectory();

  // Launcher musi wejsc tutaj z przejeta blokada i roszczeniem magistrali. To jest granica
  // transakcji startowej: oba zasoby zostaly zdobyte przed kasowaniem artefaktow i pozostaja
  // wazne do konca executora. Brak blokady oznacza blad kolejnosci wywolan, nie zwykla kolizje.
  if (!guard.isLockActive()) {
    SPDLOG_ERROR("Executor started without an active instance lock.");
    return system::errc::state_not_recoverable;
  }

  ipcServer.setServerName(serverName);
  if (!serverName.empty()) SPDLOG_INFO("Instance name: {}", serverName);

  // atexit dopiero po przejeciu blokady i slotu. Proces, ktory odpadl w launcherze, nie moze
  // miec handlera kasujacego IPC lub zwalniajacego cudze zasoby.
  std::atexit(cleanup);

  // Hak K1 testu it_fatal_exit_path (#473). Brak katalogu STORAGE jest juz K2 preflight,
  // a sciezka FatalError przed budowa modelu nadal musi sprawdzac sprzatanie atexit.
  if (std::getenv("RDB_FAULT_FATAL_AT_START") != nullptr)
    FatalError("fault hook RDB_FAULT_FATAL_AT_START: fatal error at startup");

  std::string percounterFilename{"{notinitialized}"};
  for (const auto &it : coreInstance)
    if (it.id == ":ROTATION") {
      percounterFilename = it.filename;
    }

  // Licznik rotacji, ktorego nie da sie wczytac, konczy start ta sama droga co blad silnika w
  // epoce (patrz reportEngineFailure). Do 2026-10 konstruktor rzucal tu IOError/ConfigError PRZED
  // blokiem try ponizej, wiec wyjatek nie mial kto zlapac: std::terminate, kod 134, bez FATAL.
  if (percounterFilename != "{notinitialized}") {
    auto counter = PersistentCounter::create(percounterFilename);
    if (!counter) {
      reportEngineFailure(counter.error());
      // Galaz EXIT_FAILURE jest dzis martwa (analiza #521, etap 9b): create() zwraca wylacznie
      // Errc::IO - plik nieczytelny, tresc nie bedaca liczba nieujemna, nieudana rezerwacja
      // numeru (od #480 wszystkie to K4), a nieznany stan konczy proces przez rdb::fatal. Nie jest
      // to defekt: przypisanie kodu jest to samo co dla bledu silnika w petli epok ponizej, wiec gdy
      // create() zacznie zwracac inna kategorie, wyjdzie ona jak kazdy blad silnika (kod 1 i
      // zatrzask fatalErrorRaised). Rekomendacja: zostawic, nie zastepowac stalym EIO.
      return counter.error().code() == rdb::Errc::IO ? EIO : EXIT_FAILURE;
    }
    pCounterPtr = std::move(*counter);
  }

  auto retVal = system::errc::success;

  // Blad krytyczny silnika nie miesci sie w system::errc - musi wyjsc dokladnie kodem
  // EXIT_FAILURE, bo tego pilnuje test/IntegrationTest/fatal_exit_path i po tym kodzie
  // jednostka systemd odroznia awarie od zwyklego zatrzymania. Patrz catch nizej.
  bool fatalExitRequested = false;
  // Blad silnika z petli epok (rdb::Result). Petle przerywa `break`, a raport i kod wyjscia
  // wypadaja ZA petla - patrz reportEngineFailure. Do 2026-10 te sama droge szedl rzut
  // rdb::Error do catch na koncu tej funkcji; rdzen nie rzuca juz wyjatkow, wiec blad jest
  // wartoscia, a sciezka slotu nie ma ani jednego landing pada.
  std::optional<rdb::Error> engineError;

  // Sending service in thread. Warstwa protokolu wchodzi do transportu przez te
  // cztery wywolania zwrotne -- IpcServer nie zna qTree, dataModel ani compilera.
  ipcServer.start({
      .onCommand =
          [](const ptree &pt) {
            // Hak diagnostyczny testu regresyjnego it_fatal_exit_path, sciezka 'throw_in_command'.
            // Rzuca POZA wlasna granica bledu handlera: commandProcessor() ma swoj catch(std::exception)
            // i wyjatku wypuszczonego STAD nie zlapie nikt po stronie silnika. Zatrzymac go ma zapora
            // w IpcServer::commandLoop(); bez niej wychodzi z watku komunikacyjnego i konczy proces
            // przez std::terminate -- Z POMINIECIEM handlerow atexit, wiec segment i kolejki zostaja
            // w pamieci dzielonej. Warunkiem jest NAZWA komendy, zeby zatrzymanie serwera ('kill')
            // pozostalo osiagalne mimo wlaczonego haka.
            if (const char *faultyCommand = std::getenv("RDB_FAULT_THROW_IN_COMMAND");
                faultyCommand != nullptr && pt.get("db.message", "") == faultyCommand)
              throw std::runtime_error(std::string("RDB_FAULT_THROW_IN_COMMAND: wstrzyknieta awaria komendy '") + faultyCommand +
                                       "'");
            return executorsm::commandProcessor(pt);
          },
      // Stan predykatu musi zmienic sie POD core_mutex. Watek glowny czeka na ipcReady
      // pod tym samym muteksem (ponizej), a cv.wait zwalnia go dopiero w chwili
      // zablokowania. Ustawienie flagi bez muteksu pozwalalo trafic w okno miedzy
      // sprawdzeniem predykatu a zasnieciem watku glownego -- powiadomienie przepadalo
      // i start wisial na zawsze, nie reagujac nawet na SIGTERM.
      .onReady =
          [] {
            {
              std::scoped_lock lock(core_mutex);
              executorsm::ipcReady = true;
            }
            cv.notify_all();
          },
      // Sciezka blizniacza do onReady i ta sama regula muteksu: predykat zmienia sie pod
      // core_mutex, inaczej powiadomienie trafia w okno miedzy sprawdzeniem a zasnieciem.
      .onFailure =
          [] {
            {
              std::scoped_lock lock(core_mutex);
              executorsm::ipcFailed = true;
            }
            cv.notify_all();
          },
      .onCommandHandled =
          [] {
            // Fakt "pierwsza komenda zostala OBSLUZONA" zapisujemy BEZWARUNKOWO i w osobnym
            // zatrzasku. Poprzednia wersja podnosila bramke tylko wtedy, gdy widziala juz
            // iLoopLimitCnt == waitForXqry, a te flage watek glowny ustawia dopiero PO
            // zbudowaniu dataModel -- czyli dlugo po opublikowaniu blokady, na ktora czeka
            // klient. Komenda z tego okna gubila pobudke i serwer stal na bramce az do
            // nastepnej komendy (odtworzone 5/5 planem o 120 strumieniach).
            //
            // "Obsluzona", a nie "odebrana": zatrzask zdjety przed handlerem wpuszczal
            // przetwarzanie w srodek subskrypcji i pierwsze wiersze szly do jeszcze
            // nieistniejacej kolejki klienta -- uzasadnienie przy wywolaniu w ipcServer.cpp.
            {
              std::scoped_lock lock(core_mutex);
              firstQueryReceived = true;
            }
            cv.notify_all();
          },
      .shouldStop = [] { return iLoopLimitCnt == executorsm::stop_now; },
  });

  {
    std::unique_lock<std::mutex> lock(core_mutex);
    cv.wait(lock, [] { return executorsm::ipcReady.load() || executorsm::ipcFailed.load(); });
  }

  // Bez zasobow IPC instancja nie ma jak przyjac ani jednej komendy: nie odpowie na `xqry`,
  // nie przyjmie planu i nie da sie jej zatrzymac inaczej niz sygnalem. Konczymy wiec od razu
  // i z komunikatem, zamiast liczyc dla nikogo. Najczestsza przyczyna jest mierzalna z wyprzedzeniem
  // -- `xretractor -c --shmbudget <plan>` pokazuje, ile miejsca w pamieci dzielonej potrzeba.
  if (executorsm::ipcFailed.load()) {
    const shmbudget::Space fs = shmbudget::space();
    std::println(std::cerr, "xretractor: cannot create IPC resources; fixed reservation needs {}{}",  //
                 shmbudget::humanBytes(shmbudget::fixedReservationBytes()),
                 fs.known ? std::format(", shared memory has {} free", shmbudget::humanBytes(fs.available)) : std::string{});
    SPDLOG_ERROR("Startup aborted: IPC resources unavailable.");
    ipcServer.stop();
    ipcServer.removeAllObjects();
    return system::errc::no_buffer_space;
  }

  // Blokade mamy od poczatku run(), ale jej TRESC publikujemy dopiero teraz. Linia
  // "PID: <pid>" w pliku blokady jest dla klientow i dla testow sygnalem "serwer gotowy"
  // (kontrakt server_start w test/IntegrationTest/serverlib.sh), wiec nie moze
  // pojawic sie, zanim segment i kolejka komend beda istniec.
  guard.publishLockInfo();

  try {
    // Zatrzymanie klawiszem nalezy wylacznie do przebiegu nieograniczonego -- tylko dla niego
    // drukowany jest ponizej komunikat "Press any key to stop". Przebieg z zadeklarowanym
    // budzetem slotow konczy sie po tym budzecie i po niczym innym, bo jego wynik ma byc
    // powtarzalny. Bez tego warunku bajt czekajacy na terminalu konczyl petle PRZED pierwszym
    // slotem: proces wychodzil kodem 0, deskryptor juz istnial (powstaje przed petla), a plik
    // danych zostawal pusty -- tak padl it_agse_array na CI (2026-09-04). Ta sama pulapka, co
    // opisana w qry.cpp dla xqry (issue_215): na CI stdin bywa terminalem z bajtem w buforze.
    // Ctrl+C (SIGINT) zatrzymuje przebieg bez zmian, obiema drogami.
    //
    // O ograniczeniu przebiegu decyduje WARTOSC licznika, nie obecnosc opcji: --llimitqry ma
    // default_value, wiec vm.contains("llimitqry") jest zawsze prawda. Licznik ograniczony
    // liczy w dol do stop_now i nigdy nie przyjmuje wartosci inifitie_loop.
    const bool boundedRun   = iLoopLimitCnt != executorsm::inifitie_loop;
    const bool ignoreanykey = vm.contains("noanykey") || boundedRun;

    // Petla EPOK planu. Jedna epoka to jeden plan: pusty (tryb bezczynny) albo policzalny
    // (dataModel + os czasu + petla slotow). Epoka konczy sie zatrzymaniem procesu, klawiszem,
    // wyczerpaniem budzetu - albo przyjeta komenda `reset`, i tylko wtedy zaczyna sie nastepna.
    // Bez tej petli tryb bezczynny byl slepym zaulkiem: instancja bez planu nie miala jak go
    // przyjac inaczej niz przez restart procesu.
    while (iLoopLimitCnt != executorsm::stop_now) {
      dataModelExpected = !coreInstancePtr->empty();
      {
        // Stan osi poprzedniej epoki nie opisuje nastepnej (#640): do budowy osi `xqry --horizon`
        // liczy horyzont z planu, a ad hoc nie ma czego porownywac.
        std::scoped_lock lock(core_mutex);
        axis_.running = false;
      }

      if (coreInstancePtr->empty()) {
        //
        // Tryb bezczynny (idle): brak zapytań - nie budujemy dataModel ani TimeLine
        // (uniknięcie FatalError). Czekamy na zatrzymanie (SIGTERM / klawisz / limit iteracji),
        // utrzymując wątek komunikacyjny i blokadę usługi. pProc pozostaje null -
        // wątek komunikacyjny obsługuje to (komendy działają tylko gdy pProc != nullptr).
        //
        SPDLOG_INFO("Idle mode: no queries to process, waiting for a plan or a shutdown signal.");
        while (!_kbhit(ignoreanykey) && iLoopLimitCnt != executorsm::stop_now &&
               !planResetRequested.load(std::memory_order_acquire)) {
          if (iLoopLimitCnt != executorsm::inifitie_loop) {
            if (iLoopLimitCnt != executorsm::stop_now)
              iLoopLimitCnt--;
            else
              break;
          }
          if (!guard.isLockActive()) {
            SPDLOG_ERROR("CRITICAL ERROR: Lost service lock!");
            break;
          }
          std::this_thread::sleep_for(kIdleLoopSleep);
        }
      } else {
        // Tryb liczenia do konca wejscia: zrodla deklarowane czytamy bez zawijania, tak jakby kazda
        // deklaracja niosla ONESHOT. Bez tego pytanie "czy wejscie sie skonczylo" nie ma odpowiedzi -
        // zrodlo zawijane po koncu pliku wraca na jego poczatek i produkuje rekordy z danych, ktore
        // juz raz przeszly. Ustawienie musi nastapic PRZED konstrukcja dataModel, bo to ona tworzy
        // magazyny i przekazuje isOneShot do fabryki akcesorow. Deklaracja LOOP (#659) zostaje
        // zawijana: jednorekordowe zrodlo stalych wyczerpywalo sie po pierwszym okresie i konczylo
        // przebieg, zanim sygnal doszedl do konca.
        const bool until_eof_mode = untilEofMode;
        if (until_eof_mode)
          for (auto &q : *coreInstancePtr)
            if (q.isDeclaration() && !q.isLoop) q.isOneShot = true;

        // Hak testu it_plan_error_e4: zmiana pliku PO preflight, PRZED budowa modelu.
        // Jak bramka RDB_FAULT_ADHOC_OPEN_GATE, raz na proces i z ograniczonym czekaniem.
        static bool modelInitGateFired = false;
        if (const char *gate = std::getenv("RDB_FAULT_MODEL_INIT_GATE"); gate != nullptr && !modelInitGateFired) {
          modelInitGateFired = true;
          std::ofstream(std::string(gate) + ".ready").put('\n');
          constexpr auto kModelInitGatePollInterval = std::chrono::milliseconds(10);
          const auto deadline                       = std::chrono::steady_clock::now() + std::chrono::seconds(10);
          while (!std::filesystem::exists(std::string(gate) + ".release") && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(kModelInitGatePollInterval);
        }

        auto createdModel = dataModel::create(*coreInstancePtr);
        if (!createdModel) {
          const auto &error   = createdModel.error();
          initializationError = {.cls     = error.code() == rdb::Errc::IO ? rdb::ErrorClass::Environment : rdb::ErrorClass::Plan,
                                 .message = error.message(),
                                 .err     = error.err()};
          retVal =
              initializationError.cls == rdb::ErrorClass::Environment ? system::errc::io_error : system::errc::protocol_error;
          {
            std::scoped_lock lock(core_mutex);
            dataModelExpected = false;
            iLoopLimitCnt     = executorsm::stop_now;
          }
          cv.notify_all();
          break;
        }
        dataModel &proc = **createdModel;
        // PO `proc`, nie przed - patrz EpochPublication. Ta kolejnosc deklaracji jest cala
        // gwarancja, ze wskaznik gasnie zanim model zostanie rozebrany.
        EpochPublication epochPublication(proc);

        // Czy bramke --xqrywait zdjelo zatrzymanie procesu, a nie komenda klienta. Osobna
        // zmienna, a nie odczyt iLoopLimitCnt nizej: `stop_now` to wartosc 1, czyli dokladnie
        // to, co w liczniku zostawia `-m 1`, wiec warunek na liczniku zmienialby zachowanie
        // przebiegu z budzetem jednego slotu - a ten z bramka nie ma nic wspolnego.
        bool gateStoppedProcess = false;

        if (vm.contains("xqrywait")) {
          if (vm.contains("verbose")) std::cout << "Waiting for first query to start process.\n";
          // Warunek na zatrzasku, a nie na liczniku petli. Licznik niesie budzet slotow
          // z --llimitqry, wiec uzycie go jako flagi bramki kasowalo ten budzet: po
          // podniesieniu bramki wracala wartosc inifitie_loop, a nie zadane N. Skutek byl
          // wprost mierzalny -- `xretractor -m 5` konczyl sie sam, `xretractor -x -m 5`
          // chodzil bez konca. Zatrzask ustawiony PRZED wejsciem tutaj przepuszcza od razu,
          // wiec komenda z okna startowego nie ginie.
          //
          // Czekanie jest TERMINOWE, bo bramke musi zdejmowac takze zatrzymanie procesu, a
          // sygnalu nie da sie tu uslyszec inaczej. handleSignal() ustawia wylacznie
          // iLoopLimitCnt (notify_all nie jest async-signal-safe), wiec czekanie bezterminowe
          // nie mialo kto przerwac: `xretractor -x` bez ani jednej komendy przezywal SIGTERM
          // i schodzil dopiero na SIGKILL -- systemd czekal na to caly TimeoutStopSec.
          // Rozszerzenie samego predykatu nic by nie dalo, potrzebna jest wlasnie pobudka
          // z zegara. Takt 100 ms jest ponizej kazdego rozsadnego limitu zatrzymania.
          std::unique_lock<std::mutex> scoped_lock(core_mutex);
          while (!firstQueryReceived.load() && iLoopLimitCnt != executorsm::stop_now)
            cv.wait_for(scoped_lock, kIdleLoopSleep);
          gateStoppedProcess = !firstQueryReceived.load();
          if (vm.contains("verbose") && !gateStoppedProcess) std::cout << "First query received, starting processing loop.\n";
        }

        if (vm.contains("verbose")) coreInstancePtr->dumpCore();

        // Liczba zrodel DEVICE w planie (#347): plan bez nich nie placi w petli slotow nic - ani
        // migawki, ani drugiego zajecia blokady epoki. Przeliczana przy kazdej zmianie rewizji planu.
        // Zrodlo dolaczone importem w trakcie snu slotu nie jest jeszcze policzone; w pierwszym
        // slocie dostaje jedna probe nieblokujaca pod blokada (efektywnie TIMEOUT 0), pelny termin
        // od nastepnego naleznego slotu.
        const auto countDevices = [](const qTree &plan) {
          return std::ranges::count_if(plan, [](const query &q) { return q.kind == sourceKind::device; });
        };
        std::set<boost::rational<int>> timeIntervals;
        std::uint64_t observedAdHocPlanRevision;
        std::ptrdiff_t planDevices = 0;
        {
          std::scoped_lock lock(core_mutex);
          auto intervals = coreInstancePtr->getAvailableTimeIntervals();
          if (!intervals) {
            engineError = std::move(intervals).error();
            break;
          }
          timeIntervals             = std::move(*intervals);
          observedAdHocPlanRevision = adHocPlanRevision.load(std::memory_order_relaxed);
          planDevices               = countDevices(*coreInstancePtr);
          // Efektywny termin kazdego DEVICE, takze `-f` (wtedy 0). Poziom ERROR z powodu opisanego
          // przy wykazie D8 w executorsmAdHoc.cpp: Release wycina nizsze, a to jedna linia na
          // zrodlo na epoke.
          for (const std::string &line : deviceTimeoutReport(*coreInstancePtr, cfgSourcesTimeout, noClockMode))
            SPDLOG_ERROR("{}", line);
        }
        // Os czasu bez interwalu to niezmiennik TimeLine (RDB_ASSERT). Plan z samymi dyrektywami
        // przechodzi kompilacje, wiec odmowa nalezy tutaj - do 2026-10 rzucal ja konstruktor TimeLine.
        if (timeIntervals.empty()) {
          engineError = rdb::Error(rdb::Errc::Config, "plan holds no streams - only directives");
          break;
        }
        TimeLine tl(timeIntervals);
        {
          std::scoped_lock lock(core_mutex);
          publishAxis(tl);
        }
        // Restart na horyzoncie (#640) tylko po co najmniej jednym slocie epoki: os, ktora nie daje
        // ani jednego (podstawa poza int64), restartowalaby sie w nieskonczonosc.
        bool epochHasSlot = false;
        //
        // Main loop of data processing
        //
        // When this value is 0 - means we are waiting for key - other way watchdog
        //
        if (iLoopLimitCnt == executorsm::inifitie_loop && vm.contains("verbose")) std::cout << "Press any key to stop.\n";

        // Formatowanie wiersza jest warstwa protokolu, transport dostaje je jako callback.
        const IpcServer::RowFormatter formatRow = [this](const std::string &name) { return printRowValue(name); };

        // ZERO-step
        // Zatrzymanie, ktore zdjelo bramke --xqrywait, nie ma prawa policzyc ani jednego kroku:
        // proces konczony sygnalem zapisalby wtedy rekord zerowy do magazynu, choc nikt o niego
        // nie prosil. Sama petla ponizej i tak nie wykona obrotu (warunek stop_now).
        //
        // Do wprowadzenia EpochPublication staloby tu rowniez ostrzezenie, ze `break` w tym
        // miejscu ominalby zgaszenie pProc. Straznik czyni ten zakaz bezprzedmiotowym: pProc
        // gasnie na kazdej drodze wyjscia z epoki, takze przez `break` po bledzie silnika.
        if (!gateStoppedProcess) {
          std::scoped_lock epoch(plan_epoch_mutex);
          dueNames_.clear();
          // DEVICE nie ma kroku zerowego (#347), wiec nie ma tu czego rozglaszac.
          for (const auto &it : *coreInstancePtr)
            if (it.isDeclaration() && it.kind != sourceKind::device) dueNames_.emplace_back(it.id);
          // Hak it_zero_step_adhoc: klient ad-hoc musi dotrzec do handlera, gdy widoki
          // nazw sa juz zebrane. Plik .release zwalnia krok; limit chroni test przed zwisem.
          if (const char *gatePath = std::getenv("RDB_FAULT_ZERO_STEP_GATE"); gatePath != nullptr) {
            std::ofstream(gatePath).put('1');
            const auto releasePath = std::string(gatePath) + ".release";
            const auto deadline    = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!std::filesystem::exists(releasePath) && std::chrono::steady_clock::now() < deadline)
              std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          if (auto zeroStep = proc.processZeroStep(); !zeroStep) {
            engineError = std::move(zeroStep).error();
            break;
          }
          ipcServer.broadcast(dueNames_, formatRow);
        }
        // End of ZERO-step

        // Loop of data processing

        // Sonda E1/E2E: czas obliczeń slotu i latencja end-to-end (rdb/probe.hpp).
        // Uzbrajana dopiero zmienną RDB_BENCH_CSV; bez wkompilowanej sondy znika w całości.
        rdb::probe::slotProbe slotBench;

        struct timespec loop_anchor{};
        const bool rt_mode = vm.contains("realtime");
        // Tryb offline: oś czasu planu (interwały, wyrównanie slotów, ogon) pozostaje nietknięta -
        // znika wyłącznie czekanie na zegar ścienny, więc ciąg wyliczonych rekordów jest ten sam
        // co w przebiegu taktowanym. Wyklucza się z rt_mode; sprzeczność odrzuca launcher.
        const bool no_clock_mode = vm.contains("no-clock");
        if (rt_mode) {
          if (rtCheckAndPrint()) {
            rtActivate(cfgRtPriority);
            // Dopiero TERAZ znana jest maska wątku RT, więc dopiero teraz można z
            // niej wyliczyć rdzenie dla wątku komunikacyjnego. Bez tego przy
            // obciążeniu powyżej 100 % slotu wątek komunikacyjny nie dostaje CPU
            // i żaden klient nie zdąży się zarejestrować (issue_217, badanie W8).
            rtKeepThreadOffRtCpus(ipcServer.threadHandle());
          }
        }

        // Sonda E1/E2E otwierana PRZED kotwicą osi czasu: koszt otwarcia pliku nie może
        // obciążyć budżetu pierwszych slotów (transjent startowy ~20-47 ms w wake_lag --
        // sledztwo ~40 ms, JOURNAL.md 2026-07-18, Faza 3). Tak samo rtActivate
        // (mlockall/SCHED_FIFO) musi wykonać się przed kotwicą.
        slotBench.open();
        clock_gettime(CLOCK_MONOTONIC, &loop_anchor);
        slotBench.anchor(loop_anchor);

        // Wyjscie przy koncu wejscia (--until-eof) - ta sama droga co przy wyczerpaniu --llimitqry:
        // stop_now zdejmuje czekanie na klawisz ponizej petli, wiec przebieg wsadowy konczy sie sam.
        const auto stopAtEndOfInput = [&vm](const std::string &exhausted) {
          SPDLOG_INFO("End of input on declared stream '{}' - stopping (--until-eof).", exhausted);
          if (vm.contains("verbose")) std::cout << "End of input on stream '" << exhausted << "'. Stopping.\n";
          std::scoped_lock lock(core_mutex);
          iLoopLimitCnt = executorsm::stop_now;
        };

        while (!_kbhit(ignoreanykey) && iLoopLimitCnt != executorsm::stop_now &&
               !planResetRequested.load(std::memory_order_acquire)) {
          if (iLoopLimitCnt != executorsm::inifitie_loop) {
            if (iLoopLimitCnt != executorsm::stop_now)
              iLoopLimitCnt--;
            else
              break;
          }
          // Ostatni slot budzetu -m ustawia stop_now juz tutaj. Zatrzymanie, ktore przerywa sen
          // ponizej, musi byc od niego odroznialne, inaczej przerwanie zgubiloby ten slot.
          const bool lastBudgetSlot = iLoopLimitCnt == executorsm::stop_now;

          // Check if system service lock is still active
          if (!guard.isLockActive()) {
            SPDLOG_ERROR("CRITICAL ERROR: Lost service lock!");
            break;
          }

          // Szybka ścieżka wykonuje tylko odczyt atomowy. Pełny skan planu i
          // przebudowa osi następują wyłącznie po opublikowaniu importu ad hoc.
          const auto currentAdHocPlanRevision = adHocPlanRevision.load(std::memory_order_acquire);
          if (currentAdHocPlanRevision != observedAdHocPlanRevision) {
            std::scoped_lock lock(core_mutex);
            auto importedIntervals = coreInstancePtr->getAvailableTimeIntervals();
            if (!importedIntervals) {
              engineError = std::move(importedIntervals).error();
              break;
            }
            auto availableTimeIntervals = std::move(*importedIntervals);
            if (availableTimeIntervals != timeIntervals) {
              if (auto updated = tl.updateTimeIntervals(availableTimeIntervals); !updated) {
                engineError = std::move(updated).error();
                break;
              }
              publishAxis(tl);
              timeIntervals = std::move(availableTimeIntervals);
            }
            planDevices = countDevices(*coreInstancePtr);
            // Import również publikuje rewizję pod core_mutex. Ponowny odczyt
            // pod blokadą obejmuje wszystkie importy zakończone przed tym skanem.
            observedAdHocPlanRevision = adHocPlanRevision.load(std::memory_order_relaxed);
          }

          //
          // Inner time is counted in miliseconds
          // probably can be increased in faster machines
          //
          auto nextSlot = tl.getNextTimeSlot();
          if (!nextSlot) [[unlikely]] {
            // Horyzont osi (#640): blad silnika zamiast slotu, ktorego indeks rekordu wyszedlby poza int.
            // Komunikat dostaje nazwe strumienia najszybszego interwalu - to on wyznacza horyzont.
            rdb::Error horizonError = std::move(nextSlot).error();
            {
              std::scoped_lock lock(core_mutex);
              if (const std::string stream = coreInstancePtr->streamOfInterval(tl.fastestInterval()); !stream.empty())
                horizonError = rdb::Error(horizonError.code(), std::format("{} - stream '{}'", horizonError.message(), stream));
            }
            if (!cfgHorizonRestart || !epochHasSlot) {
              engineError = std::move(horizonError);
              break;
            }
            // `timing.horizon = "restart"`: epoka konczy sie zwykla droga, a petla epok buduje nastepna
            // z tekstu tego samego planu - jak po `xqry --reset`. Poziom ERROR jak przy wykazie D8:
            // Release wycina nizsze, a to jedna linia na epoke.
            if (auto restarted = requestHorizonRestart(); !restarted) {
              engineError = std::move(restarted).error();
              break;
            }
            SPDLOG_ERROR("{}; restarting the plan in a new epoch (timing.horizon = restart).", horizonError.message());
            if (vm.contains("verbose")) std::cout << "Time horizon reached. Restarting the plan.\n";
            break;
          }
          epochHasSlot                                        = true;
          const boost::rational<std::int64_t> currentTimeSlot = *nextSlot;
          const long deadlineMs                               = rtSlotDeadlineMs(currentTimeSlot);

          // Termin slotu = kotwica epoki + czas logiczny slotu, w kazdym trybie taktowanym. Czas
          // pracy slotu (obliczenia, faza DEVICE) nie przesuwa wiec nastepnych terminow. Po
          // chwilowym spoznieniu zalegle sloty ida kolejno bez snu, az wykonanie dogoni
          // harmonogram; zaden slot nie jest pomijany. Kotwica nie przesuwa sie nigdy, takze przy
          // trwalym przeciazeniu - zaleglosc wtedy rosnie, zamiast byc ukryta.
          // Przerwany sen jest ponawiany do tego samego terminu. Zatrzymanie, ktore przyszlo w
          // trakcie snu, konczy epoke przed slotem, ktorego termin jeszcze nie nadszedl.
          if (!no_clock_mode) {
            bool stopWhileAsleep = false;
            while (!rtAbsoluteSleep(loop_anchor, deadlineMs))
              if (!lastBudgetSlot && iLoopLimitCnt == executorsm::stop_now) {
                stopWhileAsleep = true;
                break;
              }
            if (stopWhileAsleep) break;
          }

          slotBench.beginSlot(deadlineMs);

          // Faza DEVICE (#347): przed blokadami modelu i przed beginCompute, wiec czekanie na zrodlo
          // zywe nie zatrzymuje watku komunikacyjnego i nie wchodzi do E1 (zostaje w e2e_ns sondy).
          // Pod blokada epoki tylko migawka naleznych zrodel; bajty trafiaja wylacznie do prywatnych
          // buforow akcesorow, a do modelu wnosi je dopiero processRows (fire). Terminy licza sie od
          // chwili przebudzenia, wiec laczne czekanie to maksimum, nie suma TIMEOUT.
          if (planDevices > 0) {
            const auto wake = std::chrono::steady_clock::now();
            {
              std::scoped_lock epoch(plan_epoch_mutex);
              collectDueDevices(tl, proc, wake);
            }
            rdb::awaitRecords(deviceWaits_);
            // Przy odczycie na poczatku slotu rekord all-null zza konca wejscia trafilby do
            // konsumentow TEGO slotu, wiec wyczerpanie DEVICE zatrzymuje przebieg przed nim.
            if (until_eof_mode &&
                std::ranges::any_of(deviceWaits_, [](const rdb::deviceWait &wait) { return wait.source->exhausted(); })) {
              std::string exhausted;
              {
                std::scoped_lock epoch(plan_epoch_mutex);
                exhausted = proc.exhaustedInputStream();
              }
              stopAtEndOfInput(exhausted);
              break;
            }
          }

          {
            // Slot liczy sie pod blokada epoki, bo MUTUJE model: processRows przepisuje payloady,
            // a broadcast siega po nie przez getPayload (releaseOnHold/revRead). Handler komendy
            // czyta te same liczniki i te sama mape qSet, wiec bez tego wykluczenia `xqry -d`
            // czytalby stan w trakcie zmiany. Blokada jest brana PRZED beginCompute: czekanie na
            // komende w locie nie ma prawa wejsc do mierzonego rdzenia E1, a samo zajecie
            // nieobciazonego muteksu to kilkadziesiat nanosekund. endSlot zostaje w srodku, zeby
            // zwolnienie blokady wypadlo poza pomiarem.
            std::scoped_lock epoch(plan_epoch_mutex);
            {
              // Zbior naleznych powstaje POD BLOKADA EPOKI, nie przed nia: maska jest pozycyjna,
              // wiec musi opisywac ten sam uklad planu, ktory zaraz policzy processRows. Import
              // ad hoc dopisuje wezly i przestawia kolejnosc (importFrom + compile), a idzie pod
              // ta sama blokade epoki - przed nia maska rozjechalaby sie z planem o jeden import.
              // Kolejnosc plan_epoch_mutex -> core_mutex jest ta sama co w handlerze komendy.
              // Wyznaczenie zostaje PRZED beginCompute, tak jak dotad: mierzony rdzen E1 to
              // nadal samo processRows.
              std::scoped_lock lock(core_mutex);
              collectAwaitedStreams(tl, coreInstancePtr);
              publishAxis(tl);
            }
            slotBench.beginCompute();
            // mierzony rdzeń obliczeń jednego interwału (E1); sprawdzenie wyniku to jedna galaz
            {
              std::scoped_lock core(core_mutex);
              // Haki it_service_abort (#475). TERMINATE: wyjatek przekracza noexcept pod obiema blokadami
              // slotu (std::terminate, SIGABRT). BADALLOC: zwykly bad_alloc, ktory lapie catch w executorsm::run.
              if (std::getenv("RDB_FAULT_TERMINATE_IN_SLOT") != nullptr) {
                std::cerr << "RDB_FAULT_TERMINATE_IN_SLOT: slot locked" << '\n';
                const auto fail = [] { throw std::bad_alloc{}; };
                [&fail]() noexcept { fail(); }();
              }
              if (std::getenv("RDB_FAULT_BADALLOC_IN_SLOT") != nullptr) throw std::bad_alloc{};
            }
            auto computed = proc.processRows(dueMask_, currentTimeSlot);
            slotBench.endCompute();
            if (!computed) [[unlikely]] {
              engineError = std::move(computed).error();
              break;
            }
            ipcServer.broadcast(dueNames_, formatRow);
            slotBench.endSlot();
          }

          // BINFILE i TEXTFILE sa czytane na koncu slotu, a ich rekord konsumuje dopiero slot nastepny.
          // Wyjscie z petli w tym miejscu wypada wiec dokladnie przed pierwszym rekordem, ktory
          // powstalby z all-null wstawionego za koniec wejscia. DEVICE sprawdza faza DEVICE wyzej.
          if (until_eof_mode) {
            const auto exhausted = proc.exhaustedInputStream();
            if (!exhausted.empty()) {
              stopAtEndOfInput(exhausted);
              break;
            }
          }
          // End of loop while( ! _kbhit(ignoreanykey) )
        }
        // Blad silnika w slocie przerwal petle slotow; konczy tez petle epok. Licznikow nie
        // raportujemy - opisywalyby przebieg urwany w polowie slotu.
        if (engineError.has_value()) break;

        // Raport liczników runtime (K6 materializacja, E4 praca na slot) po zakończeniu
        // mierzonej pętli, żeby zliczanie nie obciążało budżetu slotu.
        rdb::probe::reportRuntimeCounters();
        //
        // End of data processing loop
        //

        // Koniec epoki na drodze NORMALNEJ. Zgaszenie zostaje tutaj, mimo ze umie je zrobic
        // destruktor epochPublication, bo destruktor wypada dopiero za klamra ponizej - czyli
        // PO broadcastOutOfBusiness(). Kolejnosc "najpierw zgas, potem oglos koniec" jest
        // obserwowalna przez klienta, ktory na to ogloszenie odpowiada komenda, i nie ma
        // powodu jej zmieniac przy okazji uodparniania na wyjatki.
        //
        // Podzial pracy jest wiec taki: ten blok ustala KOLEJNOSC, straznik gwarantuje
        // ZAJSCIE. Powtorzenie jest zamierzone i nieszkodliwe - zgaszenie jest idempotentne,
        // a na drodze bledu silnika (`break` wyzej) ten blok po prostu sie nie wykonuje.
        epochPublication.retire();
        ipcServer.broadcastOutOfBusiness();
      }

      if (!planResetRequested.load(std::memory_order_acquire)) break;
      if (auto applied = applyPendingPlan(guard, xrdbbus, cfg); !applied) {
        engineError = std::move(applied).error();
        break;
      }
    }
    if (engineError.has_value()) {
      // Blad silnika konczy proces kodem EXIT_FAILURE z zatrzasnietym fatalErrorRaised - handler
      // atexit czysci wtedy plik zapytan uslugi i jednostka wstaje BEZ planu, ktory ja zabil.
      // Do 2026-10 ta sama polityka siedziala w catch(const rdb::Error&), ktory musial stac przed
      // catch(std::exception) napisanym dla awarii IPC: inaczej blad silnika wychodzil jako
      // "IPC Fail." z kodem EINTR i bez zatrzasku, a usluga wstawala w kolko na tym samym planie.
      // Wartosc zamiast rzutu usuwa cale to pytanie "kto to zlapie po drodze i za co uzna":
      // blad przechodzi przez petle jawnie, a ponizsze catch zostaja wylacznie dla bibliotek
      // zewnetrznych (Boost.Interprocess, ptree), ktore zglaszaja bledy wyjatkami.
      reportEngineFailure(*engineError);
      if (engineError->code() == rdb::Errc::IO)
        retVal = system::errc::io_error;
      else
        fatalExitRequested = true;
    } else if (iLoopLimitCnt != executorsm::stop_now) {
      // Klawisz, ktory zakonczyl OSTATNIA epoke, zdejmujemy raz - epoka przerwana
      // przeladowaniem planu nie konczy sie klawiszem, wiec nie ma tam czego pobierac.
      _getch();  // no wait ... feed key from kbhit
    }
  } catch (IPC::interprocess_exception &ex) {
    std::cerr << ex.what() << '\n' << "IPC::interprocess exception" << '\n';
    retVal = system::errc::no_child_process;
  } catch (std::exception &e) {
    // Nieoczekiwany wyjatek w petli (np. bad_alloc w slocie) obciaza plan jak FatalError:
    // cleanup() oprozni plik zapytan jednostki (#475). Wyjatek IPC wyzej to srodowisko (K4),
    // wiec plan zostaje.
    fatalErrorRaised.store(true, std::memory_order_release);
    std::cerr << "IPC Fail." << '\n';
    std::cerr << e.what() << '\n';
    SPDLOG_ERROR("catch exception: {}", e.what());
    retVal = system::errc::interrupted;
  }
  // Komunikat o sygnale zatrzymania wypisujemy tutaj, a nie w handleSignal(): to wspolne wyjscie
  // trybu bezczynnego, bramki --xqrywait i petli slotow, a logowanie jest tu legalne.
  if (const int signum = receivedSignal.load(); signum != 0) {
    switch (signum) {
      case SIGINT:
        SPDLOG_WARN("Received SIGINT, initiating shutdown...");
        break;
      case SIGTERM:
        SPDLOG_WARN("Received SIGTERM, initiating shutdown...");
        break;
      case SIGHUP:
        SPDLOG_WARN("Received SIGHUP, initiating shutdown...");
        break;
      default:
        SPDLOG_WARN("Received unknown signal: {}", signum);
        break;
    }
  }
  {
    std::scoped_lock lock(core_mutex);
    iLoopLimitCnt = executorsm::stop_now;
  }
  cv.notify_all();
  ipcServer.broadcastOutOfBusiness();
  ipcServer.stop();
  ipcServer.removeAllObjects();
  // Sprzatanie powyzej wykonuje sie TAKZE na sciezce krytycznej - to jedyna roznica wobec
  // dawnego std::exit, ktory wychodzil stad natychmiast i zostawial je handlerowi atexit.
  return fatalExitRequested ? EXIT_FAILURE : static_cast<int>(retVal);
}
