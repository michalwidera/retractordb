#include "dataModel.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>  // unique_ptr
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <variant>

#include <fmt/format.h>
#include <spdlog/spdlog.h>
#include <boost/lexical_cast.hpp>

#include "CRSMath.hpp"
#include "executorsmState.hpp"
#include "persistentCounter.hpp"
#include "rdb/convertTypes.hpp"
#include "rdb/error.hpp"
#include "rdb/probe.hpp"
#include "rdb/rationalFormat.hpp"
#include "rdb/storageRotation.hpp"
#include "SOperations.hpp"

namespace {

// Tokeny programu czytane w miejscu - bez kopii listy do wektora w kazdym takcie.
const token &programArg(const query &qry, const int i) { return *std::next(qry.lProgram.begin(), i); }

// Nazwa zrodla przez referencje do napisu w tokenie, a nie przez getStr_(), ktore zwraca kopie:
// nazwy substratow (STREAM_AGSE_1_25_mlii) nie mieszcza sie w SSO, wiec kazde uzycie bylo alokacja.
const std::string &programNameArg(const query &qry, const int i) { return std::get<std::string>(programArg(qry, i).getVT()); }

// Sam strerror(EMFILE) nie mowi, ktory limit zabraklo ani ze winna jest szerokosc planu: model trzyma
// ok. 2 deskryptory na strumien magazynowany, a domyslny miekki limit macOS to 256.
std::string openFilesHint(const std::size_t streams) {
  struct rlimit limit{};
  if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) return {};
  const auto text = [](const rlim_t value) { return value == RLIM_INFINITY ? std::string("unlimited") : std::to_string(value); };
  return fmt::format(
      " - open-files limit RLIMIT_NOFILE is {} (hard {}), the plan has {} streams and the model keeps about 2 "
      "descriptors per stored stream; raise the limit (ulimit -n)",
      text(limit.rlim_cur), text(limit.rlim_max), streams);
}

// Indeks logiczny rekordu to jego pozycja w magazynie plus baza policzona dla strumienia PUSTEGO, a pozycje
// magazyn liczy od rekordow zastanych w pliku. Z niepustym magazynem kazde siegniecie w historie zrodla
// trafialoby poza nia i dawalo NULL bez zadnego bledu (#707). Zastane pliki sprzata wolajacy
// (dropStalePlanArtifacts, dropStaleAdHocArtifacts); droga, ktora to pominie, ma odmowic, a nie liczyc.
std::string keptRecordsRefusal(const query &qry, const streamInstance &runtime) {
  if (qry.isDeclaration()) return {};
  const auto records = runtime.outputPayload->getRecordsCount();
  if (records == 0) return {};
  return fmt::format(
      "stream '{}': its store already holds {} record(s) of an earlier session; remove the stream's files to "
      "start it afresh",
      qry.id, records);
}

// Liczba slotow interwalu, ktore minely do chwili now wlacznie. Iloczyny w __int128, jak w CRationalStreamMath::slotsAt().
std::int64_t slotsElapsed(const boost::rational<std::int64_t> &now, const boost::rational<int> &interval) {
  return static_cast<std::int64_t>((__int128{now.numerator()} * interval.denominator()) /
                                   (__int128{now.denominator()} * interval.numerator()));
}

// Czy warunek zachodzi dla kazdego rekordu, od ktorego zalezy rekord logicalIndex zapytania:
//   holds(zrodlo, indeks, readNow).
// readNow == false dotyczy tylko `#`: rekord przeplotu pochodzi z jednej skladowej, a wywolanie podaje najblizszy
// rekord drugiej, potrzebny ktoremus z nastepnych rekordow wyniku. Wszystkie odwzorowania sa niemalejace, wiec
// najnizszy podany indeks zrodla ogranicza z dolu takze odczyty kazdego nastepnego rekordu.
template <typename Condition>
bool allInputs(qTree &plan, const query &qry, const int logicalIndex, Condition holds) {
  if (qry.lProgram.empty()) return true;

  const auto &operation = qry.lProgram.back();
  const auto cmd        = operation.getCommandID();

  bool available = false;
  switch (cmd) {
    case PUSH_STREAM:
      available = holds(std::get<std::string>(operation.getVT()), logicalIndex, true);
      break;
    case STREAM_TIMEMOVE:
      available = holds(programNameArg(qry, 0), logicalIndex - std::get<int>(operation.getVT()), true);
      break;
    case STREAM_DEHASH_MOD:
      available = holds(programNameArg(qry, 0), Mod(programArg(qry, 1).getRI(), qry.rInterval, logicalIndex), true);
      break;
    case STREAM_DEHASH_DIV:
      available = holds(programNameArg(qry, 0), Div(qry.rInterval, programArg(qry, 1).getRI(), logicalIndex), true);
      break;
    case STREAM_SUM:
    case STREAM_AVG:
    case STREAM_MIN:
    case STREAM_MAX:
      available = holds(programNameArg(qry, 0), logicalIndex, true);
      break;
    case STREAM_SUBTRACT:
      available = holds(programNameArg(qry, 0),
                        Subtract(plan.getQuery(programNameArg(qry, 0)).rInterval, operation.getRI(), logicalIndex), true);
      break;
    case STREAM_ADD:
      available =
          holds(programNameArg(qry, 0), Add(qry.rInterval, plan.getQuery(programNameArg(qry, 0)).rInterval, logicalIndex),
                true) &&
          holds(programNameArg(qry, 1), Add(qry.rInterval, plan.getQuery(programNameArg(qry, 1)).rInterval, logicalIndex), true);
      break;
    case STREAM_AGSE: {
      const auto &source        = programNameArg(qry, 0);
      const auto [step, length] = std::get<std::pair<int, int>>(operation.getVT());
      const int sourceWidth     = plan.getQuery(source).descriptorStorage().flatElementCount();
      const int lengthAbs       = length < 0 ? -length : length;
      // Pozycja splaszczona w int64 - patrz floorDiv. Iloraz jest indeksem rekordu zrodla i zostaje
      // w int64: dla step > F rosnie szybciej niz logicalIndex i moze wyjsc poza int (#636).
      const std::int64_t newestPosition = static_cast<std::int64_t>(logicalIndex) * step;
      const std::int64_t firstRecord    = floorDiv(newestPosition - (lengthAbs - 1), sourceWidth);
      const std::int64_t lastRecord     = floorDiv(newestPosition, sourceWidth);
      available                         = holds(source, firstRecord, true) && holds(source, lastRecord, true);
    } break;
    case STREAM_HASH: {
      int forwardIndex      = 0;
      const auto &first     = programNameArg(qry, 0);
      const auto &second    = programNameArg(qry, 1);
      const bool takeSecond = Hash(plan.getQuery(first).rInterval, plan.getQuery(second).rInterval, logicalIndex, forwardIndex);
      // Sposrod logicalIndex poprzednich rekordow przeplotu forwardIndex pochodzi z wybranej skladowej, a reszta z drugiej.
      available = holds(takeSecond ? second : first, forwardIndex, true) &&
                  holds(takeSecond ? first : second, logicalIndex - forwardIndex, false);
    } break;
    default:
      rdb::fatal(fmt::format("dataModel::allInputs: undefined command_id {}", static_cast<int>(cmd)));
  }

  if (!available) return false;
  return std::ranges::all_of(qry.windowGroups, [&](const auto &group) {
    return holds(group.source, logicalIndex - group.width + 1, true) && holds(group.source, logicalIndex, true);
  });
}

}  // namespace

