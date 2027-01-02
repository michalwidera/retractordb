#include "executorsm.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <iostream>
#include <map>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <utility>

#include <spdlog/spdlog.h>

#include "bus.hpp"
#include "executorsmState.hpp"
#include "persistentCounter.hpp"
#include "planSource.hpp"
#include "rdb/error.hpp"
#include "serviceControl.hpp"

// Przeladowanie calego planu (`xqry --reset`): trzyczesciowy transfer tekstu, jego walidacja
// na kopii i wymiana epoki. Stan wspolny opisuje executorsmState.hpp.
using namespace esm;

namespace {
/// Gorna granica transferu planu kanalem `reset`. Nie jest to limit rozmiaru planu jako
/// takiego, tylko zabezpieczenie przed niedomknietym transferem: zle zachowany klient nie
/// moze rosnac serwerowi w pamieci bez konca. 512 porcji to okolo 200 kB tekstu RQL.
constexpr int kResetMaxChunks{512};

/// Gorna granica sklejonego tekstu jednego transferu. Sama liczba porcji jej nie wyznacza:
/// rozmiar porcji wybiera KLIENT, a kolejka komend przepuszcza do ipc::kQueryQueueMaxMessageSize
/// bajtow, wiec 512 porcji po 1000 B to juz pol megabajta, a nie zapowiedziane 200 kB. Wartosc
/// odpowiada 512 porcjom po 400 B, czyli temu, co naprawde wysyla xqry (kResetChunkBytes).
constexpr std::size_t kResetMaxPlanBytes{204800};

/// Ile transferow moze byc rozpoczetych naraz. Klucz mapy to PID klienta, wiec bez tego limitu
/// wystarczy wolac `reset-begin` z kolejnych procesow i nigdy nie domykac: kazdy zostawia wpis
/// do konca zycia serwera. Osiem transferow po 200 kB to 1,6 MB i tyle wynosi cala pamiec,
/// ktora ten kanal jest w stanie zajac.
constexpr std::size_t kResetMaxTransfers{8};

/// Po tym czasie bez ani jednej porcji transfer jest uznawany za porzucony. Klient zabity
/// miedzy `reset-begin` a `reset-commit` nie ma jak po sobie posprzatac, a serwer nie ma jak sie
/// o tym dowiedziec: kanal IPC nie niesie rozlaczenia.
constexpr std::chrono::seconds kResetTransferTtl{60};

/// Transfer planu w toku, per klient (db.id). Trzymany BEZ muteksu, bo dotyka go wylacznie
/// watek komunikacyjny - IpcServer prowadzi dokladnie jedna petle odbioru komend.
/// @requirements-exempt ResetTransfer: Stan transferu planu; obsluge porcji i terminow realizuja funkcje przeladowania.
struct ResetTransfer {
  int expectedChunks{0};
  int receivedChunks{0};
  std::string text;
  std::chrono::steady_clock::time_point lastActivity{std::chrono::steady_clock::now()};
};
std::map<int, ResetTransfer> resetTransfers;

/// Usuwa transfery, ktore od ostatniej porcji milcza dluzej niz kResetTransferTtl. Wolane
/// wylacznie z resetBegin: sprzatac warto tam, gdzie o miejsce sie prosi, a osobny zegar dla
/// kanalu uzywanego raz na wiele godzin bylby kosztem bez pokrycia.
void purgeStaleResetTransfers(std::chrono::steady_clock::time_point now) {
  for (auto it = resetTransfers.begin(); it != resetTransfers.end();) {
    if (now - it->second.lastActivity > kResetTransferTtl) {
      SPDLOG_WARN("reset transfer of client {} abandoned; {} of {} chunks dropped", it->first, it->second.receivedChunks,
                  it->second.expectedChunks);
      it = resetTransfers.erase(it);
    } else {
      ++it;
    }
  }
}
}  // namespace

