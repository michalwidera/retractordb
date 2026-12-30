#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <random>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include <fmt/ranges.h>                    // fmt::join - łączenie listy ścieżek konfiguracyjnych
#include <spdlog/sinks/base_sink.h>        // hak RDB_FAULT_SIGNAL_IN_LOG
#include <spdlog/sinks/basic_file_sink.h>  // support for basic file logging
#include <spdlog/spdlog.h>
#include <boost/algorithm/string.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/program_options.hpp>
#include <boost/regex.hpp>
#include <boost/system/error_code.hpp>

#include "config.h"  // Add an automatically generated configuration file
#include "constants.hpp"
#include "fatalError.hpp"  // fatalErrorRaised - zatrzask czytany przez executorsm::cleanup()
#include "humanDuration.hpp"
#include "lib/appConfig.hpp"
#include "lib/bus.hpp"
#include "lib/compiler.hpp"
#include "lib/executor_rt.hpp"
#include "lib/executorsm.hpp"
#include "lib/executorsmState.hpp"
#include "lib/lockManager.hpp"
#include "lib/persistentCounter.hpp"
#include "lib/planSource.hpp"
#include "lib/presenter.hpp"
#include "lib/processLimits.hpp"
#include "lib/qTree.hpp"
#include "lib/serverName.hpp"
#include "lib/serviceControl.hpp"
#include "lib/shmBudget.hpp"
#include "rdb/error.hpp"
#include "rdb/probe.hpp"  // baner buildu z sondami pomiarowymi
#include "rdb/rationalFormat.hpp"
#include "uxSysTermTools.hpp"

/// @brief Główny plik uruchamiający program, odpowiedzialny za parsowanie argumentów, obsługę sygnałów i koordynację działania programu.
///
/// program xretractor powinien:
/// - [launcher.xretractor.1~1] być budowany jako pojedynczy plik wykonywalny, który można uruchomić z linii poleceń.
///   Nietestowalne: wlasnosc budowy (jeden cel xretractor w src/retractor/CMakeLists.txt), nie zachowanie programu; kazdy test integracyjny uruchamia ten jeden plik.
/// - [launcher.xretractor.2~1] Przyjmować jako opcjonalny argument plik z zapytaniami RQL; brak pliku uruchamia tryb bezczynny (idle).
/// - [launcher.xretractor.3~1] Parsować ten plik i kompilować zapytania do postaci wewnętrznej reprezentacji (qTree).
/// - [launcher.xretractor.4~1] Uruchamiać wykonanie zapytań, zarządzać ich cyklem życia i obsługiwać wyniki.
/// - [launcher.xretractor.5~1] Obsługiwać sygnały systemowe (np. SIGINT, SIGTERM), aby umożliwić bezpieczne zatrzymanie programu.
/// - [launcher.xretractor.6~1] Zapewniać opcje konfiguracyjne, takie jak tryb tylko kompilacji, ciche działanie, generowanie diagramów itp.
/// - [launcher.xretractor.7~1] Logować istotne informacje o działaniu programu, błędach i wynikach do pliku logów (poza trybem usługowym)
/// - [launcher.xretractor.8~1] Być odpornym na błędy, zapewniając odpowiednie komunikaty o błędach i obsługę wyjątków.
///   Nietestowalne: wymaganie ogolne bez kryterium rozstrzygniecia; konkretne sciezki bledow przypinaja `it_exit_code_map-run`, `it_fatal_exit_path-run` i `it_env_error_exit-run`.
///
/// Niezależność od programu nadzorującego (supervisor):
/// - [launcher.xretractor.9~1] xretractor jest samodzielnym procesem i NIE wymaga do działania żadnego programu nadrzędnego
///   typu supervisor/orchestrator; musi w pełni funkcjonować uruchomiony bezpośrednio z linii poleceń.
///   Nietestowalne: brak zaleznosci od nadzorcy to wlasnosc architektury; posrednio wszystkie testy integracyjne uruchamiaja xretractor bez nadzorcy.
/// - [launcher.xretractor.10~1] Nie zakłada obecności kanału sterującego nadzorcy ani jego API (REST/gRPC); własny cykl życia
///   (start, praca, zatrzymanie) realizuje samodzielnie poprzez argumenty CLI i sygnały systemowe.
///   Nietestowalne: brak zaleznosci od API nadzorcy to wlasnosc architektury; cykl zycia przez CLI i sygnaly sprawdzaja `it_service_idle-run` i `it_signal_stop-run`.
/// - [launcher.xretractor.11~1] Cała koordynacja stanu odbywa się przez własne mechanizmy procesu: blokadę pojedynczej instancji
///   (FlockServiceGuard), kanał IPC do klientów (xqry) oraz sygnały - bez zależności od procesu nadzorcy.
///   Nietestowalne: wylacznosc mechanizmow koordynacji to wlasnosc architektury; same mechanizmy sprawdzaja `it_ipc_identity_lock`, `it_multiserver_named` i `it_signal_stop-run`.
/// - [launcher.xretractor.12~1] Ewentualny supervisor pełni wyłącznie rolę zewnętrznego zarządcy plików/uruchomień i może zostać
///   przebudowany lub usunięty bez wpływu na zdolność xretractor do samodzielnej pracy.
///   Nietestowalne: wymaganie wobec programu zewnetrznego (supervisor), nie wobec xretractor.
///
/// Praca jako usługa systemd:
/// - [launcher.xretractor.13~1] Działać w trybie pierwszoplanowym (foreground), bez samodzielnej demonizacji - zgodnie z `Type=simple`.
/// - [launcher.xretractor.14~1] Umożliwiać start bez pliku .rql (tryb idle), tak aby jednostka systemd mogła wstać przy starcie systemu
///   i pozostać aktywna, zanim zostaną zdefiniowane jakiekolwiek zapytania (bez pętli restartów/crash-loop).
/// - [launcher.xretractor.15~1] Reagować na SIGTERM bezpiecznym, kontrolowanym zatrzymaniem (graceful shutdown) w skończonym czasie,
///   współpracując z `KillSignal=SIGTERM` i `TimeoutStopSec` menedżera systemd.
/// - [launcher.xretractor.16~1] W trybie usługi nie oczekiwać na klawisz/terminal (opcja --noanykey), działając bez TTY.
/// - [launcher.xretractor.17~1] Zwracać kody wyjścia zgodne z konwencją POSIX, aby systemd mógł poprawnie ocenić stan i politykę Restart.
/// - [launcher.xretractor.18~1] Udostępniać kontrolę stanu działania (opcja --status) na potrzeby zewnętrznego monitoringu/healthcheck.
/// - [launcher.xretractor.19~1] Sprzątać pozostałości instancji zabitych (pliki blokad, obiekty IPC, segmenty magistrali) przy każdym
///   wyjściu i na żądanie (opcja --cleanup, np. z timera systemd), nie ruszając niczego, co należy do żywej instancji.
///
/// Logowanie w trybie usługi systemowej:
/// - [launcher.xretractor.20~1] W trybie usługi kierować logi na standardowe wyjście procesu (stdout/stderr), tak aby były przechwytywane
///   przez journald i dostępne przez `journalctl -u`; nie pisać logów do pliku w katalogu tymczasowym (/tmp).
/// - [launcher.xretractor.21~1] Nie duplikować znacznika czasu w komunikacie - czas nadaje journald; format usługowy ma być zwięzły
///   (poziom + treść), bez własnego timestampu.
/// - [launcher.xretractor.22~1] Nie emitować kodów ANSI/kolorów w trybie usługowym, gdy wyjście nie jest terminalem (brak TTY) - log do journala musi być
///   czystym tekstem.
/// - [launcher.xretractor.23~1] Nie wykonywać własnej rotacji ani retencji plików logów - pozostawić to menedżerowi journald.
///   Nietestowalne: brak wlasnej rotacji to ograniczenie odpowiedzialnosci; tryb uslugowy nie otwiera pliku logu, co sprawdza `SetupLoggerMainTest.service_mode_emits_sd_daemon_priority_prefix`.
/// - [launcher.xretractor.24~1] Zapewniać natychmiastowy zrzut (flush) po każdej linii, aby wpisy pojawiały się w dzienniku na bieżąco.
/// - [launcher.xretractor.25~1] Mapować poziom logowania na priorytety syslog (prefiks `<0>`..`<7>` wg sd-daemon),
///   aby journald poprawnie klasyfikował wagę komunikatów w trybie usługowym.
/// - [launcher.xretractor.26~1] Umożliwiać włączenie trybu usługowego logowania zarówno flagą CLI (--service), jak i zmienną
///   środowiskową XRETRACTOR_SERVICE - dla wygody konfiguracji jednostki systemd przez Environment=.
///
/// Interfejs komunikacji i funkcjonalność:
/// - [launcher.xretractor.27~1] Wymuszać pojedynczy proces dla danej tożsamości instancji poprzez blokadę plikową (FlockServiceGuard); kolejna próba startu
///   jest sygnalizowana błędem braku dostępnej blokady (no_lock_available). Plik blokady, którego nie
///   wolno albo nie da się użyć (dowiązanie, nie zwykły plik, inny właściciel, błąd systemu), kończy
///   start kodem io_error.
/// - [launcher.xretractor.28~1] W przypadku rozpoznania funkcjonowania innej instancji programu, należy rozpoznać czy ta instancja działa jako serwis,
///   czy jako osobny proces, jeśli działa jako serwis zaraportować informację o tym fakcie i
///   przekompilować zapytania (sprawdzić poprawność) i przekazać zapytanie do tej instancji poprzez restart serwisu z zapytaniem (zachowując konfigurację serwisu).
/// - [launcher.xretractor.29~1] Umożliwiać przeładowanie CAŁEGO planu działającej instancji jedną komendą klienta
///   (`xqry --reset plan.rql`), bez restartu procesu i bez uprawnień do systemctl. Zestaw ma być
///   sprawdzony (parsowanie, kompilacja, rozłączność nazw) PRZED dotknięciem planu działającego -
///   odmowa nie może kosztować usługi. Zestaw pusty jest żądaniem poprawnym: sprowadza instancję
///   do trybu bezczynnego.
/// - [launcher.xretractor.30~1] Nadawać instancji usługowej stałą nazwę ("service"), o ile operator nie wskazał innej, i
///   dopuszczać w jednej przestrzeni nazw magistrali dokładnie jedną instancję w trybie usługowym; serwerów zwykłych może
///   pracować wiele.
/// - [launcher.xretractor.31~1] Po błędzie krytycznym (rdb::Error na szczycie executorsm::run albo FatalError) i po odmowie planu przed startem (parsowanie, kompilacja,
///   zachowane pliki magazynu i .desc) sprowadzać jednostkę systemd do stanu bez planu: plik
///   zapytań usługi jest opróżniany, więc restart podnosi ją w trybie bezczynnym zamiast wracać
///   w kółko na plan, który ją zabił albo nie może wystartować.
/// - [launcher.xretractor.32~1] Udostępniać dane wynikowe strumieni klientom (xqry) przez współdzieloną pamięć / IPC (Boost.Interprocess)
///   obsługiwane w osobnym wątku komunikacyjnym, niezależnym od wątku przetwarzania danych.
/// - [launcher.xretractor.33~1] Umożliwiać sterowanie startem przetwarzania z poziomu klienta (opcja --xqrywait: wstrzymanie pętli do
///   nadejścia pierwszego zapytania kanałem IPC) oraz zewnętrzne zatrzymanie instancji.
/// - [launcher.xretractor.34~1] Wspierać tryb wsadowej kompilacji bez uruchamiania przetwarzania (--onlycompile) z generowaniem artefaktów
///   diagnostycznych (dot/csv/diagram) jako odrębną, nieusługową ścieżką użycia.
/// - [launcher.xretractor.35~1] Oferować ograniczenie liczby iteracji pętli (--llimitqry) na potrzeby testów i pracy deterministycznej.
/// - [launcher.xretractor.36~1] Planować sloty względem stałej kotwicy czasu monotonicznego (sen do bezwzględnego punktu czasu w każdym
///   trybie taktowanym) i opcjonalnie wspierać szeregowanie czasu rzeczywistego (--realtime: SCHED_FIFO, mlockall,
///   powinowactwo CPU) dla deterministycznych interwałów przetwarzania.
/// - [launcher.xretractor.37~1] Oferować tryb bez taktowania zegarem ściennym (--no-clock) dla przebiegów offline: pełna semantyka
///   interwałów planu, ale bez czekania na zegar. Wyklucza się z --realtime.
/// - [launcher.xretractor.38~2] Oferować tryb liczenia do końca wejścia (--until-eof): źródła deklarowane czytane bez zawijania,
///   poza deklaracjami LOOP, które zawijają się dalej i nigdy się nie wyczerpują (#659), a przebieg kończony w slocie, w którym pierwsze z nich wyczerpie dane. Zdejmuje dobieranie --llimitqry
///   do długości serii danych.
///
/// Konfiguracja:
/// - [launcher.xretractor.39~1] System w trybie usługowym wspiera pliki konfiguracjne podobnie jak inne usługi systemu linux (np. sshd).
/// - [launcher.xretractor.40~1] W plikach konfiguracyjnych można zdefiniować katalogi w których będą przechowywane artefakty (storage) a także inne ustawienia.
/// - [launcher.xretractor.41~1] Pliki konfiguracyjne są opcjonalne, a ich brak nie powinien uniemożliwiać startu programu; w przypadku braku konfiguracji
///   program powinien działać z domyślnymi ustawieniami, a brak konfiguracji traktować jako stan poprawny (nie błąd).
///   Zakres testow: `it_service_idle-run` (makro add_test daje kazdemu testowi integracyjnemu pusty XDG_CONFIG_HOME, wiec start bez konfiguracji jest warunkiem calego zestawu).
/// - [launcher.xretractor.42~1] Jeśli ustawiono storage.dir, katalog musi istnieć i mieć uprawnienia zapisu; w przeciwnym razie start programu
///   jest przerywany z błędem konfiguracji.
/// - [launcher.xretractor.43~1] Konfigurację wspiera bibliteka toml++.
///   Nietestowalne: wybor biblioteki implementacji; format pliku sprawdza `it_config_storage_validation-config-errors`.
/// - [launcher.xretractor.44~1] Przy --onlycompile z --horizon dopisywać po wyjściu planu wiersz z horyzontem osi czasu (sekundy, odliczanie, strumień wyznaczający horyzont i jego interwał), dla planu bez wspólnej podstawy interwałów w int64 kończyć się błędem z komunikatem, a połączenie z -d, -m albo -w odrzucać, bo dokleiłoby wiersz do wyjścia dla maszyn.