// ctest -R '^ut-dataModel' -V

std::mutex core_mutex;

dataModel::dataModel(qTree &coreInstance, rdb::MemoryStore *memory) : coreInstance_(coreInstance), memory_(memory) {}

rdb::Result<std::unique_ptr<dataModel>> dataModel::create(qTree &coreInstance, rdb::MemoryStore *memory) {
  //
  // Special parameters support in query set
  // fetch all ':*' - and remove them from coreInstance
  //

  // Wolajacy (executorsm, Engine::compile) odrzucaja pusty plan wczesniej - tu to niezmiennik.
  RDB_ASSERT(!coreInstance.empty(), "dataModel: coreInstance is empty - no queries to process");
  std::unique_ptr<dataModel> self(new dataModel(coreInstance, memory));

  for (const auto &it : coreInstance)
    if (it.isCompilerDirective()) {
      self->directive_[it.id] = it.filename;
      if (self->directive_[it.id].empty()) {
        RDB_ASSERT(!self->directive_[it.id].empty(), "dataModel: compiler directive '{}' has empty value", it.id);
      }
    }

  // Zmienne VAR (#531) zaczynaja od wartosci z deklaracji przy kazdym wczytaniu planu (D6): nowy plan,
  // `--reset` i przeladowanie buduja nowy dataModel, wiec stan poprzedniego planu tu nie dochodzi.
  for (const auto &variable : coreInstance.variables)
    self->variables_.push_back(variable.initial);
  self->pendingWrites_.resize(self->variables_.size());

  auto removed = std::ranges::remove_if(coreInstance,  //
                                        [](const query &qry) { return qry.isCompilerDirective(); });
  coreInstance.erase(removed.begin(), removed.end());

  for (auto &qry : coreInstance) {
    auto runtime = streamInstance::create(coreInstance, qry, self->directive_[":STORAGE"], memory);
    if (!runtime) {
      std::string message = "dataModel: stream '" + qry.id + "': " + runtime.error().message();
      if (runtime.error().err() == EMFILE) message += openFilesHint(coreInstance.size());
      return rdb::fail(rdb::Error(runtime.error().code(), message, runtime.error().err()));
    }
    if (std::string refusal = keptRecordsRefusal(qry, **runtime); !refusal.empty())
      return rdb::fail(rdb::Errc::IO, "dataModel: " + refusal, EEXIST);
    (*runtime)->logicalIndexBase = qry.logicalOrigin;
    self->qSet.emplace(qry.id, std::move(*runtime));
  }
  for (auto const &[key, val] : self->qSet)
    val->outputPayload->setDisposable(coreInstance[key].isDisposable);
  return self;
}

// Magazyny archiwizuja sie w swoich destruktorach, kazdy osobno. Start wybral numer wolny dla calego planu
// (dropStalePlanArtifacts), ale plik o nazwie archiwum mogl powstac w trakcie sesji albo nalezec do strumienia ad hoc.
// Decyzja zapada tu, przed pierwszym z nich: dane pod innym numerem niz ich indeks nie dalyby sie razem otworzyc (#740).
dataModel::~dataModel() {
  if (!pCounterPtr) return;
  std::vector<std::string> files;
  for (const auto &[id, runtime] : qSet)
    std::ranges::move(runtime->outputPayload->rotatedFiles(), std::back_inserter(files));

  const int session = pCounterPtr->getCount();
  const auto number = PersistentCounter::freeArchiveNumber(files, session, pCounterPtr->filename());
  if (number && *number == session) return;
  if (number)
    SPDLOG_ERROR("Rotation number {} is already used by an existing archive, which is kept; this session is archived as .old{}",
                 session, *number);
  else
    SPDLOG_ERROR(
        "Rotation number {} is already used by an existing archive and no other can be reserved: {}; the files of this "
        "session keep their names and the next start archives them",
        session, number.error().message());
  for (const auto &[id, runtime] : qSet)
    runtime->outputPayload->setRotationNumber(number ? *number : rdb::kLiveFile);
}

std::string dataModel::addQueriesToModel(const std::vector<std::string> &ids) {
  // Trzy przebiegi, zeby porazka nie zostawila modelu w polowie: sprawdzenie kazdej nazwy,
  // budowa kazdej instancji i dopiero na koncu wpis do qSet. Blad otwarcia magazynu
  // wraca jako status, zanim cokolwiek zostanie wpisane do qSet.
  std::vector<query *> nodes;
  nodes.reserve(ids.size());
  for (const auto &id : ids) {
    if (qSet.contains(id)) {
      SPDLOG_ERROR("dataModel::addQueriesToModel: Query with id '{}' already exists in dataModel", id);
      return id;
    }
    auto it = std::ranges::find_if(coreInstance_, [&](const auto &qry) { return qry.id == id; });
    if (it == coreInstance_.end()) {
      SPDLOG_ERROR("dataModel::addQueriesToModel: Query with id '{}' not found in coreInstance", id);
      return id;
    }
    nodes.push_back(&*it);
  }

  std::vector<std::unique_ptr<streamInstance>> built;
  built.reserve(nodes.size());
  for (query *node : nodes) {
    auto created = streamInstance::create(coreInstance_, *node, directive_[":STORAGE"], memory_);
    if (!created) return "stream '" + node->id + "': " + created.error().message();
    if (std::string refusal = keptRecordsRefusal(*node, **created); !refusal.empty()) return refusal;
    auto runtime = std::move(*created);
    runtime->outputPayload->setDisposable(node->isDisposable);
    // SELECT dodany do działającego planu nie zaczyna w historycznym origin całego systemu.
    // Jego bazę wyznaczy dokładny pierwszy slot, w którym runtime zobaczy tę instancję.
    if (!node->isDeclaration()) runtime->logicalIndexBase.reset();
    built.push_back(std::move(runtime));
  }

  for (std::size_t i = 0; i < nodes.size(); ++i)
    qSet.emplace(nodes[i]->id, std::move(built[i]));
  return {};
}

void dataModel::syncDeclaredCapacities() {
  for (auto &[id, runtime] : qSet) {
    if (!runtime->outputPayload->isDeclared()) continue;
    const auto required = coreInstance_.maxCapacity.find(id);
    if (required == coreInstance_.maxCapacity.end()) continue;
    const auto capacity = std::max(static_cast<size_t>(required->second), runtime->outputPayload->historyCapacity());
    runtime->outputPayload->setCapacity(static_cast<int>(capacity));
  }
}

rdb::Result<std::unique_ptr<rdb::payload>::pointer> dataModel::getPayload(const std::string &instance,  //
                                                                          const int revOffset) {
  // This gePayload is called by constructInputPayload algebraic functions
  // that need to access different streams from qSet
  // this also need to release HOLD state if set for each stream before read
  auto &out = *(streamRuntime(instance).outputPayload);
  out.releaseOnHold();

  if (!out.isDeclared()) {
    RDB_TRY(out.revRead(revOffset));  // status bez znaczenia - brak rekordu to payload all-null; blad nie
  }
  return out.getPayload();
}