std::string executorsm::validatePlanText(const std::string &planText, const bool planAlreadyAccepted) {
  qTree candidate;
  const PlanSource loaded = parsePlanText(candidate, planText);
  if (loaded.status != "OK") return "Fail parse: " + loaded.status;

  // --- DO SYSTEM nie przechodzi kanalem `reset` ---
  //
  // DO SYSTEM jest wykonaniem dowolnego polecenia powloki na koncie, na ktorym biegnie ta
  // instancja. Wolno je zamowic WYLACZNIE w pliku planu, ktorego autorem jest operator
  // uruchamiajacy usluge - kanal IPC autorstwa nie niesie, wiec nadawcy resetu nie czyni
  // operatorem. Ta sama granica odcina SYSTEM od kanalu ad-hoc: patrz attachAdHocRule.
  //
  // JAK: petla po zestawie SWIEZO SPARSOWANYM. Reguly wypelnia parser, a nie kompilacja, wiec
  // tutaj sa juz wszystkie. Miejsce jest wymuszone z dwoch stron - PO parsowaniu, bo wczesniej
  // nie ma czego ogladac, i PRZED reservePlan(), bo odmowa nie moze zostawic rezerwacji
  // w gniezdzie magistrali: rezerwacja jest tam pojedyncza i blokowalaby kazdy nastepny reset.
  //
  // DLACZEGO CALY ZESTAW, A NIE SAMA REGULA: pominiecie reguly nie usuwa jej z planu, tylko
  // ODKLADA. applyPendingPlan zapisuje przyjety TEKST do pliku zapytan uslugi, a start z pliku
  // planu zadnego sprawdzenia nie przechodzi - wiec regula wycieta w locie wrocilaby uzbrojona
  // przy najblizszym restarcie, juz po "dozwolonej" stronie granicy. Czesciowe przyjecie
  // zamienia odmowe w przyjecie opoznione. Protokol i tak nie ma jak go przekazac:
  // `reset-commit` zwraca jedno OK albo jedno Rejected, bez miejsca na "przyjeto, ale bez r1".
  //
  // DLACZEGO ISTNIEJE service.unrestricted: bez niego DO SYSTEM byloby w spakowanej usludze
  // funkcja praktycznie martwa, a nie tylko trudniej dostepna. postinst tworzy
  // /etc/retractor/startup.rql PUSTY i na niego wskazuje ExecStart jednostki, wiec instancja
  // wstaje bezczynna, a JEDYNA bezprzywilejowa droga podania jej planu to wlasnie `--reset`.
  // Obie pozostale drogi wymagaja roota i obie sa gorsze:
  //   - `xretractor plan.rql` wykrywa zywy serwis, nadpisuje plik planu i zleca RESTART
  //     jednostki (launcher.cpp: deliverQueryFile + restartService) - czyli zrywa ciaglosc
  //     liczenia, ktorej ta usluga ma strzec;
  //   - reczna edycja startup.rql jest NIETRWALA, bo ten sam plik nadpisuje applyPendingPlan
  //     przy kazdym udanym `--reset`; regula dopisana recznie znika po cichu.
  // Przelacznik oddaje wiec te funkcje temu, kto ma prawo o niej decydowac, zamiast kasowac ja
  // przy okazji zamykania kanalu.
  //
  // DLACZEGO W TOML, A NIE FLAGA W ARGV: flaga jednorazowa bylaby zaworem jednokierunkowym.
  // Tekst przyjety w trybie nieograniczonym trafia do pliku zapytan, ktorego start nie
  // sprawdza, wiec JEDNO uruchomienie z flaga instalowaloby regule powlokowa na stale - takze
  // dla instancji startujacych juz bez niej. Konfiguracja nie jest jednorazowa: usluga wstaje
  // z tym samym kluczem, wiec tryb i jego skutek nie rozjezdzaja sie w czasie. Powod drugi,
  // wezszy: flaga w argv dotyczylaby takze zwyklego `xretractor plan.rql`, gdzie jest
  // bezprzedmiotowa - tam autorem planu jest ten, kto go uruchomil.
  //
  // CZEGO PRZELACZNIK NIE OTWIERA: kanalu ad-hoc. Tam nie ma ani planu, ani zadnego artefaktu
  // operatora - jest pojedyncza regula od dowolnego klienta - wiec attachAdHocRule odmawia
  // bezwarunkowo i tego klucza nie czyta.
  //
  // NA CZYM TEN TRYB STOI: z kluczem ON kanal reset jest kanalem zdalnego wykonania kodu,
  // bramkowanym juz wylacznie uprawnieniami obiektow IPC. Dlatego sa one pinowane jawnie -
  // patrz ipc::kObjectPermissions; inaczej tryb zalezalby od umaska jednostki systemd.
  //
  // RESTART NA HORYZONCIE (#640) tej kontroli nie przechodzi: jego tekst to plan biezacej epoki,
  // czyli plik operatora albo zestaw, ktory ta kontrola juz raz przepuscila.
  if (!cfgUnrestricted && !planAlreadyAccepted)
    for (const auto &q : candidate)
      for (const auto &r : q.lRules)
        if (r.action == rule::SYSTEM)
          return "Rejected: rule '" + r.name + "' on stream '" + q.id +
                 "' uses DO SYSTEM; a plan sent over the reset channel may not carry shell actions (put the rule in the plan "
                 "file the service starts from, or set service.unrestricted in the service config)";

  // Zestaw bez ani jednej instrukcji jest LEGALNY: tak sprowadza sie usluge do stanu
  // zerowego, w ktorym czeka na nastepny plan. To ta sama droga, ktora idzie start
  // z pustym plikiem zapytan.
  if (!candidate.empty()) {
    compiler localCompiler(candidate);
    localCompiler.setHistoryMemoryBudget(cfgHistoryMemoryMib);
    localCompiler.setDefaultRetention(cfgDefaultRetention);
    if (const std::string response = localCompiler.compile(); response != "OK") return "Fail compile:" + response;
    if (const rdb::Refusal refusal = checkPlanStorage(candidate, cfgStorageDir); !refusal.message.empty())
      return "Rejected: " + refusal.message;
    // Obie przyczyny to tutaj odmowa zadania: dotychczasowy plan jest nietkniety i liczy dalej (#472).
    if (const CounterCheck counter = checkRotationCounter(candidate); !counter.refusal.empty())
      return "Rejected: " + counter.refusal;
    if (verboseMode)
      for (const std::string &warning : deprecatedFileWarnings(candidate))
        std::println(std::cerr, "xretractor: warning: {}", warning);
    for (const std::string &warning : deviceTimeoutWarnings(candidate, cfgSourcesTimeout))
      SPDLOG_ERROR("Reset plan: {}", warning);
    for (const std::string &warning : localCompiler.fieldNameWarnings())
      SPDLOG_ERROR("Reset plan: {}", warning);
    for (const std::string &warning : loaded.warnings)
      SPDLOG_ERROR("Reset plan: {}", warning);
    // Ten sam wykaz co przy starcie (launcher), tylko do dziennika - kanal reset nie ma stderr operatora.
    // Poziom ERROR z tego samego powodu co raport ad-hoc (executorsmAdHoc.cpp): Release wycina nizsze.
    for (const auto &[stream, reason] : localCompiler.unboundedDiskStreams())
      SPDLOG_ERROR("Reset plan: stream {} grows without bound on disk ({})", stream, reason);
  }

  // Limity i rozlacznosc nazw sa rozstrzygane atomowo w magistrali, ZANIM resetCommit()
  // opublikuje zadanie wymiany. Udane roszczenie jest zarazem rezerwacja nazw nowego planu:
  // inna instancja nie moze ich zajac w oknie miedzy odpowiedzia dla klienta a granica epoki.
  // Odmowa nie zmienia slotu, wiec stary plan zachowuje takze swoje dotychczasowe roszczenie.
  if (busPtr != nullptr) {
    const bus::ClaimResult claimed =
        busPtr->reservePlan(planStreamNames(candidate), planCounterPath(candidate), planStorePaths(candidate, cfgStorageDir));
    switch (claimed.status) {
      case bus::ClaimStatus::Claimed:
        break;
      case bus::ClaimStatus::Conflict: {
        const std::string owner = claimed.ownerName.empty() ? "the unnamed instance" : "instance '" + claimed.ownerName + "'";
        return "Rejected: stream '" + claimed.stream + "' is already served by " + owner + " (pid " +
               std::to_string(claimed.ownerPid) + ")";
      }
      case bus::ClaimStatus::CounterConflict: {
        const std::string owner = claimed.ownerName.empty() ? "the unnamed instance" : "instance '" + claimed.ownerName + "'";
        return "Rejected: rotation counter file '" + claimed.detail + "' is already used by " + owner + " (pid " +
               std::to_string(claimed.ownerPid) + ")";
      }
      case bus::ClaimStatus::StoreConflict: {
        const std::string owner = claimed.ownerName.empty() ? "the unnamed instance" : "instance '" + claimed.ownerName + "'";
        return "Rejected: storage file '" + claimed.detail + "' is already written by " + owner + " (pid " +
               std::to_string(claimed.ownerPid) + ")";
      }
      case bus::ClaimStatus::ServiceConflict:
        // Nieosiagalne z tego samego powodu co w getAdHoc: reservePlan nie dotyka maski trybow.
        FatalError("executorsm::validatePlanText: bus reported a service mode conflict");
        break;
      case bus::ClaimStatus::NameConflict:
        // Nieosiagalne: nazwa instancji trafia do slotu wylacznie w claim().
        FatalError("executorsm::validatePlanText: bus reported an instance name conflict");
        break;
      case bus::ClaimStatus::NotReserved:
        // Nieosiagalne: ten status zwraca wylacznie activateReservedPlan().
        FatalError("executorsm::validatePlanText: bus reported a missing plan reservation");
        break;
      case bus::ClaimStatus::TooLarge:
      case bus::ClaimStatus::NoFreeSlot:
        return "Rejected: cannot register the replacement plan on the xrdbbus bus: " + claimed.detail;
      case bus::ClaimStatus::Unavailable:
        if (busPtr->attached()) return "Rejected: cannot reserve the replacement plan on the xrdbbus bus: " + claimed.detail;
        SPDLOG_WARN("xrdbbus: {}; replacement plan stream name uniqueness is NOT enforced.", claimed.detail);
        break;
    }
  }
  return {};
}