using namespace boost;

using boost::lexical_cast;

// W handlerze wolno tylko zapisac bezblokadowe atomiki (#284). SPDLOG formatuje z alokacja na
// kopcu i bierze muteks sinka: sygnal dostarczony watkowi, ktory sam byl w srodku logowania albo
// malloc, zakleszczal handler na tym muteksie, stop_now nigdy nie zapadalo i proces schodzil
// dopiero na SIGKILL. To samo rozumowanie co przy notify_all w executorsm.cpp (czekanie na bramce
// --xqrywait). Komunikat o sygnale wypisuje run() po wyjsciu z petli epok. Numer sygnalu idzie
// przez std::atomic, nie volatile sig_atomic_t: handler moze wykonac sie w dowolnym watku, a
// odczyt w watku glownym bylby wtedy wyscigiem danych.
static_assert(std::atomic<int>::is_always_lock_free, "handleSignal() wymaga bezblokadowego std::atomic<int>");

static void handleSignal(int signum) {
  receivedSignal = signum;
  iLoopLimitCnt  = executorsm::stop_now;
}

// Hak testu it_signal_stop. Sygnal zgloszony z wnetrza sink_it_, czyli w watku trzymajacym muteks
// sinka dziennika - deterministycznie to okno, w ktore zewnetrzny `kill` trafia tylko losowo.
// Handler, ktory loguje, zakleszcza sie tutaj przy kazdym uruchomieniu.
// NOLINTNEXTLINE(portability-template-virtual-member-function): czysto wirtualne haki base_sink sa nadpisane ponizej
class raiseUnderLogLock final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  explicit raiseUnderLogLock(int signum) : signum_(signum) {}

 protected:
  void sink_it_(const spdlog::details::log_msg & /*msg*/) override {
    if (const int signum = std::exchange(signum_, 0); signum != 0) std::raise(signum);
  }
  void flush_() override {}

 private:
  int signum_;
};

static std::string ownerLabel(std::string_view instance) {
  return instance.empty() ? "the unnamed instance" : "instance '" + std::string(instance) + "'";
}