rdb::Result<const rdb::payload *> dataModel::fetchForward(const std::string &instance, const std::int64_t forwardIndex) {
  auto &runtime = streamRuntime(instance);
  auto &out     = *(runtime.outputPayload);
  out.releaseOnHold();

  // Konwersja indeksu postępującego na offset wsteczny względem bieżącej
  // liczby rekordów źródła - uniezależnia odczyt od kadencji prefetch
  // źródeł deklarowanych i od siatki slotów.
  //
  // forwardIndex jest indeksem LOGICZNYM (walutą wszystkich odwzorowań z SOperations.hpp).
  // Strumień nie ma rekordów o indeksach mniejszych od swojej runtime'owej bazy logicznej,
  // więc rekord o indeksie równym bazie jest fizycznie rekordem 0 w buforze. To jedyne miejsce,
  // w którym ta różnica jest przeliczana - dzięki temu ADD, SUBTRACT, HASH i rozplot dostają
  // poprawkę raz, a nie każdy z osobna.
  //
  // Indeks w int64: mapy odczytu moga wskazac rekord za granica int (SOperations.hpp, #636), a taki
  // rekord jest po prostu niedostepny.
  const auto count        = static_cast<std::int64_t>(out.getRecordsCount());
  const auto &logicalBase = runtime.logicalIndexBase;
  RDB_ASSERT(logicalBase.has_value(), "dataModel::fetchForward: logical index base not initialized for '{}'", instance);
  const std::int64_t physical = forwardIndex - *logicalBase;
  const std::int64_t rev      = count - 1 - physical;

  const bool outOfRange = physical < 0 || rev < 0 ||  //
                          (out.isDeclared() && std::cmp_greater_equal(rev, out.historySize()));
  if (outOfRange) {
    // Rekord niedostępny (przyszłość na osi czasu źródła, przed początkiem logicznym
    // albo poza historią bufora) - rekord all-null; o jego losie decyduje ścieżka zapisu.
    // Poziom ERROR, choć proces nie ginie: defekt D1 (K24) przeżył niezauważony właśnie
    // dlatego, że komunikat o rekordzie niedostępnym szedł na WARN, a Release kompiluje WARN
    // na wylot.
    SPDLOG_ERROR("fetchForward {}: record {} not available (count={}, base={})", instance, forwardIndex, count, *logicalBase);
    auto &nullRecord = runtime.unavailableRecord;
    if (!nullRecord.has_value()) {
      nullRecord.emplace(out.descriptor);
      nullRecord->setNullBitset(std::vector<bool>(out.descriptor.size(), true));
    }
    return &*nullRecord;
  }

  if (out.isDeclared()) return &out.history(static_cast<size_t>(rev));

  // Zakres sprawdzony wyzej (outOfRange), wiec rekord istnieje - status bez znaczenia, blad nie.
  RDB_TRY(out.revRead(static_cast<size_t>(rev)));
  return out.getPayload();
}

rdb::Result<> dataModel::bootstrapDeclaration(const query &qry) {
  auto &output = *streamRuntime(qry.id).outputPayload;
  RDB_ASSERT(output.bufferState == rdb::sourceState::empty, "dataModel::bootstrapDeclaration: stream '{}' not in empty state",
             qry.id);
  output.bufferState = rdb::sourceState::flux;
  RDB_TRY(output.revRead(0));
  output.fire();
  RDB_ASSERT(output.bufferState == rdb::sourceState::armed,
             "dataModel::bootstrapDeclaration: stream '{}' not armed after fire()", qry.id);
  return {};
}

bool dataModel::forwardRecordAvailable(const std::string &instance, const std::int64_t forwardIndex) const {
  // Jedyne wyszukanie w qSet omijajace streamRuntime(): predykat jest const, a streamRuntime()
  // nie. Galaz `false` dla nazwy spoza modelu jest przy tym nieosiagalna. Pytanie pada wylacznie
  // z processRows, ktory na wejsciu przepuszcza kazdy wezel planu przez refreshStreamHandles(),
  // czyli przez streamRuntime(), a brak wpisu jest tam zlamanym niezmiennikiem.
  const auto found = qSet.find(instance);
  if (found == qSet.end()) return false;

  const auto &logicalIndexBase = found->second->logicalIndexBase;
  if (!logicalIndexBase.has_value()) return false;

  const auto &output          = *found->second->outputPayload;
  const auto count            = static_cast<std::int64_t>(output.getRecordsCount());
  const std::int64_t physical = forwardIndex - logicalIndexBase.value();
  if (physical < 0 || physical >= count) return false;
  if (!output.isDeclared()) return true;

  const std::int64_t reverseIndex = count - 1 - physical;
  return reverseIndex >= 0 && std::cmp_less(reverseIndex, output.historySize());
}

bool dataModel::recordsWillFollow(const std::string &instance, const std::int64_t firstIndex,
                                  const boost::rational<std::int64_t> &now) {
  // Jedno przejscie planu od konca z najnizszym potrzebnym indeksem kazdego strumienia: konsument stoi w planie za
  // producentem, wiec gdy petla dochodzi do wezla, zna juz potrzeby wszystkich jego konsumentow. Rekurencja po
  // zrodlach liczylaby wspolne podwyrazenia i lancuchy `@` wykladniczo wiele razy.
  std::map<std::string, std::int64_t> needed{{instance, firstIndex}};
  for (std::size_t position = coreInstance_.size(); position-- > 0;) {
    const query &producer = coreInstance_.at(position);
    const auto found      = needed.find(producer.id);
    if (found == needed.end()) continue;
    const std::int64_t index = found->second;
    const auto &runtime      = handleAt(position, producer);

    if (const auto &logicalBase = runtime.logicalIndexBase; logicalBase.has_value()) {
      // Strumien juz dziala: brakuje rekordow sprzed jego poczatku i tych, ktorych historia deklaracji nie ma -
      // powiekszenie historii przy dolaczeniu (syncDeclaredCapacities) nie przywraca starszych rekordow.
      const auto &output = *runtime.outputPayload;
      const auto dropped = output.isDeclared() ? static_cast<std::int64_t>(output.getRecordsCount()) -
                                                     static_cast<std::int64_t>(output.historySize())
                                               : 0;
      if (index < *logicalBase + dropped) return false;
      continue;
    }

    // Strumien jeszcze nie ruszyl. Rekord n powstaje w slocie n + 1 + ogon, wiec rekord, ktorego slot juz minal,
    // nie powstanie. Indeks ponad INT_MAX lezy za horyzontem osi (TimeLine).
    if (index > std::numeric_limits<int>::max()) return false;
    if (index + 1 + producer.startupLatency <= slotsElapsed(now, producer.rInterval)) return false;
    if (producer.isDeclaration()) continue;
    if (index < producer.logicalOrigin) return false;
    allInputs(coreInstance_, producer, static_cast<int>(index),
              [&needed](const std::string &source, const std::int64_t sourceIndex, bool) {
                const auto [entry, added] = needed.try_emplace(source, sourceIndex);
                if (!added) entry->second = std::min(entry->second, sourceIndex);
                return true;
              });
  }
  return true;
}