ptree executorsm::resetBegin(const ptree &ptInval) {
  ptree ptRetval;
  const int clientId = ptInval.get("db.id", 0);
  const int chunks   = ptInval.get("db.argument", -1);
  if (chunks < 0 || chunks > kResetMaxChunks) {
    ptRetval.put("db", "Rejected: chunk count out of range (0.." + std::to_string(kResetMaxChunks) + ")");
    SPDLOG_ERROR("reset-begin rejected: chunk count {} out of range", chunks);
    return ptRetval;
  }
  purgeStaleResetTransfers(std::chrono::steady_clock::now());
  // Odmowa, a nie usuniecie najstarszego transferu: cudzy zestaw w polowie drogi nalezy do
  // klienta, ktory nadal czeka na odpowiedz, a odebranie mu miejsca zamienialoby jego transfer
  // w niezrozumiale "no plan transfer in progress" przy nastepnej porcji. Odmowa jest przy tym
  // samoleczaca -- najdalej po kResetTransferTtl miejsce zwalnia sprzatanie powyzej.
  if (!resetTransfers.contains(clientId) && resetTransfers.size() >= kResetMaxTransfers) {
    ptRetval.put("db", "Rejected: too many plan transfers in progress (" + std::to_string(kResetMaxTransfers) + ")");
    SPDLOG_ERROR("reset-begin rejected: {} plan transfers already in progress", resetTransfers.size());
    return ptRetval;
  }
  // Nadpisanie transferu w toku jest zamierzone: klient, ktory zaczyna od nowa, przerwal
  // poprzedni. Bez tego porzucony transfer blokowalby nastepny az do konca procesu.
  resetTransfers[clientId] = ResetTransfer{.expectedChunks = chunks, .receivedChunks = 0, .text = {}};
  ptRetval.put("db", "OK");
  return ptRetval;
}

