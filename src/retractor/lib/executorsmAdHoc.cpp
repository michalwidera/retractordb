#include "executorsm.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "bus.hpp"
#include "dataModel.hpp"
#include "executorsmState.hpp"
#include "fatalError.hpp"  // wylacznie hak RDB_FAULT_FATAL_IN_ADHOC
#include "persistentCounter.hpp"
#include "planSource.hpp"
#include "rdb/error.hpp"
#include "rdb/rationalFormat.hpp"
#include "RQLParser.hpp"

// Kanal ad-hoc: dolaczenie pojedynczej instrukcji SELECT/DECLARE albo reguly do planu, ktory
// juz dziala. Stan wspolny opisuje executorsmState.hpp.
using namespace esm;

/// Dolaczenie reguly do zywego planu - droga rozlaczna z importem strumienia.
///
/// Regula nie powoluje zadnej nazwy: wisi na strumieniu, ktory juz istnieje. Nie ma wiec czego
/// zaimportowac (compiler::importFrom przenosi WYLACZNIE wezly o nowych identyfikatorach, wiec
/// dla reguly jego lista wyjsciowa bylaby pusta), nie ma czego zgloszic na magistrali i nie ma
/// po co przebudowywac osi czasu - zbior interwalow planu zostaje ten sam, dlatego nie rusza
/// tez adHocPlanRevision.
ptree executorsm::attachAdHocRule(qTree &coreInstanceCopy, const std::string &streamName) {
  ptree ptRetval;
  const auto refuse = [&ptRetval](const std::string &message) {
    ptRetval.put(std::string("db"), "Rejected: " + message);
    SPDLOG_ERROR("AdHoc RULE rejected: {}", message);
    return ptRetval;
  };

  // Istnienie celu, jego typ (nie deklaracja), niepusty zakres DUMP i unikalnosc nazwy reguly
  // sprawdzil juz parser - bez tego nie byloby tu parseOut == "OK". Regula jest dokladnie jedna
  // (statementKeywords.size() == 1), wiec parser dopisal ja na koniec listy celu.
  query &copyTarget       = coreInstanceCopy.getQuery(streamName);
  const rule parsed       = copyTarget.lRules.back();
  const auto targetPolicy = copyTarget.policy;  // przed kompilacja kopii == polityka zywego strumienia

  // SYSTEM przez kanal ad-hoc bylby wykonaniem dowolnego polecenia powloki na serwerze przez
  // kazdego, kto otworzy segment IPC. W pliku planu autorem reguly jest ten, kto uruchamia
  // usluge - i to jest cala roznica. Akcja zostaje, kanal nie.
  //
  // SET (#531, D7) przechodzi bez osobnej bramki: kanal `reset` daje temu samemu klientowi IPC caly
  // plan, z regulami SET wlacznie, wiec regula dolaczona tutaj nie poszerza jego uprawnien. Typ
  // prawej strony (D4) sprawdza kompilacja kopii nizej. Numer reguly w tekscie nadaje parser z liczby
  // regul planu, wiec w konflikcie zapisu (D3) regula ad hoc wygrywa z kazda wczesniejsza.
  if (parsed.action != rule::DUMP && parsed.action != rule::SET)
    return refuse("AdHoc RULE supports DO DUMP and DO SET only; DO SYSTEM stays available in the plan file");

  const long int historyDepth = parsed.dumpRange.first < 0 ? -parsed.dumpRange.first : 0;

  // Pojemnosci nie da sie podniesc w locie: polityka trafia do deskryptora przy tworzeniu
  // streamInstance, a storage::setCapacity() dla strumienia niedeklarowanego nic nie robi.
  // Magazyn MEMORY jest pierscieniem o rozmiarze policy.second; rekord biezacy zajmuje jeden
  // slot, wiec na historie zostaje policy.second - 1. Glebszy zakres odmawiamy przed dolaczeniem.
  if (historyDepth > 0 && targetPolicy.first == "MEMORY" && std::cmp_greater_equal(historyDepth, targetPolicy.second))
    return refuse("stream '" + streamName + "' keeps only " + std::to_string(targetPolicy.second) +
                  " record(s) in memory, but a dump range reaching " + std::to_string(historyDepth) + " record(s) back needs " +
                  std::to_string(historyDepth + 1) + " (history plus the current record)");

  compiler localCompiler(coreInstanceCopy);
  localCompiler.setHistoryMemoryBudget(cfgHistoryMemoryMib);
  localCompiler.setDefaultRetention(cfgDefaultRetention);
  const auto response = localCompiler.compile();
  if (response != "OK") {
    ptRetval.put(std::string("db"), "Fail local chain compiler:" + response);
    SPDLOG_ERROR("Compile chain of adhoc rule failed: {}", response);
    return ptRetval;
  }

  query &compiledTarget     = coreInstanceCopy.getQuery(streamName);
  rule attached             = compiledTarget.lRules.back();
  const auto compiledLayout = compiledTarget.descriptorStorage();

  {
    std::scoped_lock scoped_lock(core_mutex);
    // Cel istnial w kopii, a kopia powstala z zywego planu pod ta sama blokada epoki - wiec jest
    // i tu. Sprawdzenie zostaje jako odmowa, nie RDB_ASSERT w getQuery(): komenda klienta nie ma
    // prawa konczyc serwera, nawet gdyby to rozumowanie kiedys przestalo byc prawdziwe.
    if (!coreInstancePtr->exists(streamName)) return refuse("stream '" + streamName + "' is no longer in the plan");
    query &live = coreInstancePtr->getQuery(streamName);
    // Warunek reguly adresuje rekord wyjsciowy celu po indeksie plaskim, wiec wolno go dolaczyc
    // tylko wtedy, gdy rekord ma w obu planach ten sam ksztalt. Kompilacja kopii przebiega
    // niezaleznie od tej, ktora zbudowala plan dzialajacy, a rownosc deskryptorow jest jedynym
    // uczciwym sprawdzianem, ze indeks znaczy po obu stronach to samo.
    if (!(compiledLayout == live.descriptorStorage()))
      return refuse("stream '" + streamName + "' has a different record layout in the recompiled plan");

    // Granica historii: PO dolaczeniu musi przybyc cala historia ORAZ rekord oceniany przez
    // WHEN. Przy c + historyDepth najstarszy odczyt (offset historyDepth) trafial jeszcze
    // w ostatni rekord sprzed dolaczenia. Bez historii regula rusza na pierwszym nowym rekordzie.
    attached.armAtCount = pProc->getStreamCount(streamName) + static_cast<size_t>(historyDepth) + 1;
    live.lRules.push_back(std::move(attached));
  }
  for (const std::string &warning : localCompiler.fieldNameWarnings())
    SPDLOG_ERROR("AdHoc: {}", warning);

  ptRetval.put(std::string("db"), "OK");
  return ptRetval;
}