bool dataModel::queryInputsAvailable(const query &qry, const int logicalIndex, const boost::rational<std::int64_t> &now) {
  return allInputs(coreInstance_, qry, logicalIndex,
                   [this, &now](const std::string &source, const std::int64_t forwardIndex, const bool readNow) {
                     return readNow ? forwardRecordAvailable(source, forwardIndex)
                                    : recordsWillFollow(source, forwardIndex, now);
                   });
}

rdb::Result<> dataModel::advanceDeclaration(const query &qry, rdb::storage &output) {
  output.bufferState = rdb::sourceState::flux;  // Unlock data sources - enable physical read from source
  RDB_TRY(output.revRead(0));                   // Declarations need to process in separate&first
  output.fire();                                // chamber_ -> outputPayload
  if (output.bufferState != rdb::sourceState::armed) {
    rdb::fatal(fmt::format("dataModel::processRows: stream '{}' not armed after processing", qry.id));
  }
  return {};
}

rdb::Result<> dataModel::processZeroStep() {
  std::scoped_lock scoped_lock(core_mutex);
  // DEVICE (#347) i HOST (#718) nie maja kroku zerowego: ich rekord jest czytany na poczatku slotu,
  // ktory go konsumuje, a nie slot wczesniej. Pierwszy rekord wnosi pierwszy nalezny slot w processRows.
  //
  // Zrodlo dolaczone ad-hoc PRZED tym krokiem (model jest juz opublikowany dla komend) nie ma
  // bazy logicznej, a po uzbrojeniu tutaj nie dostaloby jej w pierwszym naleznym slocie, bo ten
  // ustawia ja tylko zrodlu pustemu (#574). Os logiczna jeszcze nie ruszyla, wiec takie zrodlo
  // nalezy do planu poczatkowego epoki i dostaje te sama baze co w dataModel::create.
  for (const auto &q : coreInstance_)
    if (q.isDeclaration() && !readAtSlotStart(q.kind)) {
      auto &logicalBase = streamRuntime(q.id).logicalIndexBase;
      if (!logicalBase.has_value()) logicalBase = q.logicalOrigin;
      RDB_TRY(bootstrapDeclaration(q));
    }
  return {};
}