ptree executorsm::resetChunk(const ptree &ptInval) {
  ptree ptRetval;
  const int clientId = ptInval.get("db.id", 0);
  const auto it      = resetTransfers.find(clientId);
  if (it == resetTransfers.end()) {
    ptRetval.put("db", "Rejected: no plan transfer in progress");
    SPDLOG_ERROR("reset-chunk rejected: no transfer in progress for client {}", clientId);
    return ptRetval;
  }
  // Kolejnosc porcji gwarantuje sam protokol: klient wysyla nastepna dopiero po odpowiedzi
  // na poprzednia, a kolejka komend zachowuje kolejnosc. Sprawdzana jest za to LICZBA -
  // nadmiarowa porcja znaczy, ze po drugiej stronie dzieje sie cos innego niz zapowiedziany
  // transfer, a wtedy plan nie moze zostac sklejony "prawie dobrze".
  if (it->second.receivedChunks >= it->second.expectedChunks) {
    const int expected = it->second.expectedChunks;
    resetTransfers.erase(it);
    ptRetval.put("db", "Rejected: more chunks than the announced " + std::to_string(expected));
    SPDLOG_ERROR("reset-chunk rejected: more chunks than the announced {} for client {}", expected, clientId);
    return ptRetval;
  }
  // Limit bajtow, a nie tylko porcji: rozmiar porcji nalezy do klienta, wiec zapowiedziane
  // 512 porcji moze znaczyc i 200 kB, i pol megabajta -- patrz kResetMaxPlanBytes.
  const std::string chunk = ptInval.get("db.argument", "");
  if (it->second.text.size() + chunk.size() > kResetMaxPlanBytes) {
    resetTransfers.erase(it);
    ptRetval.put("db", "Rejected: plan text exceeds " + std::to_string(kResetMaxPlanBytes) + " bytes");
    SPDLOG_ERROR("reset-chunk rejected: plan text of client {} exceeds {} bytes", clientId, kResetMaxPlanBytes);
    return ptRetval;
  }
  it->second.text += chunk;
  ++it->second.receivedChunks;
  it->second.lastActivity = std::chrono::steady_clock::now();
  ptRetval.put("db", "OK");
  return ptRetval;
}