static void validateConfiguredStorageDir(const AppConfig &cfg) {
  if (cfg.storageDir.empty()) return;

  const std::filesystem::path storageDir(cfg.storageDir);
  std::error_code ec;

  if (!std::filesystem::exists(storageDir, ec)) {
    throw std::invalid_argument("Configuration error: storage.dir does not exist: " + storageDir.string());
  }
  if (ec) {
    throw std::invalid_argument("Configuration error: cannot access storage.dir '" + storageDir.string() + "': " + ec.message());
  }
  if (!std::filesystem::is_directory(storageDir, ec)) {
    throw std::invalid_argument("Configuration error: storage.dir is not a directory: " + storageDir.string());
  }
  if (ec) {
    throw std::invalid_argument("Configuration error: cannot inspect storage.dir '" + storageDir.string() +
                                "': " + ec.message());
  }

  // Kilka instancji moze startowac rownoczesnie na wspolnym katalogu magazynu, wiec nazwa pliku
  // proby musi byc unikalna dla procesu: nieziarnowany std::rand() dawal kazdemu procesowi te sama
  // nazwe i instancje obcinaly oraz kasowaly sobie nawzajem plik proby (#430). PID rozroznia procesy
  // zywe rownoczesnie na jednej maszynie, czlon z random_device - takze katalog wspoldzielony
  // miedzy maszynami. O_EXCL nie obetnie cudzego pliku, a usuwamy tylko plik utworzony tutaj.
  const std::filesystem::path probeFile = storageDir / (".xretractor_write_probe_" + std::to_string(::getpid()) + "_" +
                                                        std::to_string(std::random_device{}()) + ".tmp");
  const int fd                          = ::open(probeFile.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) {
    throw std::invalid_argument("Configuration error: storage.dir is not writable: " + storageDir.string() + ": " +
                                std::strerror(errno));
  }
  [[maybe_unused]] const auto written = ::write(fd, "probe", 5);
  ::close(fd);
  // Hak testu it_config_storage_validation-distinct-probe: zostawia plik proby, by test mogl
  // policzyc nazwy wybrane przez kolejne procesy.
  if (std::getenv("RDB_FAULT_KEEP_WRITE_PROBE") != nullptr) return;
  std::filesystem::remove(probeFile, ec);
}

static void printOptimizerBuildInfo() {
#if RDB_OPT_DEDUP_SUBSTRATES
  std::println("RDB_OPT_DEDUP_SUBSTRATES=ON");
#else
  std::println("RDB_OPT_DEDUP_SUBSTRATES=OFF");
#endif
#if RDB_OPT_SHARE_EQUIVALENT_SELECTS
  std::println("RDB_OPT_SHARE_EQUIVALENT_SELECTS=ON");
#else
  std::println("RDB_OPT_SHARE_EQUIVALENT_SELECTS=OFF");
#endif
#if RDB_OPT_COMMUTATIVE_ADD
  std::println("RDB_OPT_COMMUTATIVE_ADD=ON");
#else
  std::println("RDB_OPT_COMMUTATIVE_ADD=OFF");
#endif
#if RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES
  std::println("RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES=ON");
#else
  std::println("RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES=OFF");
#endif
  std::println("RDB_BENCH_PROBE={}", rdb::probe::enabled ? "ON" : "OFF");
#if RDB_OPT_SIMPLIFY_EXPRESSIONS
  std::println("RDB_OPT_SIMPLIFY_EXPRESSIONS=ON");
#else
  std::println("RDB_OPT_SIMPLIFY_EXPRESSIONS=OFF");
#endif
}