rdb::Result<> dataModel::processRows(std::span<const char> dueMask, const boost::rational<std::int64_t> &currentTimeSlot) {
  std::scoped_lock scoped_lock(core_mutex);

  // Maska jest pozycyjna, wiec rozjazd dlugosci znaczy, ze opisuje INNY uklad planu niz ten,
  // ktory zaraz policzymy - i policzylaby sie wtedy cicho czesc planu przesunieta o rozne wezly.
  // Maske buduja wolajacy (executorsm, Engine::step) z tego samego drzewa - rozjazd to niezmiennik.
  RDB_ASSERT(dueMask.size() == coreInstance_.size(), "dataModel::processRows: due mask has {} entries, plan has {}",
             dueMask.size(), coreInstance_.size());

  // Tablica uchwytow rownolegla do planu. Odswiezenie to porownanie dwoch liczb, dopoki plan
  // stoi w miejscu; przebudowa kosztuje tyle, ile kosztowal JEDEN takt przed ta zmiana.
  refreshStreamHandles();

  // Zapisy SET slotu przerwanego bledem nie przechodza do tego slotu (#531, D1). Plan bez VAR ma
  // pusty bufor.
  std::ranges::fill(pendingWrites_, std::nullopt);

  // Hak testu it_fatal_exit_path, ta sama droga co RDB_FAULT_PLAN_SWAP_DELAY. rdb::fatal()
  // w srodku slotu pada pod core_mutex i pod plan_epoch_mutex (bierze go executorsm::run),
  // a po W3 z 2026-09-14 zadne znane RQL nie prowadzi juz do niego w wykonaniu. Uspienie
  // przed bledem otwiera okno na komende klienta, ktora stanie na blokadzie epoki. Znacznik na
  // stderr mowi testowi, ze blokady sa juz wziete, wiec okna nie trzeba trafiac zegarem.
  //
  // To jest droga ZLAMANEGO NIEZMIENNIKA: rdb::fatal() z handlerem demona (fatalError.hpp) -
  // zatrzask fatalErrorRaised i std::exit, wiec sciezki 3 i 4 testu it_fatal_exit_path badaja
  // zachowanie std::exit w slocie -- atexit, try_to_lock w cleanup(), niedolaczanie watku
  // biezacego. Kazdy RDB_ASSERT w rdzeniu konczy sie dokladnie ta droga.
  //
  // Koszt: dwa getenv() na kazdy slot w kazdym buildzie.
  if (const char *delayMs = std::getenv("RDB_FAULT_FATAL_IN_SLOT"); delayMs != nullptr) {
    std::cerr << "RDB_FAULT_FATAL_IN_SLOT: slot locked" << '\n';
    std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(delayMs)));
    rdb::fatal("fault hook RDB_FAULT_FATAL_IN_SLOT: fatal error inside a processing slot");
  }

  // Blizniak powyzszego haka dla drogi BLEDU-WARTOSCI - tej, ktora wraca blad odczytu, zapisu albo
  // ewaluacji: Result z tej funkcji, zwolnienie core_mutex przy powrocie, plan_epoch_mutex
  // wziety przez executorsm::run na czas slotu, destruktor EpochPublication i zatrzymanie demona
  // w executorsm::run. Hak istnieje, bo zadne znane RQL nie doprowadza dzis do bledu w slocie -
  // bez niego ta droga bylaby testowana wylacznie na przypadku, ktory dziala zawsze.
  if (const char *delayMs = std::getenv("RDB_FAULT_ERROR_IN_SLOT"); delayMs != nullptr) {
    std::cerr << "RDB_FAULT_ERROR_IN_SLOT: slot locked" << '\n';
    std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(delayMs)));
    return rdb::fail(rdb::Errc::Logic, "fault hook RDB_FAULT_ERROR_IN_SLOT: engine error inside a processing slot");
  }
  // Hak testu it_env_error_exit (#472), ta sama droga: blad srodowiska (K4) w slocie konczy proces
  // kodem EIO bez zatrzasku. Zadne RQL nie wywoluje awarii nosnika na zawolanie, a uprawnienia
  // katalogu nie zatrzymuja roota w kontenerze CI.
  if (std::getenv("RDB_FAULT_ENV_IN_SLOT") != nullptr)
    return rdb::fail(rdb::Errc::IO, "fault hook RDB_FAULT_ENV_IN_SLOT: environment failure inside a processing slot", EIO);

  // Zrodlo dolaczone ad-hoc nie uczestniczylo w kroku zerowym. Uzbrajamy je
  // przed konsumentami pierwszego naleznego slotu. Koncowa faza deklaracji
  // pobierze wtedy rekord dla nastepnego slotu, tak jak po zwyklym kroku zerowym.
  //
  // DEVICE (#347) przechodzi tedy w KAZDYM naleznym slocie, a koncowa faza go pomija: jego rekord
  // zebrala faza DEVICE przed blokadami (rdb::awaitRecords), a tutaj trafia do modelu przed
  // konsumentami slotu, ktory go konsumuje. Pierwszy nalezny slot ustawia baze ta sama droga co
  // zrodlo ad-hoc, wiec rekord k ma ten sam indeks logiczny co rekord k BINFILE czytanego
  // z wyprzedzeniem - model ogona i tak uznaje go za okreslony dopiero w chwili (k+1)*interwal. HOST tak samo (#718).
  for (std::size_t position = 0; position < dueMask.size(); ++position) {
    if (dueMask[position] == 0) continue;
    const query &q = coreInstance_.at(position);
    if (!q.isDeclaration()) continue;
    auto &runtime = handleAt(position, q);
    if (runtime.outputPayload->bufferState != rdb::sourceState::empty) {
      if (readAtSlotStart(q.kind)) RDB_TRY(advanceDeclaration(q, *runtime.outputPayload));
      continue;
    }

    // Liczba slotow interwalu liczona dokladnie (#640); horyzont osi trzyma ja w int.
    const auto slotNumber = CRationalStreamMath::slotsAt(currentTimeSlot, q.rInterval);
    RDB_ASSERT(slotNumber.has_value() && *slotNumber <= std::numeric_limits<int>::max(),
               "dataModel::processRows: current slot {} is not aligned with interval {} for declaration '{}'", currentTimeSlot,
               q.rInterval, q.id);
    runtime.logicalIndexBase = static_cast<int>(*slotNumber - 1);
    RDB_TRY(bootstrapDeclaration(q));
  }

  // first - process all non-declaration queries
  for (std::size_t position = 0; position < dueMask.size(); ++position) {
    if (dueMask[position] == 0) continue;  // Drop off rows that not computed now
    const query &q = coreInstance_.at(position);
    if (q.isDeclaration()) continue;  // Declarations already processed

    // Ogon strumienia: w tych slotach wynik nie jest jeszcze zdefiniowany, więc strumień NIE emituje
    // rekordu - ani zerowego, ani all-null. NULL jest wartością pochłaniającą (dane oczekiwane a
    // nieobecne, wynik nieistniejący w zbiorze wartości), nigdy rezerwacją miejsca na dane. Długość
    // ogona jest zadeklarowana w planie (query::startupLatency) i raportowana jako 'tail'.
    //
    // Origin dokłada do bramki własny człon o innej naturze: ogon mówi „ten rekord jeszcze nie jest
    // gotowy", origin mówi „tego rekordu nie ma". Pierwszy wyemitowany rekord nosi indeks logiczny
    // równy origin, więc slotów milczenia jest origin + ogon.
    const auto silentSlots = static_cast<size_t>(std::max(q.startupLatency, 0) + std::max(q.logicalOrigin, 0));

    // Uchwyt po POZYCJI, bez ani jednego wyszukania po nazwie w takcie. Referencja idzie dalej
    // do constructInputPayload i computeWindowAggregates, zeby nie szukaly tej samej instancji
    // po raz drugi i trzeci. Kontrola, ze uchwyt opisuje wlasnie ten wezel, siedzi w handleAt()
    // i w Debug czerwieni sie na przeterminowanej tablicy.
    auto &runtime = handleAt(position, q);
    if (!runtime.logicalIndexBase.has_value()) {
      // Instancja ad hoc dołącza do już biegnącej osi. W jej pierwszym należnym slocie T
      // indeks rekordu wynika z definicji chwili emisji:
      //   T = (n + 1 + W) * Delta  =>  n = T/Delta - 1 - W.
      // Nie wolno zaczynać ponownie od query::logicalOrigin, bo fizyczny rekord 0 niósłby
      // wtedy bieżącą wartość oznaczoną historycznym indeksem.
      const auto slotNumber = CRationalStreamMath::slotsAt(currentTimeSlot, q.rInterval);
      RDB_ASSERT(slotNumber.has_value() && *slotNumber <= std::numeric_limits<int>::max(),
                 "dataModel::processRows: current slot {} is not aligned with interval {} for '{}'", currentTimeSlot,
                 q.rInterval, q.id);
      const int firstLogicalIndex = static_cast<int>(*slotNumber - 1 - q.startupLatency);
      if (firstLogicalIndex < q.logicalOrigin || !queryInputsAvailable(q, firstLogicalIndex, currentTimeSlot)) continue;

      runtime.logicalIndexBase = firstLogicalIndex;
      // Bieżąca oś przeszła już origin i ogon. Ustawienie licznika na granicy
      // pozwala temu samemu wywołaniu wyemitować pierwszy rekord ad hoc.
      runtime.elapsedSlots = silentSlots;
    }
    if (runtime.elapsedSlots++ < silentSlots) continue;

    RDB_TRY(constructInputPayload(q, runtime));    // That will create 'from' clause data set
    RDB_TRY(computeWindowAggregates(q, runtime));  // That will reduce record windows read from the source history
    RDB_TRY(runtime.constructOutputPayload(q.lSchema, &variables_));  // That will create all fields from 'select' clause/list
    RDB_TRY_ASSIGN(const auto written, runtime.outputPayload->write());
    RDB_ASSERT(written == rdb::WriteStatus::Ok, "dataModel::processRows: stream '{}' refused the write of its output record",
               q.id);                                                           // That will store data from 'select' clause/list
    RDB_TRY(runtime.constructRulesAndUpdate(q, &variables_, &pendingWrites_));  // That will process all rules for this query
  }

  // Then - process all declarations to unlock them for next step
  for (std::size_t position = 0; position < dueMask.size(); ++position) {
    if (dueMask[position] == 0) continue;  // Drop off rows that not computed now
    const query &q = coreInstance_.at(position);
    if (!q.isDeclaration()) continue;       // first declarations need to be processed
    if (readAtSlotStart(q.kind)) continue;  // DEVICE i HOST czytane na poczatku slotu (#347, #718)

    // Uchwyt po pozycji, tak jak w petli wyzej. Referencja wskazuje INSTANCJE, wiec koncowy
    // warunek czyta bufferState PO fire(), a nie wartosc sprzed: fire() przepisuje komore
    // do magazynu w miejscu (storage::fire -> sourceBuffer::fire), zmieniajac ten wlasnie stan.
    auto &runtime = handleAt(position, q);
    if (runtime.outputPayload->bufferState != rdb::sourceState::armed) continue;  // already processed
    RDB_TRY(advanceDeclaration(q, *runtime.outputPayload));
  }

  // Koniec slotu (#531, D1): zapisy SET staja sie widoczne od nastepnego slotu, dla kazdego
  // czytelnika jednakowo - przed regula i za nia w planie, na tym samym strumieniu i na strumieniu
  // o innym interwale. Opoznienie o slot przecina cykl regula -> zmienna -> przodek reguly jak z^-1.
  // Wolajacy trzyma plan_epoch_mutex, wiec zatwierdzenie jest atomowe wobec komend IPC.
  // Przy --until-eof petla konczy sie po tym slocie, a zatwierdzonych wartosci nikt juz nie czyta.
  for (size_t i = 0; i < pendingWrites_.size(); ++i) {
    auto &write = pendingWrites_[i];
    if (!write.has_value()) continue;
    // Typ prawej strony SET rowna kompilator z typem deklaracji (D4); NULL jest zapisem.
    RDB_ASSERT(std::holds_alternative<std::monostate>(write->value) ||
                   write->value.index() == coreInstance_.variables[i].initial.index(),
               "dataModel::processRows: DO SET wrote type {} to variable ?{} of type {}", write->value.index(),
               coreInstance_.variables[i].name, coreInstance_.variables[i].initial.index());
    variables_[i] = std::move(write->value);
    write.reset();
  }
  return {};
}