ptree executorsm::resetCommit(const ptree &ptInval) {
  ptree ptRetval;
  const int clientId = ptInval.get("db.id", 0);
  const auto it      = resetTransfers.find(clientId);
  if (it == resetTransfers.end()) {
    ptRetval.put("db", "Rejected: no plan transfer in progress");
    SPDLOG_ERROR("reset-commit rejected: no transfer in progress for client {}", clientId);
    return ptRetval;
  }
  if (it->second.receivedChunks != it->second.expectedChunks) {
    const int got      = it->second.receivedChunks;
    const int expected = it->second.expectedChunks;
    resetTransfers.erase(it);
    ptRetval.put("db", "Rejected: incomplete transfer (" + std::to_string(got) + " of " + std::to_string(expected) + ")");
    SPDLOG_ERROR("reset-commit rejected: incomplete transfer, {} of {} chunks", got, expected);
    return ptRetval;
  }
  std::string planText = std::move(it->second.text);
  resetTransfers.erase(it);

  // Jedna wymiana naraz. Sprawdzenie musi wypasc PRZED validatePlanText(), bo to ona rezerwuje
  // zasoby w gniezdzie magistrali, a rezerwacja jest tam pojedyncza - patrz planSwapInFlight.
  // Odmowa jest przy okazji uczciwsza od poprzedniego "ostatni wygrywa": zestaw przyjety
  // i nadpisany przez nastepny nigdy nie ruszal, a jego klient dostawal "OK".
  //
  // Zajecie przez compare_exchange, a nie odczyt i pozniejszy zapis: od #640 flage podnosi takze
  // watek glowny (restart na horyzoncie osi), wiec miedzy odczytem a zapisem mogl wejsc drugi
  // rezerwujacy.
  if (bool idle = false; !planSwapInFlight.compare_exchange_strong(idle, true, std::memory_order_acq_rel)) {
    ptRetval.put("db", "Rejected: a plan reload is already in progress");
    SPDLOG_ERROR("reset-commit rejected: a plan reload is already in progress");
    return ptRetval;
  }
  // Zdobyta flaga gasnie na kazdej drodze wyjscia poza przyjeciem, takze po wyjatku z walidacji:
  // zostawiona w gorze odrzucalaby kazdy nastepny reset i zatrzymala restart na horyzoncie.
  struct SwapClaim {
    bool accepted{false};
    SwapClaim()                             = default;
    SwapClaim(const SwapClaim &)            = delete;
    SwapClaim &operator=(const SwapClaim &) = delete;
    ~SwapClaim() {
      if (!accepted) planSwapInFlight.store(false, std::memory_order_release);
    }
  } claim;

  if (const std::string refusal = validatePlanText(planText); !refusal.empty()) {
    ptRetval.put("db", refusal);
    SPDLOG_ERROR("reset-commit rejected: {}", refusal);
    return ptRetval;
  }

  {
    std::scoped_lock lock(core_mutex);
    pendingPlanText = std::move(planText);
  }
  // Znacznik wymiany jest juz podniesiony (compare_exchange wyzej), a zadanie wymiany idzie
  // dopiero teraz. Odwrotnie watek glowny zdazylby przeprowadzic cala wymiane i zdjac flage,
  // ktora dopiero potem zostalaby podniesiona - na zawsze, odrzucajac kazdy nastepny reset.
  claim.accepted = true;
  planResetRequested.store(true, std::memory_order_release);
  cv.notify_all();
  SPDLOG_INFO("Plan reload accepted; the running plan will be replaced.");
  ptRetval.put("db", "OK");
  return ptRetval;
}