ptree executorsm::getAdHoc(const std::string &adHocQuery) {
  ptree ptRetval;

  qTree coreInstanceCopy = *coreInstancePtr;

  // Zapytanie widzi zmienne VAR dzialajacego planu (#531, D7) - czyta je i pisze regula SET - ale nie
  // jego stale LET, ktore znikaja w parserze (#440 O1). Tablica powstaje z kopii, wiec indeksy
  // zmiennych sa te same co w zywym planie i jego dataModel.
  std::vector<std::string> statementKeywords;
  RqlConstants planNames = planVariableNames(coreInstanceCopy);
  auto [parseOut, first_keyword, stream_name] =
      parserRQLString(coreInstanceCopy, adHocQuery, statementKeywords, 1, {}, planNames);

  // Blad skladni rozstrzygamy PRZED first_keyword. Po bledzie parser zwraca "UNRECOGNIZED",
  // a kontrola slowa kluczowego nizej traktuje kazde nieoczekiwane slowo jako USTERKE SILNIKA.
  // Kolejnosc jest wiec tresciowa, nie porzadkowa: odwrocona, kazalaby literowke uzytkownika
  // zglosic jako blad wewnetrzny. Do fazy 1 refaktoru ta kontrola konczyla proces (FatalError),
  // wiec zalozenie "slowo kluczowe zawsze rozpoznane" bylo prawdziwe tylko dlatego, ze blad
  // parsowania zabijal serwer, zanim zdazyla je sprawdzic (patrz exit(EPERM) w RQLParser.cpp).
  if (parseOut != "OK") {
    ptRetval.put(std::string("db"), "Fail parse: " + parseOut);
    SPDLOG_ERROR("Parse adhoc query failed: {}", parseOut);
    return ptRetval;
  }

  if (first_keyword == "UNRECOGNIZED") {
    ptRetval.put(std::string("db"), "Unrecognized command. AdHoc query must start with SELECT, DECLARE or RULE");
    SPDLOG_ERROR("Unrecognized command in AdHoc query");
    return ptRetval;
  }

  // Parser przyjmuje caly program RQL. Kanal ad-hoc publikuje jednak jedna transakcje
  // SELECT, DECLARE albo RULE; sprawdzenie tylko pierwszego slowa pozwalalo ukryc zakazana
  // instrukcje jako drugi element programu zaczynajacego sie od SELECT.
  if (statementKeywords.size() != 1) {
    ptRetval.put(std::string("db"), "Fail parse: AdHoc accepts exactly one SELECT, DECLARE or RULE statement");
    SPDLOG_ERROR("Parse adhoc query failed: expected one statement, got {}", statementKeywords.size());
    return ptRetval;
  }

  if (first_keyword == "RULE") return attachAdHocRule(coreInstanceCopy, stream_name);

  // Lista DOZWOLONYCH, a nie zakazanych. Do 2026-09-25 stala tu lista zakazanych dyrektyw, w ktorej
  // zamiast ROTATION widnial literal "PERCOUTNER" - pozostalosc zmiany nazwy tokenu COPTION
  // w 7f939c09. Gramatyka takiego slowa nie zna, wiec `xqry -a "ROTATION 'plik'"` przechodzil
  // filtr i konczyl serwer FatalError-em "parser logic error". Kazda inna instrukcja - dyrektywa
  // kompilatora, DEFAULT VOLATILE, a takze przyszla instrukcja gramatyki - jest odmowa.
  if (first_keyword != "SELECT" && first_keyword != "DECLARE") {
    ptRetval.put(std::string("db"),
                 "Fail parse: AdHoc accepts only SELECT, DECLARE or RULE; '" + first_keyword + "' is not supported");
    SPDLOG_ERROR("Parse adhoc query failed: '{}' is not supported by AdHoc", first_keyword);
    return ptRetval;
  }

  // importFrom() pomija nazwe, ktora plan juz ma, wiec do 0.1.18 klient dostawal sukces, a nowy SELECT nie powstawal
  // (#763). Rodzina generatora nie tworzy strumienia o swojej nazwie, wiec `cell[2]` moze stac obok `cell`; zderzenie
  // nazw jej instancji odrzuca compiler::expandStreamGenerators().
  const bool isFamily = coreInstanceCopy.at(coreInstanceCopy.size() - 1).generatorSize != query::notAGenerator;
  if (!isFamily && coreInstancePtr->exists(stream_name)) {
    ptRetval.put(std::string("db"), "Rejected: stream '" + stream_name + "' already exists in this instance");
    SPDLOG_ERROR("AdHoc {} rejected: stream '{}' already exists", first_keyword, stream_name);
    return ptRetval;
  }

  // --until-eof jest trybem calego przebiegu. Deklaracja dolaczona pozniej musi
  // odziedziczyc ONESHOT tak samo jak deklaracje planu startowego, z tym samym wyjatkiem LOOP (#659).
  if (first_keyword == "DECLARE" && untilEofMode && !coreInstanceCopy[stream_name].isLoop)
    coreInstanceCopy[stream_name].isOneShot = true;

  // Hak testu it_fatal_exit_path, ta sama droga co RDB_FAULT_FATAL_IN_SLOT. FatalError w watku
  // komunikacyjnym, w miejscu lokalnej kompilacji kopii planu. Do 2026-09-27 wywolywal go tekst
  // `@(0,4)` (krok zerowy AGSE); od #308 odrzuca go parser, a test sciezki wyjscia nie moze zalezec
  // od tego, ktory wadliwy tekst jeszcze tu dochodzi - kazdy taki tekst jest bledem do naprawy.
  if (std::getenv("RDB_FAULT_FATAL_IN_ADHOC") != nullptr)
    FatalError("fault hook RDB_FAULT_FATAL_IN_ADHOC: fatal error in the communication thread");

  compiler localCompiler(coreInstanceCopy);
  localCompiler.setHistoryMemoryBudget(cfgHistoryMemoryMib);
  localCompiler.setDefaultRetention(cfgDefaultRetention);
  auto response = localCompiler.compile();

  // Blad wewnetrzny kompilatora (przedrostek kInternalCompilerError) to nie blad zapytania. Do
  // 2026-10 przychodzil rzutem LogicError, ktory lapal catch dyspozytora komend - klient dostawal
  // "engine error", a usluga liczyla dalej. Ta sama odpowiedz, teraz z wartosci.
  if (isInternalCompilerError(response)) return engineErrorResponse("adhoc", response);

  if (response != "OK") {
    ptRetval.put(std::string("db"), "Fail local chain compiler:" + response);
    SPDLOG_ERROR("Compile chain of adhoc failed: {}", response);
    return ptRetval;
  }

  // Pierscien dzialajacego strumienia w pamieci nie zmienia juz rozmiaru (patrz attachAdHocRule), a kompilacja
  // kopii podniosla w niej jego pojemnosc do potrzeb nowego zapytania. Wieksza liczba w kopii znaczy wiec odczyt
  // rekordow, ktorych pierscien nie ma: do 0.1.18 konczyl on serwer kodem 5 (#746). Strumien na dysku sprawdza
  // compiler::applyDiskRetention(), a historie deklaracji powieksza po imporcie syncDeclaredCapacities().
  for (const auto &planned : coreInstanceCopy) {
    if (planned.policy.first != "MEMORY" || !coreInstancePtr->exists(planned.id)) continue;
    const auto kept = coreInstancePtr->getQuery(planned.id).policy.second;
    if (planned.policy.second <= kept) continue;
    const std::string message =
        std::format("Rejected: {} '{}' keeps only {} record(s) in memory, but the query needs {}",
                    planned.isSubstrat ? "intermediate stream" : "stream", planned.id, kept, planned.policy.second);
    ptRetval.put(std::string("db"), message);
    SPDLOG_ERROR("AdHoc rejected: {}", message);
    return ptRetval;
  }

  // Horyzont osi planu z tym zapytaniem (#640). Nowy interwal moze go skrocic ponizej chwili, w
  // ktorej silnik juz jest - wtedy odmowa, zamiast bledu osi, ktory zatrzymalby caly silnik w
  // nastepnym slocie. Chwila opublikowana przez petle spoznia sie najwyzej o jeden slot
  // najszybszego interwalu (patrz AxisState), wiec warunek bierze ja z tym zapasem. Przed budowa
  // osi (running == false) liczy sie tylko to, czy podstawa w ogole istnieje.
  {
    auto intervals = coreInstanceCopy.getAvailableTimeIntervals();
    if (!intervals) return engineErrorResponse("adhoc", intervals.error().message());
    auto horizon = CRationalStreamMath::TimeLine::horizonOf(*intervals);
    if (!horizon) {
      ptRetval.put(std::string("db"), "Rejected: " + horizon.error().message());
      SPDLOG_ERROR("AdHoc rejected: {}", horizon.error().message());
      return ptRetval;
    }
    AxisState axis;
    {
      std::scoped_lock lock(core_mutex);
      axis = axis_;
    }
    if (axis.running && !horizon->admits(axis.now, axis.fastest)) {
      const std::string message = std::format(
          "Rejected: the time horizon of the plan with this query is {:.6f} s (stream '{}', interval {} s), "
          "the engine is already at {:.6f} s",
          boost::rational_cast<double>(horizon->at), coreInstanceCopy.streamOfInterval(horizon->fastest), horizon->fastest,
          boost::rational_cast<double>(axis.now));
      ptRetval.put(std::string("db"), message);
      SPDLOG_ERROR("AdHoc rejected: {}", message);
      return ptRetval;
    }
  }

  // Roszczenie nazw powolanych ad-hoc: PO lokalnej kompilacji (dopiero wtedy znane sa takze
  // wezly posrednie, ktore kompilator dolozyl do planu) i PRZED importFrom, czyli przed
  // jakakolwiek zmiana planu dzialajacego serwera. Bez tego nazwa dodana w locie zylaby
  // w drugiej instancji bez roszczenia, a rdb::StoragePaths nadpisalby jej <qryID>.desc
  // we wspolnym katalogu magazynu - ta sama fizyczna kolizja, przed ktora broni start.
  //
  // Zbior nowych nazw wyznaczamy dokladnie ta sama regula co compiler::importFrom:
  // wezly nie bedace dyrektywa, ktorych plan serwera jeszcze nie zna.
  std::vector<std::string> adHocStreams;
  for (const auto &q : coreInstanceCopy) {
    if (q.isCompilerDirective()) continue;
    if (coreInstancePtr->exists(q.id)) continue;
    adHocStreams.push_back(q.id);
  }
  // Liczony z kopii PRZED importem, wpisywany po udanym (jak wykaz D8 nizej): importFrom przenosi
  // wezly z tej kopii do zywego planu.
  const auto deviceReport = deviceTimeoutReport(coreInstanceCopy, cfgSourcesTimeout, noClockMode, adHocStreams);

  if (!adHocStreams.empty()) {
    // Drzewo dzialajacego planu nie ma juz dyrektyw, a od `:ROTATION` zalezy, czy import zachowa zastane pliki
    // nowych wynikow, czyli czy ich `.desc` musi zgadzac sie z zapytaniem (#707). importFrom() dyrektyw nie bierze.
    if (pCounterPtr) {
      query rotation;
      rotation.id       = ":ROTATION";
      rotation.filename = pCounterPtr->filename();
      coreInstanceCopy.push_back(rotation);
    }
    // Numer biezacej sesji, bo to ona zapisze archiwa nowych strumieni; w pliku licznika stoi juz nastepny (#740).
    if (const rdb::Refusal refusal = checkPlanStorage(coreInstanceCopy, activeStorageDir, adHocStreams,
                                                      pCounterPtr ? std::optional(pCounterPtr->getCount()) : std::nullopt);
        !refusal.message.empty()) {
      ptRetval.put("db", "Rejected: " + refusal.message);
      SPDLOG_ERROR("AdHoc rejected: {}", refusal.message);
      return ptRetval;
    }
    // Jak przy starcie: przestarzale `DECLARE ... FILE` tylko z --verbose serwera, na jego stderr.
    if (verboseMode)
      for (const std::string &warning : deprecatedFileWarnings(coreInstanceCopy, adHocStreams))
        std::println(std::cerr, "xretractor: warning: {}", warning);
    for (const std::string &warning : deviceTimeoutWarnings(coreInstanceCopy, cfgSourcesTimeout, adHocStreams))
      SPDLOG_ERROR("AdHoc: {}", warning);
    for (const std::string &warning : localCompiler.fieldNameWarnings())
      SPDLOG_ERROR("AdHoc: {}", warning);
  }

  // Test zmienia katalog po kontroli wstepnej, lecz przed rzeczywistym open() w
  // akcesorze. Bramka dziala raz na proces; limit zapobiega zawieszeniu serwera,
  // gdy klient testowy zostanie przerwany przed utworzeniem pliku .release.
  static bool openGateFired = false;
  if (!openGateFired && !adHocStreams.empty()) {
    const char *gate   = std::getenv("RDB_FAULT_ADHOC_OPEN_GATE");
    const char *stream = std::getenv("RDB_FAULT_ADHOC_OPEN_STREAM");
    if (gate != nullptr && stream != nullptr && std::ranges::contains(adHocStreams, std::string(stream))) {
      openGateFired = true;
      std::ofstream(std::string(gate) + ".ready").put('\n');
      const auto deadline                  = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      constexpr auto kOpenGatePollInterval = std::chrono::milliseconds{10};
      while (!std::filesystem::exists(std::string(gate) + ".release") && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(kOpenGatePollInterval);
    }
  }

  // Sciezki magazynow bierzemy z CALEGO planu po scaleniu, a nie z samych nowych wezlow:
  // claimAdditional pomija to, co juz stoi we wlasnym slocie, wiec zbior jest ten sam, a regula
  // "co jest magazynem" zostaje w jednym miejscu (planStorePaths).
  //
  // Zapamietane jest to, co roszczenie FAKTYCZNIE dopisalo: tylko to wolno zdjac z magistrali,
  // gdy import sie nie powiedzie. Nazwy i sciezki, ktore plan juz obsluguje, musza zostac.
  std::vector<std::string> claimedStreams;
  std::vector<std::string> claimedStores;
  if (busPtr != nullptr && !adHocStreams.empty()) {
    bus::ClaimResult claimed = busPtr->claimAdditional(adHocStreams, planStorePaths(coreInstanceCopy, activeStorageDir));
    switch (claimed.status) {
      case bus::ClaimStatus::Claimed:
        claimedStreams = std::move(claimed.addedStreams);
        claimedStores  = std::move(claimed.addedStores);
        break;
      case bus::ClaimStatus::Conflict: {
        const std::string owner   = claimed.ownerName.empty() ? "the unnamed instance" : "instance '" + claimed.ownerName + "'";
        const std::string message = "Rejected: stream '" + claimed.stream + "' is already served by " + owner + " (pid " +
                                    std::to_string(claimed.ownerPid) + ")";
        ptRetval.put(std::string("db"), message);
        SPDLOG_ERROR("AdHoc rejected: {}", message);
        return ptRetval;
      }
      case bus::ClaimStatus::StoreConflict: {
        const std::string owner   = claimed.ownerName.empty() ? "the unnamed instance" : "instance '" + claimed.ownerName + "'";
        const std::string message = "Rejected: storage file '" + claimed.detail + "' is already written by " + owner + " (pid " +
                                    std::to_string(claimed.ownerPid) + ")";
        ptRetval.put(std::string("db"), message);
        SPDLOG_ERROR("AdHoc rejected: {}", message);
        return ptRetval;
      }
      case bus::ClaimStatus::CounterConflict:
        // Nieosiagalne: ad-hoc nie przyjmuje :ROTATION (getAdHoc odrzuca dyrektywy wyzej),
        // wiec claimAdditional nigdy nie porownuje sciezki licznika.
        return engineErrorResponse("adhoc", "executorsm::getAdHoc: bus reported a rotation counter conflict for an adhoc query");
      case bus::ClaimStatus::ServiceConflict:
        // Nieosiagalne: tryb pracy jest wlasnoscia URUCHOMIENIA i trafia do slotu wylacznie
        // w claim(); claimAdditional dopisuje nazwy strumieni i maski trybow nie oglada.
        FatalError("executorsm::getAdHoc: bus reported a service mode conflict for an adhoc query");
        break;
      case bus::ClaimStatus::NameConflict:
        // Nieosiagalne: nazwa instancji trafia do slotu wylacznie w claim().
        FatalError("executorsm::getAdHoc: bus reported an instance name conflict for an adhoc query");
        break;
      case bus::ClaimStatus::NotReserved:
        // Nieosiagalne: ten status zwraca wylacznie activateReservedPlan().
        FatalError("executorsm::getAdHoc: bus reported a missing plan reservation for an adhoc query");
        break;
      case bus::ClaimStatus::TooLarge:
      case bus::ClaimStatus::NoFreeSlot: {
        const std::string message = "Rejected: cannot register adhoc streams on the xrdbbus bus: " + claimed.detail;
        ptRetval.put(std::string("db"), message);
        SPDLOG_ERROR("AdHoc rejected: {}", message);
        return ptRetval;
      }
      case bus::ClaimStatus::Unavailable:
        // Spojnie ze sciezka startowa: niedostepna magistrala nie zatrzymuje pracy, cena jest
        // wypisana wprost - rozlacznosc nazw nie jest wtedy egzekwowana.
        SPDLOG_WARN("xrdbbus: {}; adhoc stream name uniqueness is NOT enforced.", claimed.detail);
        break;
    }
  }

  std::vector<std::string> mergedIds;
  std::string compileChainResult;
  std::string addFailedId;
  if (cmPtr == nullptr) return engineErrorResponse("adhoc", "executorsm::getAdHoc: cmPtr is null");
  if (pProc == nullptr) return engineErrorResponse("adhoc", "executorsm::getAdHoc: pProc is null");

  // Publish the compiled tree and its runtime stream instances atomically with respect
  // to the execution loop.
  {
    std::scoped_lock scoped_lock(core_mutex);
    // Migawka planu sprzed importu. importFrom() i compile() pisza po ZYWYM planie, a porazka
    // kompilacji albo rejestracji w modelu zostawiala w nim wezly bez instancji: nastepny slot
    // konczyl wtedy proces na refreshStreamHandles(). Kazda porazka ponizej przywraca plan
    // w calosci, razem z numerem rewizji - ksztalt wraca ten sam, wiec tablica uchwytow modelu
    // pozostaje zgodna. Modelu nie trzeba wycofywac, bo addQueriesToModel() wpisuje wszystko
    // albo nic. Nie wraca jedynie pojemnosc deklaracji powiekszona przez
    // syncDeclaredCapacities(): wieksza historia niczego w wyniku nie zmienia.
    //
    // Razem z planem wraca roszczenie na magistrali: nazwa, ktorej plan nie zawiera, bylaby
    // inaczej ogloszona jako strumien tej instancji az do jej konca.
    qTree planBefore = *coreInstancePtr;
    // Statusy rdzenia wracaja zwykla droga wycofania. Wyjatki bibliotek/alloc w trybie
    // diagnostycznym OFF nadal musza odtworzyc plan i oddac roszczenia magistrali.
    try {
      mergedIds          = cmPtr->importFrom(coreInstanceCopy);
      compileChainResult = cmPtr->compile();
      if (compileChainResult == "OK") {
        pProc->syncDeclaredCapacities();
        // Hak testu it_adhoc_register_rollback, ta sama droga co RDB_FAULT_SHOW. Porazka PO
        // imporcie do zywego planu: status z addQueriesToModel (pozny blad open() magazynu,
        // wymuszany bramka RDB_FAULT_ADHOC_OPEN_GATE) albo ten hak, ktory podaje status bez
        // dotykania modelu. Raz na proces, zeby test mogl po nim powtorzyc to samo zapytanie i
        // sprawdzic, ze plan je przyjmuje. Wartosc "throw" rzuca zamiast tego wyjatek - droga
        // catch (...) ponizej (it_adhoc_register_rollback-throw).
        static bool registerFaultFired = false;
        if (const char *fault = std::getenv("RDB_FAULT_ADHOC_REGISTER"); !registerFaultFired && fault != nullptr) {
          registerFaultFired = true;
          if (std::string_view(fault) == "throw")
            throw std::runtime_error("RDB_FAULT_ADHOC_REGISTER: wstrzykniety wyjatek rejestracji ad-hoc w modelu");
          addFailedId = "RDB_FAULT_ADHOC_REGISTER: wstrzyknieta awaria rejestracji ad-hoc w modelu";
        } else {
          // Dopiero tu: kazda odmowa powyzej musi zostawic zastane pliki strumienia bez zmian (#707).
          const auto cleared = dropStaleAdHocArtifacts(*coreInstancePtr, activeStorageDir, mergedIds, pCounterPtr.get());
          addFailedId        = cleared ? pProc->addQueriesToModel(mergedIds) : cleared.error().message();
        }
      }
    } catch (...) {
      *coreInstancePtr = std::move(planBefore);
      if (busPtr != nullptr) busPtr->releaseAdditional(claimedStreams, claimedStores);
      throw;
    }
    if (compileChainResult != "OK" || !addFailedId.empty()) {
      *coreInstancePtr = std::move(planBefore);
      if (busPtr != nullptr) busPtr->releaseAdditional(claimedStreams, claimedStores);
    } else if (!mergedIds.empty())
      adHocPlanRevision.fetch_add(1, std::memory_order_release);
  }

  if (compileChainResult != "OK") {
    ptRetval.put(std::string("db"), "Compile chain failed:" + compileChainResult);
    SPDLOG_ERROR("Compile chain failed: {}", compileChainResult);
    return ptRetval;
  }

  if (!addFailedId.empty()) {
    ptRetval.put(std::string("db"), "Rejected: " + addFailedId);
    SPDLOG_ERROR("AdHoc rejected after import: {}", addFailedId);
    return ptRetval;
  }

  for (const auto &id : mergedIds)
    processedLines.emplace_back(id, adHocQuery);

  // Wykaz D8 dla strumieni, ktore wlasnie doszly - tylko do dziennika, jak przy `--reset`. Z kopii
  // planu (localCompiler), a nie z zywego: ten po zwolnieniu core_mutex nalezy do petli przetwarzania.
  // Poziom ERROR, bo Release wycina z dziennika wszystko ponizej (CMakeLists.txt), a ten raport ma byc
  // widoczny w produkcji; to jedna linia na zmiane planu, wiec polityki oszczedzania karty nie narusza.
  for (const auto &[stream, reason] : localCompiler.unboundedDiskStreams())
    if (std::ranges::contains(mergedIds, stream))
      SPDLOG_ERROR("AdHoc stream {} grows without bound on disk ({})", stream, reason);
  // Termin DEVICE dolaczonego w locie (#347), ten sam poziom i ten sam powod co wyzej.
  for (const std::string &line : deviceReport)
    SPDLOG_ERROR("AdHoc {}", line);

  ptRetval.put(std::string("db"), "OK");
  return ptRetval;
}