std::string dataModel::exhaustedInputStream() const {
  for (const auto &[id, runtime] : qSet)
    if (runtime->outputPayload->isDeclared() && runtime->outputPayload->sourceExhausted()) return id;

  return {};
}

rdb::Result<> dataModel::computeWindowAggregates(const query &qry, streamInstance &runtime) {
  if (!qry.hasWindowAggregates()) return {};

  // Wektor odwzorowuje tabele grup TEGO zapytania jeden do jednego. Czyszczony w kazdym
  // takcie, zeby zadna pozycja nie niosla wyniku sprzed taktu.
  runtime.windowValues.assign(qry.windowGroups.size(), windowStats{});

  // Baza bierze sie z INSTANCJI, nie z jej nazwy: kazde zrodlo grupy jest i tak wyszukiwane
  // nizej przez streamRuntime(), wiec drugie wyszukanie tej samej nazwy nie mialo co wniesc.
  const auto baseOf = [](const streamInstance &target, const std::string &id) {
    const auto &logicalBase = target.logicalIndexBase;
    RDB_ASSERT(logicalBase.has_value(), "dataModel::computeWindowAggregates: logical index base not initialized for '{}'", id);
    return *logicalBase;
  };

  // Indeks logiczny rekordu, ktory wlasnie powstaje - ta sama definicja co w
  // constructInputPayload(). Rekord n obejmuje rekordy zrodla n-(width-1) ... n, czyli konczy
  // sie na rekordzie zrodla o TYM SAMYM indeksie logicznym.
  const int n = static_cast<int>(runtime.outputPayload->getRecordsCount()) + baseOf(runtime, qry.id);

  for (size_t groupIndex = 0; groupIndex < qry.windowGroups.size(); ++groupIndex) {
    const auto &group      = qry.windowGroups[groupIndex];
    streamInstance &source = streamRuntime(group.source);
    RDB_TRY_ASSIGN(runtime.windowValues[groupIndex], source.reduceRecordWindow(group, n, baseOf(source, group.source)));
  }
  return {};
}