rdb::Result<> executorsm::applyPendingPlan(FlockServiceGuard &guard, bus::Bus &xrdbbus, const AppConfig &cfg) {
  std::string planText;
  {
    std::scoped_lock lock(core_mutex);
    planText = std::move(pendingPlanText);
    pendingPlanText.clear();
  }
  planResetRequested.store(false, std::memory_order_release);

  // Hak diagnostyczny testu regresyjnego it_service_reset_double, ta sama droga co
  // RDB_FAULT_GET_AWAIT_EPOCH_SWAP. Rozciaga (o podana liczbe ms) DOKLADNIE to okno, w ktorym
  // tekst planu jest juz zabrany, a jego rezerwacja na magistrali jeszcze nie aktywowana.
  // Wyscigu z dwoma klientami nie da sie zamowic - bez haka trafienie wymagalo omiatania
  // przesuniecia miedzy dwoma `xqry -q` (trafienie 1 na 14 prob).
  if (const char *delayMs = std::getenv("RDB_FAULT_PLAN_SWAP_DELAY"); delayMs != nullptr)
    std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(delayMs)));

  // Licznik rotacji nalezy do planu, ktory wlasnie odszedl. Nowy powstanie nizej, o ile
  // nowy plan w ogole niesie :ROTATION.
  pCounterPtr.reset();

  {
    std::scoped_lock lock(core_mutex);
    // Plan wymienia sie PRZEZ ZAWARTOSC tego samego obiektu: `cm` i wszystkie wskazniki na
    // qTree sa zwiazane z nim na stale. Przypisanie pustego drzewa czysci takze maxCapacity
    // i stan sortowania topologicznego - czego samo clear() na wektorze bazowym nie robi.
    *coreInstancePtr = qTree{};
    cmPtr->reset();
    processedLines.clear();
    adHocPlanRevision.store(0, std::memory_order_release);

    const PlanSource loaded = parsePlanText(*coreInstancePtr, planText);
    if (loaded.status != "OK") {
      // Nieosiagalne przez kanal `reset`: resetCommit() przepuszcza wylacznie zestaw, ktory
      // przeszedl te sama droge na kopii. Gdyby jednak tu wyladowalo, epoka ma byc PUSTA,
      // a nie polowiczna - instancja z na wpol wczytanym planem liczylaby cos, czego nikt
      // nie zamowil.
      SPDLOG_ERROR("Plan reload failed at parse stage: {}; falling back to idle mode.", loaded.status);
      *coreInstancePtr = qTree{};
      cmPtr->reset();
    } else {
      processedLines = loaded.lines;
      if (!coreInstancePtr->empty()) {
        if (const std::string response = cmPtr->compile(); response != "OK") {
          SPDLOG_ERROR("Plan reload failed at compile stage: {}; falling back to idle mode.", response);
          *coreInstancePtr = qTree{};
          cmPtr->reset();
          processedLines.clear();
        }
      }
    }
    // Tekst, z ktorego restart na horyzoncie osi (#640) zbuduje nastepna epoke - tylko plan, ktory
    // faktycznie wszedl.
    epochPlanText = coreInstancePtr->empty() ? std::string{} : planText;

    // Domyslny katalog storage z konfiguracji - ta sama regula co przy starcie: dyrektywa
    // :STORAGE z RQL ma pierwszenstwo, a w planie pustym nie ma czego kierowac.
    if (!cfg.storageDir.empty() && !coreInstancePtr->empty() &&
        std::ranges::none_of(*coreInstancePtr, [](const auto &it) { return it.id == ":STORAGE"; })) {
      query storageDirective;
      storageDirective.id       = ":STORAGE";
      storageDirective.filename = cfg.storageDir;
      coreInstancePtr->push_back(storageDirective);
    }

    // Ostatnia chwila, w ktorej `:STORAGE` jest jeszcze w drzewie - dataModel usunie dyrektywy
    // przy budowie modelu, a zapytania ad-hoc nastepnej epoki potrzebuja tego katalogu.
    activeStorageDir = planStorageDir(*coreInstancePtr, cfg.storageDir);
  }

  // Oczekiwanie na model podniesione PRZED ogloszeniem planu na magistrali. Kolejnosc jest
  // istotna: activateReservedPlan() czyni nazwy strumieni widocznymi dla klientow, a model
  // powstaje dopiero na poczatku nastepnej epoki. Klient, ktory trafil w to okno, nie mial na
  // czym czekac -- predykat cv widzial dataModelExpected == false z epoki bezczynnej i komenda
  // wracala z "no active plan", choc plan zostal juz przyjety i ogloszony.
  dataModelExpected.store(!coreInstancePtr->empty(), std::memory_order_release);

  // Dwie porazki, dwie klasy (#472). Brak slotu albo rezerwacji po przyjetym resecie to zlamana
  // kolejnosc silnika (K1). Zamek magistrali, ktorego nie da sie wziac, to srodowisko - ale ani
  // EIO, ani odmowa: stary plan jest juz rozebrany, a restart wstalby z tym samym zepsutym zamkiem
  // (ENOTRECOVERABLE jest trwaly) w trybie fail-open, tylko ze STARYM planem z pliku i ze zgubionym
  // resetem, ktory klient dostal jako OK. Liczymy wiec nowym planem w tym samym trybie fail-open co
  // start (launcher) i ad-hoc; slot publikuje dalej nazwy starego planu, bo bez zamka nie da sie go
  // zmienic.
  const bus::ClaimResult activated = xrdbbus.activateReservedPlan();
  if (activated.status == bus::ClaimStatus::NotReserved)
    FatalError("Cannot activate the reserved bus resources: {}", activated.detail);
  if (activated.status == bus::ClaimStatus::Unavailable && xrdbbus.attached())
    SPDLOG_WARN("xrdbbus: {}; the reloaded plan is not published and stream name uniqueness is NOT enforced.", activated.detail);

  // Rezerwacja jest zuzyta, wiec od tej chwili wolno przyjac nastepny reset. Ani chwili
  // wczesniej: az dotad kolejne reservePlan() nadpisywaloby rezerwacje wlasnie aktywowana.
  planSwapInFlight.store(false, std::memory_order_release);

  RDB_TRY(dropStalePlanArtifacts(*coreInstancePtr));

  for (const auto &it : *coreInstancePtr)
    if (it.id == ":ROTATION") {
      RDB_TRY_ASSIGN(pCounterPtr, PersistentCounter::create(it.filename));
    }

  // Trwalosc planu: usluga, ktora zostanie zrestartowana, ma wstac z tym, co faktycznie
  // liczy, a nie z zestawem sprzed przeladowania. Niepowodzenie zapisu nie zatrzymuje
  // pracy - plan juz dziala, traci sie wylacznie jego przetrwanie restartu.
  if (!serviceQueryFilePath.empty()) {
    if (servicecontrol::writeQueryFile(planText, serviceQueryFilePath))
      SPDLOG_INFO("Plan persisted to '{}'.", serviceQueryFilePath);
    else
      SPDLOG_WARN("Plan is running but could NOT be persisted to '{}'; a restart would lose it.", serviceQueryFilePath);
  }

  guard.publishLockInfo();
  SPDLOG_INFO("Plan reloaded: {} node(s) in the new plan.", coreInstancePtr->size());
  return {};
}