int main(int argc, char *argv[]) try {
  // Pierwsza instrukcja: zlamany niezmiennik rdzenia (RDB_ASSERT -> rdb::fatal) ma od poczatku
  // konczyc serwer droga FatalError - zatrzask, "FATAL: ...", std::exit(EXIT_FAILURE) z
  // handlerami atexit - a nie domyslnym std::abort biblioteki.
  rdb::setFatalHandler(&daemonFatalExit);
  qTree coreInstance;
  compiler cm(coreInstance);

  fixArgcv(argc, argv);

  namespace po = boost::program_options;

  // Wczesny skan argumentów: tryb logowania usługowego musi być znany przed konfiguracją logera.
  // Tryb usługi można włączyć flagą (-j/--service) albo zmienną środowiskową XRETRACTOR_SERVICE
  // (dowolna wartość poza pustą i "0") - wygodne dla jednostki systemd przez Environment=.
  bool serviceLog{false};
  for (int i = 0; i < argc; ++i) {
    if (strcmp(argv[i], "-j") == 0 || strcmp(argv[i], "--service") == 0) serviceLog = true;
  }
  if (const char *env = std::getenv("XRETRACTOR_SERVICE"); env != nullptr && env[0] != '\0' && strcmp(env, "0") != 0)
    serviceLog = true;

  // Tozsamosc systemd musi byc znana TU, przed rozstrzygnieciem nazwy instancji: jednostka
  // systemd jest usluga tak samo jak proces z --service, a nazwa uslugi wspoldecyduje
  // o nazwie pliku blokady i o nazwach obiektow IPC.
  const SystemdIdentity systemd = detectSystemdIdentity();
  const bool serviceMode        = serviceLog || systemd.unit.has_value();

  const auto tempLocation = setupLoggerMain(std::string(argv[0]), false /* dual */, serviceLog);

  // Model danych trzyma ok. 2 deskryptory na strumien, a domyslny miekki limit macOS (256) nie
  // miescil planu o kMaxPlanStreams strumieni. Za niski limit twardy nie konczy startu: plan, ktory
  // sie nie zmiesci, odmawia przy budowie modelu z komunikatem o RLIMIT_NOFILE (dataModel::create).
  if (const auto files = proclimits::raiseOpenFilesLimit(); files.err != 0)
    SPDLOG_WARN("cannot raise RLIMIT_NOFILE: {}", std::strerror(files.err));
  else if (files.after < proclimits::kOpenFilesTarget)
    SPDLOG_WARN("RLIMIT_NOFILE is {} (hard limit {}), below {}", files.after, files.hard, proclimits::kOpenFilesTarget);
  else if (files.after != files.before)
    SPDLOG_INFO("RLIMIT_NOFILE raised from {} to {}", files.before, files.after);

  // Kompilacja z włączoną sondą pomiarową. Ostrzeżenie trafia do logu, a w trybie
  // usługowym (-j) do journald - operator usługi widzi, że to build benchmarkowy, nie produkcyjny.
  if constexpr (rdb::probe::enabled)
    SPDLOG_WARN("[warning: probe benchmark build] measurement probe compiled in (RDB_BENCH_PROBE) - NOT for production.");

  // Nazwa instancji i sciezka konfiguracji musza byc znane przed zbudowaniem straznika blokady.
  // Ten sam parser Boosta obsluguje wszystkie formy, ktore zaakceptuje pozniejsze parsowanie
  // pelnego CLI: `--name alfa`, `--name=alfa` i sklejone `-nalfa`. allow_unregistered zostawia
  // pozostale opcje i argument pozycyjny dla pelnego parsera nizej.
  po::options_description earlyDesc;
  earlyDesc.add_options()("name,n", po::value<std::string>())("autoname,a", "")("config,g", po::value<std::string>());
  po::variables_map earlyVm;
  try {
    po::store(po::command_line_parser(argc, argv).options(earlyDesc).allow_unregistered().run(), earlyVm);
    po::notify(earlyVm);
  } catch (const po::error &e) {
    std::println(std::cerr, "{}: {}", argv[0], e.what());
    return system::errc::invalid_argument;
  }

  const std::optional<std::string> earlyConfigPath =
      earlyVm.contains("config") ? std::optional<std::string>(earlyVm["config"].as<std::string>()) : std::nullopt;
  std::string earlyServerName = earlyVm.contains("name") ? earlyVm["name"].as<std::string>() : std::string{};
  // --autoname to osobna flaga, a nie --name o opcjonalnej wartosci: przy opcjonalnej wartosci
  // `xretractor --name plik.rql` bylo nierozroznialne od nazwy instancji podanej wprost, bo
  // plik zapytan jest argumentem pozycyjnym. Osobna flaga nie ma tej dwuznacznosci.
  const bool wantsAutoName = earlyVm.contains("autoname");
  if (wantsAutoName && !earlyServerName.empty()) {
    std::println(std::cerr, "{}: --autoname and --name are mutually exclusive", argv[0]);
    return system::errc::invalid_argument;
  }

  // Konfiguracja musi byc znana przed rozstrzygnieciem nazwy, bo klucz [server] autoname
  // wspoldecyduje o losowaniu. Sama sciezka konfiguracji zalezy tylko od --config, wiec
  // przesuniecie tego ladowania przed blok nazwy nie tworzy cyklu.
  const AppConfig earlyAppCfg = [&]() -> AppConfig {
    try {
      return loadAppConfig(earlyConfigPath);
    } catch (...) {
      return {};  // błąd zostanie powtórzony i zgłoszony niżej z właściwym komunikatem
    }
  }();

  // Przestrzen nazw uruchomienia (RDB_NAMESPACE) rozstrzyga tozsamosc wtedy, gdy nie zrobil
  // tego operator: jawne --name i --autoname sa wskazaniem palcem i wygrywaja. Razem
  // z bus::segmentName daje to komplet rozlacznych zasobow -- plik blokady, obiekty IPC
  // i magistrala -- czyli wszystko, co dwa rownolegle uruchomienia dzielilyby na maszynie.
  if (!wantsAutoName && earlyServerName.empty()) {
    if (const std::string runNamespace = servername::environmentNamespace(); !runNamespace.empty()) {
      // Niepoprawna wartosc zatrzymuje program. Zignorowanie jej byloby najgorszym z wyjsc:
      // proces wstalby na zasobach WSPOLNYCH, czyli dokladnie tam, przed czym przestrzen nazw
      // mial go uchronic, a objawiloby sie to kolizja w innym, niewinnym uruchomieniu.
      if (!servername::isValid(runNamespace)) {
        std::println(std::cerr, "{}: invalid {} value '{}': expected [a-z][a-z0-9_-]{{0,{}}}", argv[0],
                     servername::kNamespaceEnv, runNamespace, servername::kMaxLength - 1);
        return system::errc::invalid_argument;
      }
      earlyServerName = runNamespace;
    }
  }

  // Usluga ma jedna, stala nazwe. Bez niej instancja usluzgowa byla albo bezimienna (i wtedy
  // nierozroznialna w `xqry --server` od kazdego innego bezimiennego serwera), albo nazwana
  // recznie w jednostce systemd - czyli inaczej na kazdej maszynie. `xqry --server service`
  // ma dzialac wszedzie tak samo. Wskazanie operatora (--name, --autoname) i przestrzen nazw
  // uruchomienia sa nadrzedne: obie sa jawnym wyborem, a ta nazwa jest tylko domyslna.
  if (!wantsAutoName && earlyServerName.empty() && serviceMode) earlyServerName = servername::kServiceInstanceName;

  // Klucz konfiguracyjny dziala tylko wtedy, gdy operator nie rozstrzygnal nazwy sam:
  // jawne --name wygrywa po cichu, tak samo jak dyrektywa :STORAGE z RQL wygrywa nad
  // storage.dir. --autoname i autoname=true nie sa konfliktem, tylko dwiema drogami do
  // tego samego skutku.
  const bool generatedName = wantsAutoName || (earlyServerName.empty() && earlyAppCfg.serverAutoName);
  if (generatedName) {
    earlyServerName = servername::generate();
    // Nazwa musi trafic na standardowe wyjscie, nie tylko do logu: bez niej operator nie ma
    // jak wskazac tej instancji w `xqry --server`. Opróznienie bufora jest tu konieczne, a nie
    // ostrozne: stdout przekierowany do pliku jest buforowany blokowo, wiec bez flush nazwa
    // pojawia sie dopiero przy koncu procesu - czyli wtedy, gdy nie jest juz do niczego potrzebna.
    std::println("Instance name: {}", earlyServerName);
    std::fflush(stdout);
  }
  if (!earlyServerName.empty() && !servername::isValid(earlyServerName)) {
    std::println(std::cerr, "{}: invalid instance name '{}': expected [a-z][a-z0-9_-]{{0,{}}}", argv[0], earlyServerName,
                 servername::kMaxLength - 1);
    return system::errc::invalid_argument;
  }

  po::variables_map vm;
  po::options_description desc("Available options");

  bool onlyCompile{false};
  for (int i = 0; i < argc; ++i) {
    if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--onlycompile") == 0) onlyCompile = true;
  }

  // Bez --name zostaje tozsamosc historyczna (jeden serwer na maszyne, ta sama nazwa blokady
  // i te same obiekty IPC co dotad). Nazwa wlacza rezim wieloserwerowy i jest opcjonalna
  // wlasnie po to, zeby dotychczasowe uzycie nie zmienilo sie ani o jeden plik.
  const std::string serviceName = ipc::serviceName(earlyServerName);
  FlockServiceGuard guard(serviceName);
  guard.setLockDir(earlyAppCfg.lockDir);

  int loopLimitVar{executorsm::inifitie_loop};
  AppConfig appCfg = earlyAppCfg;

  // Odmowa planu przed startem. W jednostce systemd plan, ktory nie moze wystartowac, znika z pliku
  // zapytan - ta sama regula co po FatalError (executorsm::cleanup), bo inaczej Restart=on-failure
  // wraca co RestartSec na ten sam plan (#265). `-c` jest sprawdzeniem, a nie usluga.
  const auto refusePlan = [&] {
    if (!onlyCompile) servicecontrol::dropRefusedPlan(systemd.unit.value_or(std::string{}), guard.getServiceQueryFile());
    return system::errc::protocol_error;
  };

  try {
    std::string sInputFile;
    std::string sDiagram;
    std::string sConfig;
    std::string sServerName;
    if (onlyCompile) {
      desc.add_options()                                                             //
          ("help,h", "show help options")                                            //
          ("build-info,b", "show optimizer build configuration")                     //
          ("onlycompile,c", "compile only mode")                                     // linking inheritance from launcher
          ("queryfile,q", po::value<std::string>(&sInputFile), "query set file")     //
          ("quiet,r", "no output on screen, skip presenter")                         //
          ("verbose,v", "verbose mode (show stream params)")                         //
          ("dot,d", "create dot output")                                             //
          ("csv,m", "create csv output")                                             //
          ("fields,f", "show fields in dot file")                                    //
          ("tags,t", "show tags in dot file")                                        //
          ("streamprogs,s", "show stream programs in dot file")                      //
          ("rules,u", "show rules in dot file")                                      //
          ("hideruleprog,i", "hide rule program in rules (-u) output")               //
          ("transparent,p", "make dot background transparent")                       //
          ("diagram,w", po::value<std::string>(&sDiagram), "create diagram output")  //
          ("shmbudget,z", "show shared memory budget of the compiled plan")          //
          ("horizon,H", "show the time horizon of the compiled plan")                //
          ("config,g", po::value<std::string>(&sConfig), "config file (TOML); overrides search")  //
          ;
    } else {
      desc.add_options()                                                          //
          ("help,h", "Show program options")                                      //
          ("build-info,b", "show optimizer build configuration")                  //
          ("onlycompile,c", "compile only mode")                                  // linking inheritance from launcher
          ("queryfile,q", po::value<std::string>(&sInputFile), "query set file")  //
          ("quiet,r", "no output on screen, skip presenter")                      //
          ("status,s", "check service status")                                    //
          ("cleanup,o", "remove leftovers of dead instances and exit")            //
          ("verbose,v", "verbose mode (show stream params)")                      //
          ("xqrywait,x", "wait with processing for first query")                  //
          ("name,n", po::value<std::string>(&sServerName),                        //
           "instance name; own IPC area and lock")                                //
          ("autoname,a", "generate a docker-style instance name")                 //
          ("noanykey,k", "do not wait for any key to terminate")                  //
          ("service,j", "service mode: log to stderr (journald)")                 //
          ("realtime,t", "enable real-time scheduling")                           //
          ("no-clock,f", "offline mode: compute slots without waiting")           //
          ("until-eof,u", "forces one-shot all sources")                          //
          ("config,g", po::value<std::string>(&sConfig), "config file (TOML); overrides search")    //
          ("llimitqry,m", po::value<int>(&loopLimitVar)->default_value(executorsm::inifitie_loop),  //
           "loop iteration limit, 0 - no limit")                                                    //
          ;
    }
    po::positional_options_description p;  // Assume that infile is the first option
    p.add("queryfile", -1);
    po::store(po::command_line_parser(argc, argv).options(desc).positional(p).run(), vm);

    po::notify(vm);

    // Wczesny i pelny parser maja dawac jedna tozsamosc. Niezgodnosc oznaczalaby, ze blokada
    // i IPC dostaly inna nazwe niz pozostala czesc programu. Przy --autoname nikt nie podal
    // --name, wiec vm nie ma tego klucza i porownanie sie nie wykonuje: nazwa zostala
    // wygenerowana wyzej i zadne pozniejsze parsowanie jej nie zna.
    if (vm.contains("name") && vm["name"].as<std::string>() != earlyServerName) {
      throw std::logic_error("early and full --name parsing produced different instance names");
    }

    // Introspekcja binarki (jak --version): tylko odczyt flag kompilacji, obsługiwana przed
    // wczytaniem i walidacją konfiguracji - na hoście z niepoprawnym storage.dir zapytanie
    // "czym jest ta binarka" musi nadal dać czysty wynik na stdout.
    if (vm.contains("build-info")) {
      printOptimizerBuildInfo();
      return system::errc::success;
    }

    std::optional<std::string> configError;
    try {
      appCfg = loadAppConfig(vm.contains("config") ? std::optional<std::string>(sConfig) : std::nullopt);
    } catch (const std::exception &e) {
      configError = e.what();
    }

    // Pomoc dziala takze przy uszkodzonej konfiguracji (#426): blad jest wtedy tylko informacja
    // w linii Config, a nie powodem odmowy.
    if (vm.contains("help")) {
      if constexpr (rdb::probe::enabled) std::println("[warning: probe benchmark build]\n");
      std::println("{} - compiler & data processing tool.\n", argv[0]);
      std::print("Usage: {}", argv[0]);
      if (onlyCompile) std::print(" -c");
      std::println(" queryfile [option]\n");
      std::cout << desc;
      std::println("{}", config_line);
      std::println("Log: {}", tempLocation);
      if (configError)
        std::println("Config: error: {}", *configError);
      else
        std::println("Config: {}",
                     appCfg.loadedFrom.empty() ? "Defaults" : fmt::format("{}", fmt::join(appCfg.loadedFrom, ", ")));
      if (vm.contains("realtime")) rtCheckAndPrint();
      std::println("{}", warranty);
      return system::errc::success;
    }

    if (configError) {
      SPDLOG_ERROR("{}", *configError);
      if (!serviceLog) std::println(std::cerr, "ERROR: {}", *configError);
      return system::errc::interrupted;
    }
    if (appCfg.loadedFrom.empty())
      SPDLOG_INFO("No configuration file found; using built-in defaults.");
    else
      SPDLOG_INFO("Configuration loaded from: {}", fmt::join(appCfg.loadedFrom, ", "));
    validateConfiguredStorageDir(appCfg);
    // Termin DEVICE z konfiguracji (#347): wartosc niepoprawna zatrzymuje start, zamiast cicho
    // zmienic semantyke czekania. Tutaj, a nie w loadAppConfig - ten klucz nie dotyczy xqry ani xtrdb.
    if (!appCfg.sourcesTimeoutError.empty()) throw std::invalid_argument("Configuration error: " + appCfg.sourcesTimeoutError);
    // Ten sam budzet dla planu startowego i dla `-c`, ktore jest bramka: plan przyjety tutaj musi
    // przejsc takze kompilacje w kanale ad-hoc i `--reset` (executorsm::cfgHistoryMemoryMib).
    cm.setHistoryMemoryBudget(appCfg.historyMemoryMib);
    cm.setDefaultRetention(appCfg.defaultRetention);

    iLoopLimitCnt = loopLimitVar;  // std::atomic assignment

    if (vm.contains("status")) {
      std::println("Checking service status.");
      bool isRunning = guard.isAnotherInstanceRunning();
      std::println("{}: {}", serviceName, isRunning ? "Running" : "Stopped");
      return isRunning ? system::errc::no_lock_available : system::errc::success;
    }

    // Sprzatanie na zadanie - dla crona albo timera systemd przy usludze, ktora dziala
    // miesiacami. Kazda instancja sprzata tak samo przy wyjsciu (cleanup w executorsm.cpp).
    if (vm.contains("cleanup")) {
      const SweepReport swept = sweepAbandonedResources(guard.lockDirectory());
      std::println("Removed leftovers of dead instances: {} instance lock(s), {} IPC identity set(s), {} bus segment(s).",
                   swept.serviceLocks, swept.ipcIdentities, swept.busSegments);
      return system::errc::success;
    }

    // --realtime zaostrza szeregowanie pobudek (SCHED_FIFO), --no-clock usuwa pobudki. Żądania są
    // sprzeczne i nie ma sensownego rozstrzygnięcia w żadną stronę, więc zamiast cichego pierwszeństwa
    // jednej z opcji zgłaszamy błąd argumentów.
    if (vm.contains("realtime") && vm.contains("no-clock")) {
      std::println("{}: fatal error: --realtime and --no-clock are mutually exclusive", argv[0]);
      return EPERM;
    }

    // Brak pliku z zapytaniami: w trybie --onlycompile to błąd (nie ma czego kompilować),
    // w trybie usługowym oznacza start bezczynny (idle) - pomijamy parsowanie i kompilację.
    if (!vm.contains("queryfile")) {
      if (onlyCompile) {
        std::println("{}: fatal error: no input file", argv[0]);
        return EPERM;  // ERROR defined in errno-base.h
      }
      SPDLOG_INFO("No query file provided; starting in idle (service) mode.");
    } else {
      if (!std::filesystem::exists(sInputFile)) {
        std::println("{}: fatal error: file {} does not exist.", argv[0], sInputFile);
        return EPERM;  // ERROR defined in errno-base.h
      }

      // Zapamiętaj plik zapytań w blokadzie: jeśli ta instancja zostanie serwisem, inna instancja
      // odczyta QUERYFILE i będzie wiedziała, który plik nadpisać przed restartem serwisu (E3).
      guard.setServiceQueryFile(std::filesystem::absolute(sInputFile).string());

      std::ifstream file(sInputFile);
      if (!file.is_open()) {
        std::cerr << "Error: Unable to open file!" << '\n';
        return system::errc::protocol_error;
      }

      std::ostringstream planText;
      planText << file.rdbuf();
      file.close();

      const PlanSource loaded = parsePlanText(coreInstance, planText.str(), std::filesystem::absolute(sInputFile).string());
      if (loaded.status != "OK") {
        std::cerr << "Input file:" << sInputFile << '\n'  //
                  << "Parse result:" << loaded.status << '\n';
        return refusePlan();
      }
      processedLines = loaded.lines;
      // Tekst planu startowego - z niego restart na horyzoncie osi (#640) buduje nastepna epoke.
      esm::epochPlanText = planText.str();
      // Nieuzyta stala LET (#440) zawsze, takze z --quiet: plany sprzed LET tego wyjscia nie dostana.
      for (const std::string &warning : loaded.warnings) {
        std::println(std::cerr, "{}: warning: {}", argv[0], warning);
        SPDLOG_WARN("{}", warning);
      }
    }

    // Plan pusty - z braku argumentu albo z pliku bez ani jednej instrukcji. Dla usługi to
    // stan poprawny (tryb bezczynny): jednostka systemd wskazuje ExecStart-em stały plik
    // zapytań, a ten przy pierwszym starcie systemu jest pusty. Do 2026-09-05 pusty plik
    // kończył proces błędem, więc udokumentowana w jednostce ścieżka "pusty plik = idle"
    // nie działała, a Restart=on-failure zapętlał start. Dla --onlycompile to nadal błąd:
    // nie ma czego skompilować.
    if (coreInstance.empty()) {
      if (onlyCompile) {
        std::println("{}: fatal error: no queries to process", argv[0]);
        return EPERM;  // ERROR defined in errno-base.h
      }
      if (vm.contains("queryfile")) SPDLOG_INFO("Query file holds no statements; starting in idle (service) mode.");
    } else {
      std::string response;

      response = cm.compile();

      // Blad wewnetrzny kompilatora (przedrostek kInternalCompilerError) nie jest wina planu, wiec
      // plan nie jest odrzucany - refusePlan() skasowalby go jednostce systemd. Do 2026-10
      // przychodzil rzutem LogicError do catch(std::exception) nizej i konczyl proces kodem EINTR.
      if (isInternalCompilerError(response)) {
        std::cerr << "Input file:" << sInputFile << '\n' << "\nFATAL: " << response << '\n';
        return EXIT_FAILURE;
      }

      if (response != "OK") {
        std::cerr << "Input file:" << sInputFile << '\n'  //
                  << "Check result:" << response << '\n';
        return refusePlan();
      }

      // Wzrost na dysku jest dozwolony, ale jawny (D8): wykaz przy starcie i w `-c`, takze z --quiet.
      // Na stderr, bo log silnika lezy w $TMPDIR, a stdout `-c` bywa plikiem dot. Niczego nie kasuje -
      // granice stawia RETENTION, magazyn MEMORY albo `[storage] default_retention`.
      // Przestarzale `DECLARE ... FILE` (#346): tylko z --verbose, takze przy --quiet. Domyslnie cisza,
      // zeby stare plany, testy i narzedzia pomiarowe nie zmienialy wyjscia - ani na stdout, ani na stderr.
      if (vm.contains("verbose"))
        for (const std::string &warning : deprecatedFileWarnings(coreInstance))
          std::println(std::cerr, "{}: warning: {}", argv[0], warning);
      // TIMEOUT dluzszy od interwalu (#347) zawsze: dotyczy tylko planow z DEVICE i z TIMEOUT
      // albo `[sources] timeout_s`, wiec zadne wyjscie sprzed tej zmiany go nie dostanie.
      for (const std::string &warning : deviceTimeoutWarnings(coreInstance, appCfg.sourcesTimeoutSeconds)) {
        std::println(std::cerr, "{}: warning: {}", argv[0], warning);
        SPDLOG_WARN("{}", warning);
      }

      // Nazwa pola z `SELECT *`, ktora w 0.1.18 wskazywala inne pole (#738), zawsze: bez ostrzezenia
      // plan po aktualizacji liczylby po cichu na innej kolumnie.
      for (const std::string &warning : cm.fieldNameWarnings()) {
        std::println(std::cerr, "{}: warning: {}", argv[0], warning);
        SPDLOG_WARN("{}", warning);
      }

      if (const auto unbounded = cm.unboundedDiskStreams(); !unbounded.empty()) {
        for (const auto &[stream, reason] : unbounded) {
          if (vm.contains("verbose"))
            std::println(std::cerr, "{}: warning: stream {} grows without bound on disk ({})", argv[0], stream, reason);
          SPDLOG_WARN("Stream {} grows without bound on disk ({})", stream, reason);
        }
        if (vm.contains("verbose"))
          std::println(std::cerr,
                       "{}: note: bound them with RETENTION <capacity> <segments>, STORAGE MEMORY, SUBSTRAT 'memory' "
                       "or [storage] default_retention in the config",
                       argv[0]);
      }

      if (onlyCompile) {
        // Horyzont osi czasu (#640): ten sam rachunek co przy starcie osi, wiec `-c` mowi z gory, jak
        // dlugo plan moze liczyc. Wiersz idzie PO wyjsciu planu; z -d, -m i -w stdout jest plikiem dla
        // maszyn (dot, csv, diagram), wiec takie polaczenie jest odmowa, a nie zepsuta skladnia.
        std::string horizonLine;
        if (vm.contains("horizon")) {
          if (vm.contains("dot") || vm.contains("csv") || vm.contains("diagram")) {
            std::println(std::cerr, "{}: fatal error: --horizon cannot be combined with -d, -m or -w", argv[0]);
            return EPERM;
          }
          auto intervals = coreInstance.getAvailableTimeIntervals();
          if (!intervals) {
            std::println(std::cerr, "{}: error: {}", argv[0], intervals.error().message());
            return EXIT_FAILURE;
          }
          const auto horizon = CRationalStreamMath::TimeLine::horizonOf(*intervals);
          if (!horizon) {
            std::println(std::cerr, "{}: error: {}", argv[0], horizon.error().message());
            return EXIT_FAILURE;
          }
          const auto seconds = boost::rational_cast<double>(horizon->at);
          horizonLine = std::format("time horizon: {:.6f} s ({}) - stream {}, interval {} s", seconds, humanDuration(seconds),
                                    coreInstance.streamOfInterval(horizon->fastest), horizon->fastest);
        }
        // Budzet pamieci dzielonej jest osobnym pytaniem o plan, tak samo jak -d czy -w, wiec
        // konczy prace zamiast dokladac sie do wyjscia prezentera: przy -d na stdout stoi plik
        // dot, ktoremu doklejona tabela zepsulaby skladnie.
        if (vm.contains("shmbudget")) {
          std::cout << shmbudget::report(coreInstance, appCfg.ipcQueueBufferSeconds, appCfg.ipcMinQueueElements);
          if (!horizonLine.empty()) std::println("{}", horizonLine);
          return system::errc::success;
        }
        // Rezerwacja stala nie zalezy od planu ani od liczby klientow: bez niej instancja nie
        // wystartuje w ogole. Sprawdzenie idzie na kazdym -c, bo kompilacja jest ostatnim
        // momentem, w ktorym cena jest znana PRZED proba startu. Nieudany pomiar (known ==
        // false) przepuszcza -- patrz shmbudget::Space.
        if (const shmbudget::Space fs = shmbudget::space(); fs.known && fs.available < shmbudget::fixedReservationBytes()) {
          std::println(std::cerr, "{}: shared memory too small: fixed reservation needs {}, only {} free (see -c --shmbudget)",
                       argv[0], shmbudget::humanBytes(shmbudget::fixedReservationBytes()), shmbudget::humanBytes(fs.available));
          return system::errc::no_buffer_space;
        }
        if (!vm.contains("quiet")) {
          presenter dm(coreInstance);
          const int presented = dm.run(vm);
          if (presented == system::errc::success && !horizonLine.empty()) std::println("{}", horizonLine);
          return presented;
        }
        if (!horizonLine.empty()) std::println("{}", horizonLine);
        return system::errc::success;
      }

      // Usluga docelowa musi byc znana PRZED odsiewem konfliktow: restart zastapi jej dotychczasowy
      // plan, wiec nazwy strumieni i licznik, ktore ona trzyma dzisiaj, konfliktem nie sa. Konfliktem
      // sa POZOSTALE zywe instancje. Do 2026-09-06 kolejnosc byla odwrotna, a odsiew pomijal nazwe
      // NOWEGO uruchomienia zamiast nazwy uslugi: zwykle `xretractor plan.rql` przeciw usludze
      // serwujacej ten sam plan konczylo sie device_or_resource_busy zamiast dostarczeniem planu.
      // Z `--name service` defekt sie maskowal, bo tam obie nazwy sa te same.
      //
      // E3: jeśli działa już instancja będąca serwisem systemd, nie startujemy drugiej -
      // dostarczamy zwalidowany (skompilowany powyżej) zestaw zapytań, nadpisując plik zapytań
      // serwisu i zlecając restart. Serwis załaduje nowy zestaw, zachowując konfigurację jednostki.
      // Podwójna kompilacja (tu lokalnie + w serwisie po restarcie) jest zamierzona.
      //
      // Serwisu szuka MAGISTRALA, a nie własna blokada. Odkąd usługa ma stałą nazwę
      // ("service"), nowe uruchomienie prawie nigdy nie dzieli z nią nazwy pliku blokady,
      // więc pytanie „czy usługa już działa" trzeba zadać tam, gdzie widać wszystkie żywe
      // instancje. Szczegóły jednostki (UNIT, SCOPE, QUERYFILE) czytamy potem z pliku blokady
      // znalezionej instancji - slot magistrali nie niesie zakresu system/user, a bez niego
      // nie da się złożyć poprawnego `systemctl [--user] restart`.
      {
        const bus::Bus xrdbbus(bus::segmentName(), false);
        const std::vector<bus::InstanceInfo> instances = xrdbbus.instances();

        const auto isServicePeer = [](const FlockServiceGuard::PeerInfo &info) {
          return info.kind == FlockServiceGuard::PeerInfo::Kind::Service && !info.unit.empty();
        };

        // Usluga docelowa, czyli instancja, ktora to uruchomienie ZASTAPI. Stoi albo na naszej
        // wlasnej blokadzie (gdy dzieli z nami nazwe), albo gdziekolwiek na magistrali.
        std::string serviceName;
        FlockServiceGuard::PeerInfo peer;
        if (guard.isAnotherInstanceRunning()) peer = guard.readPeerInfo();

        if (isServicePeer(peer)) {
          serviceName = earlyServerName;  // usluga trzyma blokade o NASZEJ nazwie
        } else {
          for (const auto &live : instances) {
            if ((live.modes & bus::mode::kService) == 0U) continue;
            FlockServiceGuard peerGuard(ipc::serviceName(live.name));
            peerGuard.setLockDir(earlyAppCfg.lockDir);
            const FlockServiceGuard::PeerInfo found = peerGuard.readPeerInfo();
            if (isServicePeer(found)) {
              peer        = found;
              serviceName = live.name;
              break;
            }
          }
        }

        // Jawnie wskazana tozsamosc wygrywa nad dostarczeniem planu do uslugi -- tak samo jak
        // wygrywa nad autoname z konfiguracji i jak :STORAGE z RQL wygrywa nad storage.dir.
        // Bez tej reguly `xretractor plan.rql --name foo` przy zywej usludze konczylo sie kodem
        // 0, nadpisanym planem uslugi i jej restartem, a instancja `foo` nie powstawala w ogole:
        // zadanie "uruchom osobna instancje" wykonywalo "podmien plan cudzej uslugi". Nazwa
        // ROWNA nazwie uslugi jest wskazaniem JEJ, wiec nadal dostarcza -- stad porownanie zamiast
        // samego "czy podano --name". Przestrzeni nazw uruchomienia ta reguła nie potrzebuje:
        // RDB_NAMESPACE zmienia nazwe segmentu magistrali, wiec usluga spoza przestrzeni jest
        // niewidoczna, a usluga z tej samej przestrzeni ma te sama nazwe co my.
        //
        // Osobna instancja obok uslugi jest wykonalna, bo blokada, obiekty IPC i slot magistrali
        // sa rozlaczne per nazwa. Reguly "usluga jest dokladnie jedna" ta droga nie obchodzi:
        // trzyma ja atomowe roszczenie slotu (ClaimStatus::ServiceConflict), nie ten warunek.
        const bool explicitIdentity = earlyVm.contains("name") || generatedName;
        const bool deliverToService = isServicePeer(peer) && (!explicitIdentity || serviceName == earlyServerName);
        if (isServicePeer(peer) && !deliverToService)
          SPDLOG_INFO(
              "Service unit '{}' is running, but instance name '{}' was requested explicitly; starting a separate instance.",
              peer.unit, earlyServerName);

        // Z odsiewu wypada dokladnie ta instancja, ktora to uruchomienie zastapi. Gdy planu do
        // uslugi nie dostarczamy, zostaje ona ZYWA obok nowej instancji, wiec jej strumienie sa
        // konfliktem jak kazde inne -- wylaczone jest wtedy samo to uruchomienie.
        const std::string exemptName = deliverToService ? serviceName : earlyServerName;

        // Odsiew przed dostarczeniem planu do dzialajacego serwisu obejmuje wszystkie fizyczne
        // zasoby publikowane w slocie: nazwy strumieni, licznik rotacji i pliki magazynu. Zwykly
        // start nie polega juz na tej migawce: ponizej atomowo rości slot PRZED skasowaniem
        // pierwszego artefaktu.
        //
        // Katalog magazynu z konfiguracji podajemy tutaj JAWNIE, bo dyrektywa `:STORAGE` z domyslu
        // trafia do planu dopiero nizej - a odsiew ma porownywac te sciezki, ktore plan naprawde zapisze.
        const std::vector<std::string> plannedStreams = planStreamNames(coreInstance);
        const std::string counterPath                 = planCounterPath(coreInstance);
        const std::vector<std::string> plannedStores  = planStorePaths(coreInstance, appCfg.storageDir);
        if (const auto owner = bus::findForeignOwner(instances, exemptName, plannedStreams)) {
          const std::string ownerName = ownerLabel(owner->instance);
          std::cerr << "xretractor: stream '" << owner->stream << "' is already served by " << ownerName << " (pid "
                    << owner->pid << "); nothing was changed\n";
          SPDLOG_ERROR("Refused before any change: stream '{}' is already served by {} (pid {}).", owner->stream, ownerName,
                       owner->pid);
          return system::errc::device_or_resource_busy;
        }
        if (const auto owner = bus::findForeignCounterOwner(instances, exemptName, counterPath)) {
          const std::string ownerName = ownerLabel(owner->instance);
          std::cerr << "xretractor: rotation counter file '" << owner->path << "' is already used by " << ownerName << " (pid "
                    << owner->pid << "); nothing was changed\n";
          SPDLOG_ERROR("Refused before any change: rotation counter file '{}' is already used by {} (pid {}).", owner->path,
                       ownerName, owner->pid);
          return system::errc::device_or_resource_busy;
        }
        if (const auto owner = bus::findForeignStoreOwner(instances, exemptName, plannedStores)) {
          const std::string ownerName = ownerLabel(owner->instance);
          std::cerr << "xretractor: storage file '" << owner->path << "' is already written by " << ownerName << " (pid "
                    << owner->pid << "); nothing was changed\n";
          SPDLOG_ERROR("Refused before any change: storage file '{}' is already written by {} (pid {}).", owner->path, ownerName,
                       owner->pid);
          return system::errc::device_or_resource_busy;
        }

        if (deliverToService) {
          // Te same sprawdzenia plikow magazynu co przy starcie ponizej - PRZED nadpisaniem pliku
          // uslugi. Bez nich plan odrzucany przy starcie wychodzil stad z kodem 0, a usluga tracila
          // dzialajacy plan na rzecz takiego, ktory nie wstaje (#265).
          if (const rdb::Refusal refusal = checkPlanStorage(coreInstance, appCfg.storageDir); !refusal.message.empty()) {
            std::cerr << "xretractor: " << refusal.message << "; nothing was changed\n";
            SPDLOG_ERROR("Refused before delivery: {}", refusal.message);
            return refusal.cls == rdb::ErrorClass::Environment ? system::errc::io_error : system::errc::protocol_error;
          }
          if (const CounterCheck counter = checkRotationCounter(coreInstance); !counter.refusal.empty()) {
            std::cerr << "xretractor: " << counter.refusal << "; nothing was changed\n";
            SPDLOG_ERROR("Refused before delivery: {}", counter.refusal);
            return counter.environment ? system::errc::io_error : system::errc::protocol_error;
          }
          const std::string target = peer.queryFile.empty() ? appCfg.serviceQueryFile : peer.queryFile;
          SPDLOG_INFO("Detected running service unit '{}'; delivering compiled query set to {}.", peer.unit, target);
          if (!servicecontrol::deliverQueryFile(sInputFile, target)) {
            std::cerr << "Failed to write query file to service: " << target << '\n';
            return system::errc::io_error;
          }
          const bool userScope = peer.scope == FlockServiceGuard::PeerInfo::Scope::User;
          const int rc         = servicecontrol::restartService(userScope, peer.unit);
          if (rc != 0) {
            std::cerr << "Failed to restart service unit '" << peer.unit << "' (service manager rc=" << rc << ").";
            if (!userScope) std::cerr << " A system unit restart requires privileges (run with sudo).";
            std::cerr << '\n';
            return system::errc::operation_not_permitted;
          }
          std::println("Query compiled OK and sent to running service '{}' (restart requested).", peer.unit);
          return system::errc::success;
        }
        // Nie ma żywego serwisu, albo jest, ale operator zażądał własnej tożsamości -
        // transakcja startowa poniżej albo wystartuje tę instancję, albo zgłosi brak dostępnej
        // blokady (no_lock_available); nie próbujemy restartu.
      }
    }

    // Domyślny katalog storage z opcjonalnego pliku konfiguracyjnego (toml++).
    // Stosowany tylko gdy zestaw RQL nie podał własnej dyrektywy :STORAGE (RQL ma
    // pierwszeństwo) i gdy istnieją realne zapytania - w trybie idle coreInstance jest
    // pusty, dataModel nie powstaje, więc domyślny storage nie ma tam zastosowania.
    if (!appCfg.storageDir.empty() && !coreInstance.empty() &&
        std::ranges::none_of(coreInstance, [](const auto &it) { return it.id == ":STORAGE"; })) {
      query storageDirective;
      storageDirective.id       = ":STORAGE";
      storageDirective.filename = appCfg.storageDir;
      coreInstance.push_back(storageDirective);
      SPDLOG_INFO("Default storage directory from config: {}", appCfg.storageDir);
    }
  } catch (std::exception &e) {
    std::cerr << e.what() << "\n";
    return system::errc::interrupted;
  }

  // Te same kontrole czterech drog (#473), przed pierwsza czynnoscia startu. Nie w -c:
  // kompilacja nie musi biec na maszynie z danymi. K2 to odmowa planu, K4 - jak przy liczniku
  // ponizej - io_error z zachowanym planem, wiec jednostka wstanie z nim po naprawie srodowiska.
  if (const rdb::Refusal refusal = checkPlanStorage(coreInstance, {}); !refusal.message.empty()) {
    std::cerr << "xretractor: " << refusal.message << '\n';
    if (refusal.cls == rdb::ErrorClass::Environment) {
      SPDLOG_ERROR("Cannot start, plan kept: {}", refusal.message);
      return system::errc::io_error;
    }
    SPDLOG_ERROR("Plan refused: {}", refusal.message);
    return refusePlan();
  }
  // Licznik rotacji (#472): wadliwa tresc to odmowa planu jak wyzej, ale nieczytelny plik nie obciaza
  // planu - kod io_error bez odmowy, wiec jednostka wstanie z tym samym planem po naprawie nosnika.
  if (const CounterCheck counter = checkRotationCounter(coreInstance); !counter.refusal.empty()) {
    std::cerr << "xretractor: " << counter.refusal << '\n';
    if (counter.environment) {
      SPDLOG_ERROR("Cannot start, plan kept: {}", counter.refusal);
      return system::errc::io_error;
    }
    SPDLOG_ERROR("Plan refused: {}", counter.refusal);
    return refusePlan();
  }

  // Od tego miejsca zaczyna sie transakcja startowa zwyklej instancji. Najpierw blokada
  // tozsamosci, potem atomowe roszczenie magistrali, dopiero potem kasowanie artefaktow.
  // Przegrany rownolegly start nie dochodzi dzieki temu do zadnej czynnosci destrukcyjnej.
  if (!guard.acquireLock()) {
    // Pliku blokady nie da sie uzyc (dowiazanie, zly typ, obcy wlasciciel, blad systemu). To nie
    // jest zajeta instancja, wiec inny kod wyjscia niz no_lock_available ponizej.
    if (!guard.acquireLockError().empty()) {
      std::cerr << "xretractor: " << guard.acquireLockError() << '\n';
      return system::errc::io_error;
    }
    // Odmowa startu musi byc widoczna tam, gdzie widac pozostale odmowy z tej transakcji
    // (konflikt strumienia, licznika, magistrali) - czyli na stderr, nie tylko w logu. Skrypt,
    // ktory startuje serwer w tle i po chwili odpytuje go klientem, nie ma innego sposobu, zeby
    // zauwazyc, ze jego serwer nie wstal: bez komunikatu pracuje dalej na cudzej instancji.
    const FlockServiceGuard::PeerInfo peer = guard.readPeerInfo();
    std::cerr << "xretractor: " << ownerLabel(earlyServerName) << " is already running";
    if (peer.pid != 0) std::cerr << " (pid " << peer.pid << ")";
    if (!peer.queryFile.empty()) std::cerr << ", queries: " << peer.queryFile;
    std::cerr << "\nxretractor: use --name <name> to run a second, independent instance\n";
    SPDLOG_ERROR("Cannot acquire service lock, {} is already running (pid {}).", ownerLabel(earlyServerName), peer.pid);
    return system::errc::no_lock_available;
  }

  if (!guard.acquireIpcLock(ipc::names(earlyServerName).queryQueue)) {
    std::cerr << "xretractor: cannot acquire IPC identity for " << ownerLabel(earlyServerName)
              << "; another instance may own the same IPC objects\n";
    return system::errc::no_lock_available;
  }

  bus::Bus xrdbbus(bus::segmentName());
  const std::vector<std::string> claimedStreams = planStreamNames(coreInstance);
  const std::string counterPath                 = planCounterPath(coreInstance);
  // Domyslny `:STORAGE` z konfiguracji jest juz w planie (dopisany wyzej), wiec fallback zostaje
  // pusty - a gdy plan nie ma zadnego katalogu, sciezki normalizuja sie wzgledem katalogu roboczego,
  // czyli dokladnie tam, gdzie rdb::StoragePaths zalozy pliki.
  const std::vector<std::string> claimedStores = planStorePaths(coreInstance, {});
  // Sciezka BEZWZGLEDNA, tak samo jak w pliku blokady (setServiceQueryFile wyzej). Slot czyta
  // operator z innego katalogu roboczego niz serwer, wiec `xqry --bus` z pozycja wzgledna
  // wskazywalby plik, ktorego pod ta nazwa u niego nie ma.
  const std::string queryFile = vm.contains("queryfile") ? absolutePathOf(vm["queryfile"].as<std::string>()) : std::string{};
  // Tryb pracy jest wlasnoscia URUCHOMIENIA, nie planu: dwa serwery na tym samym pliku zapytan
  // moga liczyc raz z zegarem, raz offline. Operator widzi wiec w `xqry --bus` to, co
  // wybrala linia polecen, a nie to, co da sie odczytac z .rql.
  //
  // Serwisem jest zarowno instancja z --service (log do journald), jak i ta wykryta jako
  // jednostka systemd: dla patrzacego na tabele to jeden fakt -- "tego nie zabijaj recznie".
  const std::uint32_t runModes =
      (vm.contains("realtime") ? bus::mode::kRealTime : 0U) | (vm.contains("no-clock") ? bus::mode::kNoClock : 0U) |
      (vm.contains("until-eof") ? bus::mode::kUntilEof : 0U) |
      (loopLimitVar != executorsm::inifitie_loop ? bus::mode::kLoopLimit : 0U) |
      (vm.contains("xqrywait") ? bus::mode::kXqryWait : 0U) | (serviceMode ? bus::mode::kService : 0U);
  // Reguly "usluga jest dokladnie jedna" pilnuje Bus::claim() pod muteksem magistrali - patrz
  // komentarz przy jego deklaracji. Sprawdzenie po migawce instances() przed roszczeniem bylo
  // nieatomowe i przepuszczalo dwa rownolegle starty z roznymi nazwami.
  const bus::ClaimResult claimed = xrdbbus.claim({.name        = earlyServerName,
                                                  .queryFile   = queryFile,
                                                  .unit        = systemd.unit.value_or(std::string{}),
                                                  .counterPath = counterPath,
                                                  .modes       = runModes,
                                                  .streams     = claimedStreams,
                                                  .stores      = claimedStores});

  switch (claimed.status) {
    case bus::ClaimStatus::Claimed:
      break;
    case bus::ClaimStatus::Conflict: {
      const std::string owner = ownerLabel(claimed.ownerName);
      std::cerr << "xretractor: stream '" << claimed.stream << "' is already served by " << owner << " (pid " << claimed.ownerPid
                << ")\n";
      SPDLOG_ERROR("Stream '{}' is already served by {} (pid {}).", claimed.stream, owner, claimed.ownerPid);
      return system::errc::device_or_resource_busy;
    }
    case bus::ClaimStatus::CounterConflict: {
      const std::string owner = ownerLabel(claimed.ownerName);
      std::cerr << "xretractor: rotation counter file '" << claimed.detail << "' is already used by " << owner << " (pid "
                << claimed.ownerPid << ")\n";
      SPDLOG_ERROR("Rotation counter file '{}' is already used by {} (pid {}).", claimed.detail, owner, claimed.ownerPid);
      return system::errc::device_or_resource_busy;
    }
    case bus::ClaimStatus::StoreConflict: {
      const std::string owner = ownerLabel(claimed.ownerName);
      std::cerr << "xretractor: storage file '" << claimed.detail << "' is already written by " << owner << " (pid "
                << claimed.ownerPid << ")\n";
      SPDLOG_ERROR("Storage file '{}' is already written by {} (pid {}).", claimed.detail, owner, claimed.ownerPid);
      return system::errc::device_or_resource_busy;
    }
    case bus::ClaimStatus::ServiceConflict: {
      const std::string owner = ownerLabel(claimed.ownerName);
      std::cerr << "xretractor: a service instance is already running as " << owner << " (pid " << claimed.ownerPid
                << "); only one service instance is allowed\n";
      SPDLOG_ERROR("Refused: a service instance is already running as {} (pid {}).", owner, claimed.ownerPid);
      return system::errc::device_or_resource_busy;
    }
    case bus::ClaimStatus::NameConflict: {
      // Blokada tozsamosci IPC przepuscila start, bo jej plik zniknal spod zywego serwera (czyszczenie
      // /tmp) albo lezy w innym PrivateTmp; slot magistrali jest drugim dowodem i ten sam kod wyjscia.
      const std::string owner = ownerLabel(claimed.ownerName);
      std::cerr << "xretractor: " << owner << " is already running (pid " << claimed.ownerPid << ")\n"
                << "xretractor: use --name <name> to run a second, independent instance\n";
      SPDLOG_ERROR("Refused: {} is already running (pid {}).", owner, claimed.ownerPid);
      return system::errc::no_lock_available;
    }
    case bus::ClaimStatus::TooLarge:
    case bus::ClaimStatus::NoFreeSlot:
      std::cerr << "xretractor: cannot register on the xrdbbus bus: " << claimed.detail << '\n';
      SPDLOG_ERROR("Cannot register on the xrdbbus bus: {}", claimed.detail);
      return system::errc::device_or_resource_busy;
    case bus::ClaimStatus::Unavailable:
      // Utrzymujemy dotychczasowa decyzje fail-open. Blokada instancji nadal chroni jej IPC,
      // ale przy niedostepnej magistrali rozlacznosc zasobow miedzy nazwami nie jest wymuszana.
      SPDLOG_WARN("xrdbbus: {}; stream name uniqueness is NOT enforced.", claimed.detail);
      break;
    case bus::ClaimStatus::NotReserved:
      // Nieosiagalne: ten status zwraca wylacznie activateReservedPlan().
      SPDLOG_ERROR("Bus claim reported a missing plan reservation: {}", claimed.detail);
      return system::errc::state_not_recoverable;
  }

  signal(SIGINT, handleSignal);   // Ctrl+C
  signal(SIGTERM, handleSignal);  // Terminate
  signal(SIGHUP, handleSignal);   // Hangup

  // Poziom ERROR, bo Release wycina nizsze, a wtedy sink nie dostalby zadnego komunikatu.
  if (const char *faultSignal = std::getenv("RDB_FAULT_SIGNAL_IN_LOG"); faultSignal != nullptr) {
    spdlog::default_logger()->sinks().push_back(std::make_shared<raiseUnderLogLock>(std::atoi(faultSignal)));
    SPDLOG_ERROR("fault hook RDB_FAULT_SIGNAL_IN_LOG: raising signal {} under the log sink lock", faultSignal);
  }

  // Artefakty poprzedniego przebiegu znikaja ta sama droga co przy przeladowaniu planu
  // w locie (`xqry --reset`) - patrz dropStalePlanArtifacts w planSource.cpp.
  if (const auto cleared = dropStalePlanArtifacts(coreInstance); !cleared) {
    std::cerr << "xretractor: " << cleared.error().message() << '\n';
    SPDLOG_ERROR("Refused: {}", cleared.error().message());
    return system::errc::io_error;
  }

  executorsm exec;
  const int result =
      exec.run(coreInstance, guard, xrdbbus, cm, vm, appCfg, earlyServerName, systemd.unit.value_or(std::string{}));
  if (!exec.initializationError.message.empty()) {
    if (exec.initializationError.cls == rdb::ErrorClass::Plan) {
      std::cerr << "Check result:" << exec.initializationError.message << '\n';
      return refusePlan();
    }
    std::cerr << "xretractor: " << exec.initializationError.message << '\n';
  }
  return result;
} catch (const std::exception &error) {
  // Nieoczekiwany wyjatek (np. bad_alloc w slocie) obciaza plan jak FatalError: zatrzask
  // sprawia, ze cleanup() w atexit oproznia plik zapytan jednostki (#475). Poza jednostka
  // systemd sciezka pliku jest pusta i zatrzask nie zmienia niczego.
  fatalErrorRaised.store(true, std::memory_order_release);
  const char *const executable = argc > 0 && argv[0] != nullptr ? argv[0] : "xretractor";
  std::fputs(executable, stderr);
  std::fputs(": unexpected error: ", stderr);
  std::fputs(error.what(), stderr);
  std::fputc('\n', stderr);
  return EXIT_FAILURE;
} catch (...) {
  fatalErrorRaised.store(true, std::memory_order_release);
  const char *const executable = argc > 0 && argv[0] != nullptr ? argv[0] : "xretractor";
  std::fputs(executable, stderr);
  std::fputs(": unexpected non-standard error\n", stderr);
  return EXIT_FAILURE;
}