rdb::Result<> dataModel::constructInputPayload(const query &qry, streamInstance &runtime) {
  RDB_ASSERT(qry.lProgram.size() < 4,
             "dataModel::constructInputPayload: program not optimized - {} tokens for query '{}', expected < 4",
             qry.lProgram.size(), qry.id);

  // Baza ZRODLA. Zrodla ta funkcja adresuje nazwa - tu, w REDUCE i AGSE ponizej oraz przez
  // getPayload() i fetchForward() - i tak musi zostac: ich wezly jezdza przez kopie planu
  // i przezywaja do innego drzewa, wiec zapamietany uchwyt zrodla wskazywalby strukture,
  // ktorej juz nie ma.
  const auto logicalIndexBase = [&](const std::string &id) {
    const auto &logicalBase = streamRuntime(id).logicalIndexBase;
    RDB_ASSERT(logicalBase.has_value(), "dataModel::constructInputPayload: logical index base not initialized for '{}'", id);
    return *logicalBase;
  };

  // Indeks LOGICZNY rekordu, który właśnie powstaje. Liczba rekordów w buforze jest indeksem
  // fizycznym; strumień o niezerowym origin nie ma rekordów przed origin, więc jego rekord
  // fizyczny 0 nosi indeks logiczny origin. Wszystkie odwzorowania z SOperations.hpp są
  // zdefiniowane na indeksach logicznych, więc karmimy je tą wartością. Bierze się z
  // PRZEKAZANEJ instancji - ten strumień wołający już ma, więc nie ma go po co szukać w qSet
  // po nazwie.
  const auto logicalIndex = [&] {
    const auto &logicalBase = runtime.logicalIndexBase;
    RDB_ASSERT(logicalBase.has_value(), "dataModel::constructInputPayload: logical index base not initialized for '{}'", qry.id);
    return static_cast<int>(runtime.outputPayload->getRecordsCount()) + *logicalBase;
  };

  const auto &operation = qry.lProgram.back();  // Operation is always last element on stack

  const command_id cmd = operation.getCommandID();
  switch (cmd) {
    case PUSH_STREAM: {
      // 	:- PUSH_STREAM(core0)
      //
      RDB_ASSERT(qry.lProgram.size() == 1, "dataModel::constructInputPayload: PUSH_STREAM expects 1 token");

      const auto &nameSrc = programNameArg(qry, 0);

      RDB_TRY_ASSIGN(const auto *source, getPayload(nameSrc));
      *runtime.inputPayload = *source;
    } break;
    case STREAM_TIMEMOVE: {
      // 	:- PUSH_STREAM(core0)
      //  :- STREAM_TIMEMOVE(1)
      //
      RDB_ASSERT(qry.lProgram.size() == 2, "dataModel::constructInputPayload: STREAM_TIMEMOVE expects 2 tokens");

      const auto &nameSrc   = programNameArg(qry, 0);
      const auto timeOffset = std::get<int>(operation.getVT());

      // tau_N jest OPÓŹNIENIEM: wynik ma tę samą treść co źródło i pojawia się N slotów później.
      // Konwencja wybrana świadomie, bo odczyt w przód (s_{n+m}) jest nieprzyczynowy dla źródła
      // pracującego na żywo - nie da się wydać próbki, która jeszcze nie powstała.
      //
      // tau_N adresowane INDEKSEM LOGICZNYM: rekord n niesie treść rekordu n-N producenta.
      // Poprzednio szło to przez fetchBack z offsetem WZGLĘDNYM wobec czoła źródła, co wiązało
      // ogon przesunięcia z ogonem producenta (W = W_src) - bo tylko przy tej równości offset
      // względny trafiał w żądany rekord. Model zdarzeniowy wymaga mniej: deficyt przesunięcia
      // jest stały i równy W_src - N, więc dokładnym ogonem jest max(0, W_src - N) (K24p §2.2).
      // Adresowanie bezwzględne uwalnia ogon od tego związku; origin nadal gwarantuje, że
      // indeks n-N nie schodzi poniżej początku logicznego producenta.
      const auto n = logicalIndex();

      RDB_TRY_ASSIGN(const auto fetched, fetchForward(nameSrc, n - timeOffset));
      *runtime.inputPayload = *fetched;
    } break;
    case STREAM_DEHASH_MOD:
    case STREAM_DEHASH_DIV: {
      //  :- PUSH_STREAM(core0)
      //  :- PUSH_VAL(2/1)
      //  :- STREAM_DEHASH_MOD
      //
      RDB_ASSERT(qry.lProgram.size() == 3, "dataModel::constructInputPayload: STREAM_DEHASH expects 3 tokens");

      const auto &nameSrc         = programNameArg(qry, 0);
      const auto rationalArgument = programArg(qry, 1).getRI();

      // Kompilator odrzuca niedodatni argument (resolveStreamIntervals). Parametr jest staly w planie,
      // wiec w Release nie sprawdzamy go dla kazdego rekordu.
      assert(rationalArgument > 0);

      // n - 0-bazowy indeks rekordu wyjściowego; Div/Mod (SOperations.hpp)
      // zwracają indeks POSTĘPUJĄCY elementu w strumieniu przeplecionym.
      const auto n = logicalIndex();

      std::int64_t fwdPos = -1;
      if (cmd == STREAM_DEHASH_DIV) {
        // Θ: a_n = c_{n+⌈(n+1)·Δa/Δb⌉} - element c o tym indeksie powstaje dopiero PO slocie n
        // strumienia wynikowego (definicja jest o jeden slot nieprzyczynowa). Przyczynowość
        // zapewnia ogon strumienia (query::startupLatency zawiera dla Θ dodatkowy slot): przez ten
        // slot strumień nie emituje niczego. Rekord n jest więc już a_n, bez przesunięcia o jeden
        // i bez rekordu-zastępnika - placeholder byłby użyciem NULL/zera jako rezerwacji miejsca.
        fwdPos = Div(qry.rInterval, rationalArgument, n);
      } else {
        // ~Θ: b_n = c_{n+⌊n·Δb/Δa⌋} - dostępny w swoim slocie.
        fwdPos = Mod(rationalArgument, qry.rInterval, n);
      }
      RDB_TRY_ASSIGN(const auto fetched, fetchForward(nameSrc, fwdPos));
      *runtime.inputPayload = *fetched;
    } break;
    case STREAM_SUM:
    case STREAM_AVG:
    case STREAM_MIN:
    case STREAM_MAX: {
      const auto &nameSrc = programNameArg(qry, 0);

      // Wynik idzie wprost do payloadu wejsciowego - ma on juz pole wyniku (query::descriptorFrom, ta sama
      // regula reductionResultField), wiec nie budujemy co takt deskryptora i payloadu tylko po to, zeby je tu skopiowac.
      RDB_TRY(streamRuntime(nameSrc).reduceFieldsInto(cmd, *runtime.inputPayload));
    } break;
    case STREAM_SUBTRACT: {
      //  :- PUSH_STREAM(core0)
      //  :- STREAM_SUBTRACT(1/2)
      //
      RDB_ASSERT(qry.lProgram.size() == 2, "dataModel::constructInputPayload: STREAM_SUBTRACT expects 2 tokens");

      const auto &nameSrc         = programNameArg(qry, 0);
      const auto rationalArgument = programArg(qry, 1).getRI();
      const auto n                = logicalIndex();
      const auto forwardIndex     = Subtract(coreInstance_.getQuery(nameSrc).rInterval, rationalArgument, n);

      RDB_TRY_ASSIGN(const auto fetched, fetchForward(nameSrc, forwardIndex));
      *runtime.inputPayload = *fetched;
    } break;
    case STREAM_ADD: {
      // 	:- PUSH_STREAM(core0)
      //  :- PUSH_STREAM(core1)
      //  :- STREAM_ADD
      //
      RDB_ASSERT(qry.lProgram.size() == 3, "dataModel::constructInputPayload: STREAM_ADD expects 3 tokens");

      const auto &nameSrc1 = programNameArg(qry, 0);
      const auto &nameSrc2 = programNameArg(qry, 1);

      // K24/P2 wariant A: składowe są czytane po indeksie POSTĘPUJĄCYM z Definicji sumy
      // strumieni (c_n = (a_n, b_{⌊nΔa/Δb⌋})), a nie jako bieżący payload obu składowych.
      // Bieżący payload dawał b_{⌊(n+1)Δa/Δb⌋} - rekord wolniejszej składowej domknięty
      // dopiero na koniec slotu, czyli w slocie n jeszcze nieokreślony.
      //
      // n - 0-bazowy indeks rekordu wyjściowego (indeks c_n z definicji).
      const auto n = logicalIndex();

      const auto fwdPos1 = Add(qry.rInterval, coreInstance_.getQuery(nameSrc1).rInterval, n);
      const auto fwdPos2 = Add(qry.rInterval, coreInstance_.getQuery(nameSrc2).rInterval, n);

      // TODO support renaming of double-same fields after merge?

      rdb::probe::onAddMerge();

      // Referencja z fetchForward zyje do nastepnego odczytu tego strumienia. Przy tym samym zrodle
      // po obu stronach (A+A) drugi odczyt nadpisuje biezacy payload zrodla, na ktory moze wskazywac
      // lewa referencja, wiec lewy skladnik idzie wtedy przez kopie (it_stream_add_self).
      std::optional<rdb::payload> lhsCopy;
      RDB_TRY_ASSIGN(const auto lhsPointer, fetchForward(nameSrc1, fwdPos1));
      const auto &lhsFetched = *lhsPointer;
      if (nameSrc1 == nameSrc2) lhsCopy.emplace(lhsFetched);
      const auto &lhs = lhsCopy.has_value() ? *lhsCopy : lhsFetched;
      RDB_TRY_ASSIGN(const auto rhsPointer, fetchForward(nameSrc2, fwdPos2));
      const auto &rhs = *rhsPointer;

      // Suma wprost do slotu wejscia, bez payloadu i deskryptora sumy w kazdym takcie - tylko przy
      // ukladzie wejscia dokladnie rownym ukladowi sumy. Wtedy przypisanie `*inputPayload = lhs + rhs`
      // kopiuje bajty sumy na poczatek wejscia i bitset NULL wprost (rowna liczba wpisow), czyli robi
      // dokladnie to, co payload::assignConcatenation. Descriptor::operator== to "lewy miesci prawy",
      // stad sprawdzenie w obie strony. Wynik zalezy tylko od deskryptorow, wiec liczymy go raz,
      // w pierwszym takcie (streamInstance::addMatchesInput); inny uklad idzie po staremu.
      auto &sameLayout = runtime.addMatchesInput;
      if (!sameLayout.has_value()) {
        rdb::Descriptor sum(lhs.descriptor);
        sum += rhs.descriptor;
        sum.removeConfigurationFields();
        const auto &input = runtime.inputPayload->descriptor;
        sameLayout        = input.size() == sum.size() && input == sum && sum == input;
      }
      if (*sameLayout) {
        runtime.inputPayload->assignConcatenation(lhs, rhs);
      } else {
        *runtime.inputPayload = lhs + rhs;
      }
    } break;
    case STREAM_AGSE: {
      // 	:- PUSH_STREAM core -> delta_source (arg[0]) - operation
      //  :- STREAM_AGSE 2,3 -> window_step, window_length  (arg[1])
      //
      RDB_ASSERT(qry.lProgram.size() == 2, "dataModel::constructInputPayload: STREAM_AGSE expects 2 tokens");

      const auto &nameSrc = programNameArg(qry, 0);  // * INFO Sync with query.cpp
      auto [step, length] = get<std::pair<int, int>>(operation.getVT());
      // Okno jest stemplowane końcem przedziału, więc rekord o indeksie logicznym n sięga
      // wstecz od pozycji n*step. Runtime'owa baza źródła przesuwa jego pozycje
      // spłaszczone o base*F. Dla planu startowego jest równa origin kompilatora,
      // ale zapytanie dodane ad hoc dostaje ją z bieżącej osi logicznej.
      const int windowIndex     = logicalIndex();
      const int sourceIndexBase = logicalIndexBase(nameSrc);
      RDB_TRY_ASSIGN(const auto window, streamRuntime(nameSrc).agseWindow(length, step, nameSrc, windowIndex, sourceIndexBase));
      *runtime.inputPayload = *window;
    } break;
    case STREAM_HASH: {
      // 	:- PUSH_STREAM(core0)
      //  :- PUSH_STREAM(core1)
      //  :- STREAM_HASH
      //
      RDB_ASSERT(qry.lProgram.size() == 3, "dataModel::constructInputPayload: STREAM_HASH expects 3 tokens");

      const auto &nameSrc1    = programNameArg(qry, 0);
      const auto &nameSrc2    = programNameArg(qry, 1);
      const auto intervalSrc1 = coreInstance_.getQuery(nameSrc1).rInterval;
      const auto intervalSrc2 = coreInstance_.getQuery(nameSrc2).rInterval;

      // n - 0-bazowy indeks rekordu wyjściowego (indeks c_n z definicji
      // przeplotu); Hash zwraca indeks POSTĘPUJĄCY elementu składowej.
      const auto n = logicalIndex();

      rdb::probe::onHashPick();
      int fwdPos            = 0;
      const bool takeSecond = Hash(intervalSrc1, intervalSrc2, n, fwdPos);
      RDB_TRY_ASSIGN(const auto componentPointer, fetchForward(takeSecond ? nameSrc2 : nameSrc1, fwdPos));
      const auto &component = *componentPointer;

      // Slot wejscia ma na kazdej pozycji dluzszy z dwoch elementow skladnikow
      // (Descriptor::composeHashDescriptorFrom). Skladnik o tym samym ukladzie przechodzi w calosci,
      // jak dotad. Inny - slot po slocie, bo kopia bajtow rekordu przesunelaby offsety za pierwszym
      // szerszym slotem, zostawila w nim bajty poprzedniego rekordu, a liczbe innego typu (INTEGER
      // w slocie DOUBLE) podalaby jako bajty inta na bajtach poprzedniego double'a. setItemVT rzutuje
      // na typ slotu i przenosi NULL.
      //
      // Descriptor::operator== to warunek "lewy miesci prawy": slot nie wezszy i typ nie nizszy. Typ
      // slotu wejscia jest wyzszym z dwoch, a przy rownym typie slot jest dluzszy z dwoch - wiec
      // skladnik, ktory miesci slot wejscia, ma dokladnie jego uklad. Wynik zalezy tylko od strony
      // przeplotu, wiec liczymy go raz, w pierwszym takcie tej strony (streamInstance::hashSideMatchesInput).
      auto &sameLayout = runtime.hashSideMatchesInput[takeSecond ? 1 : 0];
      if (!sameLayout.has_value()) sameLayout = component.descriptor == runtime.inputPayload->descriptor;
      if (*sameLayout) {
        *runtime.inputPayload = component;
      } else {
        const int slots = runtime.inputPayload->descriptor.flatElementCount();
        for (int slot = 0; slot < slots; ++slot)
          runtime.inputPayload->setItemVT(slot, component.getItemVT(slot));
      }

    } break;
    default:
      rdb::fatal(fmt::format("dataModel::constructInputPayload: undefined command_id {}", static_cast<int>(cmd)));
  }
  return {};
}

rdb::Result<std::vector<rdb::descFldVT>> dataModel::getRow(const std::string &instance, const int timeOffset) {
  std::vector<rdb::descFldVT> retVal;

  auto &out    = *(streamRuntime(instance).outputPayload);
  auto payload = std::make_unique<rdb::payload>(out.descriptor);

  if (!out.isDeclared()) {
    RDB_TRY_ASSIGN(const auto status, out.revRead(timeOffset, payload->span().data()));
    if (status == rdb::ReadStatus::NoSuchRecord) {
      // Rekordu o tym offsecie nie ma - wiersz jest nieokreslony, czyli all-null; petla nizej zamieni
      // kazde pole na wartosc zastepcza jego typu. Bitset trzeba ustawic TUTAJ, bo revRead z wlasnym
      // buforem docelowym zapisuje znaczniki do payloadu magazynu, a nie do tego bufora.
      //
      // Poprzednio stal tu FatalError - nieosiagalny, bo revRead nie potrafil zglosic braku rekordu.
      // Uzbrojony zabijalby proces za offset siegajacy poza zgromadzona historie, czyli za pytanie,
      // na ktore poprawna odpowiedzia jest "nie wiem".
      SPDLOG_ERROR("getRow {}: record {} back not available (timeOffset beyond history)", instance, timeOffset);
      payload->setNullBitset(std::vector<bool>(payload->descriptor.size(), true));
    }
  } else {
    *payload = *(out.getPayload());
  }
  auto i{0};
  for (const auto &f : payload->descriptor.dataFields()) {
    auto valueOpt = payload->getItem(i++);
    if (valueOpt.has_value()) {
      retVal.push_back(any_to_variant_cast(valueOpt.value()));
      continue;
    }

    retVal.push_back(nullFallbackValue(f.rtype));
  }
  return retVal;
}

void dataModel::refreshStreamHandles() {
  // Szybka sciezka kazdego taktu: jedno porownanie liczb. Przebudowa idzie wylacznie po zmianie
  // KSZTALTU planu, czyli po imporcie ad-hoc albo po przeladowaniu - patrz qTree::planRevision().
  if (handlesRevision_ == coreInstance_.planRevision()) return;

  handles_.clear();
  handles_.reserve(coreInstance_.size());
  // streamRuntime(), a nie qSet[]: wezel planu bez wpisu w modelu to zlamany niezmiennik, a nie
  // cicho dopisany pusty wpis mapy.
  for (const auto &q : coreInstance_)
    handles_.push_back(&streamRuntime(q.id));

  handlesRevision_ = coreInstance_.planRevision();
}

void dataModel::markHandlesFreshForUnitTest() { handlesRevision_ = coreInstance_.planRevision(); }

streamInstance &dataModel::streamRuntime(const std::string &instance) {
  const auto found = qSet.find(instance);
  // Model buduje create() z KAZDEGO wezla planu, a addQueriesToModel() dokleja wezly ad-hoc w tej
  // samej transakcji co plan - wezel bez wpisu to blad w kodzie.
  RDB_ASSERT(found != qSet.end(), "dataModel: stream '{}' is in the plan but not in the model", instance);
  return *found->second;
}

size_t dataModel::streamStoredSize(const std::string &instance) {
  return streamRuntime(instance).outputPayload->descriptor.getSizeInBytes() * getStreamCount(instance);
}

size_t dataModel::getStreamCount(const std::string &instance) {
  return streamRuntime(instance).outputPayload->getRecordsCount();
}
