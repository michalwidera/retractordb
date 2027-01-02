#include "rdb/storage.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>

#include <fmt/format.h>
#include <cstring>  //std::memset
#include <filesystem>
#include <format>
#include <ranges>

#include <spdlog/spdlog.h>

#include "rdb/accessorFactory.hpp"
#include "rdb/descriptorIO.hpp"
#include "rdb/faccbindev.hpp"
#include "rdb/probe.hpp"  // sonda K6: objętość materializacji
#include "rdb/storageShadow.hpp"

namespace rdb {

bool storage::isMemoryBackedStorage() const {
  // To samo źródło prawdy, którym posługuje się makeAccessor() przy wyborze
  // implementacji FileInterface (accessorFactory.cc): storageType_ pochodzi
  // z pola TYPE deskryptora. Dzięki temu podział trwałe/pamięciowe nie może
  // rozjechać się z faktycznie użytym magazynem.
  return storageType_ == "MEMORY";
}

storage::storage(StoragePaths paths,                  //
                 const std::string_view storageType,  //
                 bool oneShot,                        //
                 bool isHold,                         //
                 int percounter,                      //
                 MemoryStore *memory)
    : isOneShot_(oneShot),
      isHold_(isHold),
      paths_(std::move(paths)),
      storageType_(storageType),
      percounter_(percounter),
      memory_(memory) {}

Result<std::unique_ptr<storage>> storage::create(const std::string_view qryID,         //
                                                 const std::string_view fileName,      //
                                                 const std::string_view storageParam,  //
                                                 const std::string_view storageType,   //
                                                 bool oneShot,                         //
                                                 bool isHold,                          //
                                                 int percounter,                       //
                                                 MemoryStore *memory) {
  // Konfiguracja sprawdzana PRZED zbudowaniem obiektu: magazyn, ktory nie powstal, nie ma
  // destruktora, wiec plikow disposable nikt nie kasuje na podstawie zlej sciezki.
  RDB_TRY_ASSIGN(StoragePaths paths, StoragePaths::make(qryID, fileName, storageParam));
  return std::unique_ptr<storage>(new storage(std::move(paths), storageType, oneShot, isHold, percounter, memory));
}

Result<std::unique_ptr<storage>> storage::openArchive(const std::string_view qryID, const std::string_view fileName,
                                                      const int number, const std::string_view storageParam,
                                                      const std::string_view storageType) {
  RDB_TRY_ASSIGN(StoragePaths paths, StoragePaths::make(qryID, fileName, storageParam, number));
  return std::unique_ptr<storage>(new storage(std::move(paths), storageType, false, false, -1, nullptr));
}

Result<> storage::attachDescriptor(const Descriptor *descriptorParam) {
  const bool descriptorExisted = descriptorFileExist();
  if (descriptorExisted) {
    if (const Refusal error = tryLoadDescriptorFile(paths_.descriptorFile(), descriptor); !error.message.empty())
      return fail(error.cls == ErrorClass::Environment ? Errc::IO : Errc::CorruptDescriptor, error.message, error.err);
    if (descriptorParam != nullptr) {
      RDB_TRY(verifyDescriptorMatch(*descriptorParam, descriptor, paths_.descriptorFile()));
      // REF decyduje, ktory plik zostanie otwarty, zapisany i - przy DISPOSABLE - usuniety, a operator==
      // porownuje tylko sloty danych. Bez tej kontroli REF z zachowanego `.desc` wygrywal z planem
      // tam, gdzie launcher nie woluje checkDescriptorFiles(): w kanale ad-hoc i przy SELECT pod
      // :ROTATION (#278). Odmowa przed relokacja - plik spod REF nie jest dotykany.
      const std::string keptRef    = descriptorRef(descriptor);
      const std::string plannedRef = descriptorRef(*descriptorParam);
      if (keptRef != plannedRef)
        return fail(Refusal{.cls     = ErrorClass::Plan,
                            .message = std::format(
                                "storage: {} names data file '{}', but the plan gives {}; remove {} to start the stream afresh",
                                paths_.descriptorFile(), keptRef, plannedRef.empty() ? "none" : "'" + plannedRef + "'",
                                paths_.descriptorFile())});
    }
  } else {
    if (descriptorParam == nullptr || isArchive()) {
      // Blad wolajacego, nie silnika: nie ma pliku .desc i nie podano deskryptora, wiec
      // nie ma z czego zbudowac magazynu. Osadzajacy proces chce to zobaczyc i zapytac.
      return fail(Errc::Config, "storage: no descriptor file and no descriptor provided: " + paths_.descriptorFile());
    }
    // Deskryptor zerowej szerokosci odrzucany NA GRANICY: kazdy akcesor dzieli przez rozmiar
    // rekordu, wiec dalej bylby to zlamany niezmiennik, a tutaj jest zwyklym zlym wejsciem.
    // Plik .desc tej kontroli nie potrzebuje - tryLoadDescriptorFile odrzuca pusty deskryptor.
    if (descriptorParam->getSizeInBytes() == 0)
      return fail(Errc::Config, "storage: descriptor has zero record size: " + paths_.descriptorFile());
    descriptor = *descriptorParam;
    RDB_TRY(saveDescriptorFile(paths_.descriptorFile(), descriptor));
  }

  refFromCaller_ = (descriptorParam != nullptr);
  // Sprzatanie po odmowie: .desc zapisany przed chwila przez TEN magazyn nie moze zostac, bo
  // nastepna proba z innym planem przeczytalaby go jako istniejacy schemat.
  auto discardFreshDescriptor = [&](Error error) -> Result<> {
    if (!descriptorExisted) {
      std::error_code ec;
      std::filesystem::remove(paths_.descriptorFile(), ec);
    }
    return fail(std::move(error));
  };

  if (auto relocated = paths_.relocateFromRef(descriptor); !relocated)
    return discardFreshDescriptor(std::move(relocated).error());
  storagePayload_ = std::make_unique<rdb::payload>(descriptor);
  buffer_.attach(descriptor);

  if (auto attached = attachStorage(); !attached) return discardFreshDescriptor(std::move(attached).error());
  return {};
}

Result<> storage::attachStorage() {
  // Niezmiennik, nie kontrola wejscia: relocateFromRef() tuz wyzej odmawia juz przy pustej
  // sciezce (Errc::Config), a attachStorage() jest prywatne i wola je tylko attachDescriptor().
  RDB_ASSERT(!paths_.storageFile().empty(), "storage: storage file path is empty - attachDescriptor() not called");

  auto it1 = std::ranges::find_if(descriptor,  //
                                  [](const auto &item) { return item.rtype == rdb::TYPE; });

  if (it1 != descriptor.end()) {
    storageType_ = (*it1).rname;
  }

  // REF wziety wylacznie z wczytanego `.desc` nie moze skierowac zapisu poza katalog magazynu
  // i `storage.ref_dirs` (#278). Zrodlo deklarowane otwiera akcesor tylko do odczytu, wiec TYPE
  // z tego samego pliku moze tu jedynie zawezic dostep, nigdy go poszerzyc. Odmowa zapada przed
  // utworzeniem akcesora, czyli przed O_CREAT.
  if (!refFromCaller_ && !isDeclared() && paths_.refLeavesAllowedDirs())
    return fail(Refusal{
        .cls     = ErrorClass::Plan,
        .message = std::format("storage: {} moves the {} data file to '{}', outside the storage directory; add its directory to "
                               "storage.ref_dirs in retractor.toml to allow it",
                               paths_.descriptorFile(), storageType_, paths_.storageFile())});

  RDB_TRY(initializeAccessor());
  if (!accessor_->initializationError().empty()) {
    const int err = accessor_->initializationErrno();
    // Zly rodzaj zrodla to K2; nieudane open() to K4, takze po udanym preflight (#488).
    if (isDeclared())
      return fail(Refusal{.cls     = err == 0 ? ErrorClass::Plan : ErrorClass::Environment,
                          .message = accessor_->initializationError(),
                          .err     = err});
    // Zapisywalne akcesory oddaja blad open(O_CREAT). Klasa jak w checkOutputFilesOpenable:
    // sciezka sprzeczna z systemem plikow to plan, reszta to srodowisko (#474).
    return fail(Refusal{.cls     = err == ENOENT || err == ENOTDIR || err == EISDIR ? ErrorClass::Plan : ErrorClass::Environment,
                        .message = accessor_->initializationError(),
                        .err     = err});
  }

  // Wstrzyknięcie wariantu metadanych - dobór wariantu (inertny/cień indeksu/bazowy) realizuje fabryka.
  metaData_ = makeMetaIndex(isDeclared(), accessor_->hasShadow(), descriptor, paths_.metaIndexFile(), isArchive(),
                            isMemoryBackedStorage());
  if (metaData_->initializationError()) return fail(*metaData_->initializationError());

  if (isDeclared()) return {};

  RDB_TRY_ASSIGN(recordsCount_, accessor_->count());
  detectStartupState();
  // Rekord dopisany przy niezgodnym indeksie dostalby cudzy wzorzec NULL, a jego wlasny opisalby inny rekord (#707).
  writeRefused_ = isArchive() || metaData_->totalRecords() != recordsCount_;
  return {};
}

storage::~storage() {
  // Jedyny strażnik null: storage mógł zostać zniszczony przed attachDescriptor().
  // Pending gap musi trafić na dysk PRZED ewentualnym kasowaniem plików disposable.
  if (metaData_) metaData_->flushPendingGap();
  if (isDisposable_) {
    // Odłączenie od pliku PRZED usunięciem: bez tego destruktor metaData_ (wywołany automatycznie
    // po zakończeniu tego ciała) odtworzyłby właśnie skasowany plik .meta przez flushCurrentEntry().
    if (metaData_) metaData_->abandonFile();
    // Plik spoza dozwolonych katalogow, wskazany wylacznie przez `.desc`, nie nalezy do tej
    // instancji - porzadkowanie usuwa wtedy sam deskryptor (#278). DISPOSABLE z planu usuwa
    // zrodlo jak dotad, bo REF planu jest decyzja operatora.
    const bool keepDataFiles = !refFromCaller_ && paths_.refLeavesAllowedDirs();
    if (keepDataFiles)
      SPDLOG_WARN("storage: keeping {} - it lies outside the storage directory and storage.ref_dirs", paths_.storageFile());
    else if (accessor_)
      accessor_->discard();  // cien i segmenty: zostawione wracaly do nowej bazy o tej samej nazwie (#707)
    paths_.removeAllFiles(keepDataFiles);
  } else if (metaData_ && percounter_ >= 0 && !isDeclared() && !isMemoryBackedStorage()) {
    // Ten sam numer i ten sam koniec sesji co w destruktorze akcesora danych.
    // Bez nowego pliku roboczego: destruktor indeksu nie moze odtworzyc starego .meta.
    if (auto rotated = metaData_->rotate(percounter_, false); !rotated) SPDLOG_ERROR("{}", rotated.error().message());
  }
}

std::vector<std::string> storage::rotatedFiles() const {
  if (percounter_ < 0 || isDisposable_ || isDeclared() || isMemoryBackedStorage() || !accessor_) return {};
  std::vector<std::string> files = accessor_->rotatedFiles();
  if (metaData_) {
    files.push_back(paths_.metaIndexFile());
    if (accessor_->hasShadow()) files.push_back(storageShadow::metaShadowFilePath(paths_.metaIndexFile()));
  }
  return files;
}

void storage::setRotationNumber(const int number) {
  if (percounter_ < 0) return;
  percounter_ = number;
  if (accessor_) accessor_->setRotationNumber(number);
}

bool storage::isDeclared() const { return isDeclaredType(storageType_); }

binaryDeviceRO *storage::deviceSource() const {
  return storageType_ == "DEVICE" ? dynamic_cast<binaryDeviceRO *>(accessor_.get()) : nullptr;
}

Result<> storage::initializeAccessor() {
  // Dowiazanie jako plik danych przechodzi tylko pod REF podanym przez wolajacego (#374, #278).
  // Samo refFromCaller_ to za malo: SELECT planu tez ma deskryptor od wolajacego, ale jego plik
  // danych sklada silnik z katalogu magazynu i nazwy strumienia.
  const bool followFinalLink = refFromCaller_ && !descriptorRef(descriptor).empty();
  RDB_TRY_ASSIGN(accessor_, makeAccessor(storageType_, paths_.liveFile(), descriptor, isOneShot_, percounter_, followFinalLink,
                                         memory_, paths_.archive()));
  return {};
}

Result<> storage::resetForUnitTest() {
  if (paths_.storageFile().empty())
    return fail(Errc::Logic, "storage: storage file path is empty - storage not properly configured");

  if (!accessor_) return {};  // no accessor initialized - no need to reset.

  std::error_code ec;
  auto resourceAlreadyExist = std::filesystem::exists(paths_.storageFile(), ec);
  if (resourceAlreadyExist)
    if (!isDeclared()) remove(paths_.storageFile().c_str());

  RDB_TRY(initializeAccessor());
  if (!accessor_->initializationError().empty())
    return fail(Errc::IO, fmt::format("storage::resetForUnitTest: {}", accessor_->initializationError()));

  // Zrodlo deklarowane jest tylko do odczytu (purge zwraca ENOTSUP) - wystarcza mu ponowne otwarcie wyzej.
  if (!isDeclared()) {
    if (const auto result = accessor_->write(nullptr, 0); result != 0) {
      return fail(Errc::IO,
                  fmt::format("storage::resetForUnitTest: purge of '{}' failed (result={}: {})", paths_.storageFile(), result,
                              strerror(static_cast<int>(result))),
                  static_cast<int>(result));
    }
  }
  recordsCount_ = 0;

  if (metaData_) (*metaData_).reset();
  writeRefused_ = false;

  RDB_TRY_ASSIGN(const size_t onMedium, accessor_->count());
  if (recordsCount_ != onMedium) {
    return fail(Errc::Logic, fmt::format("storage: internal record count mismatch: recordsCount_={} count()={} in {}",
                                         recordsCount_, onMedium, paths_.storageFile()));
  }
  return {};
}

void storage::cleanPayload(uint8_t *destination) {
  destination = (destination == nullptr)              //
                    ? storagePayload_->span().data()  //
                    : destination;
  auto size   = descriptor.getSizeInBytes();
  std::memset(destination, 0, size);
}

std::unique_ptr<rdb::payload>::pointer storage::getPayload() {
  RDB_ASSERT(storagePayload_ != nullptr, "storage::getPayload: payload not attached");
  return storagePayload_.get();
}

bool storage::descriptorFileExist() const {
  // Blad stat() (np. brak prawa do katalogu) znaczy tu "pliku nie widac" - attachDescriptor
  // sprobuje go wtedy zapisac i to zapis zglosi prawdziwy powod jako Errc::IO.
  std::error_code ec;
  return std::filesystem::exists(paths_.descriptorFile(), ec);
}

void storage::setDisposable(bool value) { isDisposable_ = value && !isArchive(); }

void storage::releaseOnHold() { isHold_ = false; }

size_t storage::getRecordsCount() const { return recordsCount_; }

size_t storage::firstRetained() const {
  if (isDeclared()) return recordsCount_ - buffer_.size();
  return accessor_ == nullptr ? 0 : accessor_->firstRetained();
}

/// Cztery niezmienniki, ktorych zlamanie znaczy uzycie magazynu przed attachDescriptor().
///
/// Errc::Logic, a nie Config: zadnego z nich nie da sie wywolac poprawna sekwencja wywolan,
/// wiec nie sa czescia umowy z wolajacym - sa czescia umowy magazynu z samym soba. Zwracane,
/// a nie asercja, bo wszyscy wolajacy (read, write, purge) i tak zwracaja Result - host
/// dostaje InternalError zamiast zakonczonego procesu.
Result<> storage::notPrepared() const {
  if (descriptor.empty()) return fail(Errc::Logic, "storage: descriptor is empty - storage not initialized");
  if (!accessor_) return fail(Errc::Logic, "storage: data file not opened - accessor not initialized");
  if (!storagePayload_) return fail(Errc::Logic, "storage: payload not attached");
  if (!metaData_) return fail(Errc::Logic, "storage: meta index not attached - attachDescriptor() not called");
  return {};
}

std::string storage::indexWarning() const {
  if (!metaData_ || isDeclared() || isMemoryBackedStorage() || metaData_->totalRecords() == recordsCount_) return {};
  return fmt::format("'{}' holds {} record(s), but its index '{}' describes {}; NULL markers may be missing or misplaced{}",
                     paths_.storageFile(), recordsCount_, paths_.metaIndexFile(), metaData_->totalRecords(),
                     isArchive() ? "" : ", and writes are refused until purge");
}

Error storage::writeRefusal() const {
  if (isArchive())
    return {Errc::Config, fmt::format("storage: '{}' is a rotation archive, which is read-only", paths_.storageFile())};
  return {Errc::Config,
          fmt::format("storage: '{}' holds {} record(s), but its index '{}' describes {}; purge the storage to write again",
                      paths_.storageFile(), recordsCount_, paths_.metaIndexFile(), metaData_->totalRecords())};
}

void storage::fire() {
  buffer_.fire(*storagePayload_);
  recordsCount_++;
}

Result<> storage::purge() {
  RDB_TRY(requirePrepared());
  if (isArchive()) return fail(writeRefusal());

  // Nieudany purge zostawia dane na nosniku; bez zatrzymania recordsCount_ = 0 rozjechalby sie z count().
  if (const auto result = accessor_->write(nullptr, 0); result != 0) {
    return fail(Errc::IO,
                fmt::format("storage::purge: purge of '{}' failed (result={}: {})", paths_.storageFile(), result,
                            strerror(static_cast<int>(result))),
                static_cast<int>(result));
  }
  recordsCount_ = 0;

  (*metaData_).reset();  // czyści indeks oraz liczniki maszyny gap
  writeRefused_ = false;
  return {};
}

void storage::markTransmissionGap(size_t gapDuration) { metaData_->onTransmissionGap(gapDuration); }

bool storage::hasGapBefore(size_t recordIndex) const { return metaData_->isGapBefore(recordIndex); }

bool storage::isMetaIndexEmpty() const {
  // Źródła deklarowane mają inertny indeks - o pustości decyduje licznik rekordów storage.
  if (isDeclared()) return recordsCount_ == 0;
  return metaData_->isEmpty();
}

Result<rdb::ReadStatus> storage::read(const size_t recordIndexFromFront, uint8_t *destination) {
  // Config, nie Logic: zrodla deklarowane czyta sie przez revRead(), a proba czytania ich
  // wprost jest bledem WOLAJACEGO, nie zlamanym niezmiennikiem silnika. To samo rozroznienie
  // widzi uzytkownik Pythona - straz w module.cpp zglasza tu StorageError.
  if (isDeclared()) return fail(Errc::Config, "storage::read: cannot read directly from a declared (DEVICE/TEXTSOURCE) storage");
  RDB_TRY(requirePrepared());

  if (destination == nullptr) {
    destination = storagePayload_->span().data();
  }

  if (destination == nullptr) return fail(Errc::Logic, "storage::read: destination pointer is null (payload span is empty)");
  auto size      = descriptor.getSizeInBytes();
  ssize_t result = 0;

  // Asercja spójności TYLKO w Debug. accessor_->count() nie jest odczytem pola: dla magazynu
  // DEFAULT (groupFile) to jeden stat() na KAŻDY żywy segment retencji, a read() stoi w pętli
  // okna - streamInstance woła revRead() raz na element (FIR mwi_long = 180 elementów), więc
  // przy interwale 1/360 s samo to okno wnosi kilkadziesiąt tysięcy wejść do jądra na sekundę.
  // Pod SCHED_FIFO każde z nich obciąża budżet slotu, a ten budżet jest wielkością mierzoną -
  // asercja płatna per rekord zmienia więc wynik pomiaru, dla którego silnik istnieje.
  //
  // W Release nie zostaje ślepa plama: jeśli plik został skrócony poniżej czytanej pozycji,
  // poniższe accessor_->read() zwraca błąd (krótki pread) i wraca Errc::IO z nazwą pliku
  // oraz pozycją. Tracimy wcześniejsze ostrzeżenie, nie samo wykrycie rozjazdu.
#ifndef NDEBUG
  {
    RDB_TRY_ASSIGN(const size_t onMedium, accessor_->count());
    if (recordsCount_ != onMedium) {
      return fail(Errc::Logic, fmt::format("storage::read: internal record count mismatch: recordsCount_={} count()={} in {}",
                                           recordsCount_, onMedium, paths_.storageFile()));
    }
  }
#endif

  if (isHold_) {
    // HOLD to stan LEGALNY, nie brak rekordu: strumien celowo wydaje wartosc zatrzymana, wiec
    // status jest Ok, a bitset zostaje taki, jaki byl przy ostatnim odczycie.
    std::memset(destination, 0, size);
    return ReadStatus::Ok;
  }

  if (recordsCount_ > 0 && recordIndexFromFront < recordsCount_) {
    result = accessor_->read(destination, recordIndexFromFront * size);
    if (result != 0) {
      return fail(Errc::IO,
                  fmt::format("storage::read: read from '{}' at pos {} failed (result={}: {})", accessor_->name(),
                              recordIndexFromFront, result, strerror(static_cast<int>(result))),
                  static_cast<int>(result));
    }
    storagePayload_->setNullBitset(metaData_->nullBitsetFor(recordIndexFromFront));
  } else {
    // Rekordu NIE MA. Pamiec zerujemy, bo wolajacy moze na nia patrzec, ale bitset mowi all-null:
    // wartosc nieokreslona, nie zero. Poprzednio stalo tu `false` na kazdym polu, czyli jawne
    // "to nie jest NULL" - przez co semantyka pochlaniania NULL-i sie NIE wlaczala i reduktor
    // skladal to zero do MIN/MAX/SUM/AVG. Konwencja jest ta sama, ktora dataModel::fetchForward
    // stosuje dla rekordu poza zgromadzona historia.
    std::memset(destination, 0, size);
    storagePayload_->setNullBitset(std::vector<bool>(descriptor.size(), true));
    SPDLOG_ERROR("read fake {} - non existing data from pos:{} rec-count:{}", accessor_->name(), recordIndexFromFront,
                 recordsCount_);
    return ReadStatus::NoSuchRecord;
  }
  return ReadStatus::Ok;
}

Result<rdb::ReadStatus> storage::revRead(const size_t recordIndexFromBack, uint8_t *destination) {
  if (isHold_) {
    destination = (destination == nullptr)              //
                      ? storagePayload_->span().data()  //
                      : destination;

    if (destination == nullptr) return fail(Errc::Logic, "storage::revRead: destination pointer is null in hold path");
    auto size = descriptor.getSizeInBytes();
    std::memset(destination, 0, size);
    bufferState = sourceState::armed;  // fake armed on hold position
    return ReadStatus::Ok;
  }

  if (!isDeclared()) {
    // Spójność recordsCount_ vs accessor_->count() weryfikuje read(), i to tylko w Debug -
    // dla magazynów plikowych count() to syscall (stat), więc nie powtarzamy go tutaj ani nie
    // zostawiamy w Release (uzasadnienie przy asercji w read()).
    const auto recordPositionFromBack = recordsCount_ - recordIndexFromBack - 1;
    return read(recordPositionFromBack, destination);
  }

  // Zrodla deklarowane licza odczyty w pamieci (count() bez syscalli), wiec porownanie zostaje
  // takze w Release - jako ostrzezenie, jak dotad.
  if (const auto counted = accessor_->count(); counted && recordsCount_ != *counted)
    SPDLOG_ERROR("revRead {}: recordsCount:{} ->count():{}", paths_.storageFile(), recordsCount_, *counted);

  // For all _DECLARED_ data sources buffer capacity at least _MUST_ be 1
  // In order to maintain the consistency of declared data sources,
  // it is necessary to maintain a buffer of at least 1

  if (buffer_.capacity() == 0)
    return fail(Errc::Logic, "storage::revRead: circular buffer capacity is zero for a declared source");

  if (recordIndexFromBack == 0 && bufferState == sourceState::flux) {
    RDB_TRY(buffer_.readCurrent(*accessor_, *storagePayload_));
    bufferState = sourceState::armed;
    return ReadStatus::Ok;
  }
  // recordIndexFromBack is size_t (unsigned), always >= 0

  // Read data from Circular Buffer instead of data source
  // - only for declared data sources
  // - only for data sources that have buffer declared
  // - only for recordIndex > 0 if sourceState::flux
  // - also for recordIndex == 0

  if (recordIndexFromBack >= buffer_.capacity()) {
    return fail(Errc::Logic, fmt::format("storage::revRead: recordIndexFromBack {} >= circularBuffer_.capacity() {} in '{}'",
                                         recordIndexFromBack, buffer_.capacity(), accessor_->name()));
  }

  // in case of accessing buffer that has no data yet - zeros are returned

  if (recordIndexFromBack >= buffer_.size()) {
    destination = (destination == nullptr)              //
                      ? storagePayload_->span().data()  //
                      : destination;

    if (destination == nullptr)
      return fail(Errc::Logic, "storage::revRead: destination pointer is null in buffer fallback path");
    auto size = descriptor.getSizeInBytes();
    std::memset(destination, 0, size);
    // Ten sam brak rekordu co w read(), tylko dla zrodla DEKLAROWANEGO: bufor historii nie siega
    // tak gleboko. Poprzednio bitset zostawal tu NIETKNIETY, wiec rekord dziedziczyl znaczniki po
    // poprzednim odczycie - jeszcze gorzej niz zera oznaczone jako nie-null, bo wynik zalezal od
    // tego, co akurat lezalo w payloadzie.
    storagePayload_->setNullBitset(std::vector<bool>(descriptor.size(), true));
    SPDLOG_ERROR("read buffer fn {} - non existing data from [pos:{} cap:{} size:{}]", accessor_->name(), recordIndexFromBack,
                 buffer_.capacity(), buffer_.size());
    return ReadStatus::NoSuchRecord;
  }

  // Note: the previous if-block handles the case where recordIndexFromBack >= buffer_.size()
  // so here recordIndexFromBack < buffer_.size() is guaranteed

  *(storagePayload_) = buffer_.history(recordIndexFromBack);
  return ReadStatus::Ok;
}

// Warunek to dokladnie ostatnia galaz revRead() dla zrodla deklarowanego: nie hold, nie odczyt
// biezacy w stanie flux, rekord w historii bufora (a wiec i ponizej jego pojemnosci). Pominiete
// jest tylko porownanie recordsCount_ z accessor_->count(), ktore niczego nie zmienia, a tylko
// loguje - wykona je revRead(0), ktorym wolajacy zamyka petle okna.
Result<const payload *> storage::revPeek(const size_t recordIndexFromBack) {
  if (isDeclared() && !isHold_ && recordIndexFromBack < buffer_.size() &&
      (recordIndexFromBack != 0 || bufferState != sourceState::flux))
    return &buffer_.history(recordIndexFromBack);

  RDB_TRY_ASSIGN(const auto status, revRead(recordIndexFromBack));
  if (status != ReadStatus::Ok) return nullptr;
  return storagePayload_.get();
}

void storage::setCapacity(const int capacity) {
  if (isDeclared()) buffer_.setCapacity(capacity);
}

Result<WriteStatus> storage::write(const size_t recordIndex) {
  RDB_TRY(requirePrepared());
  if (writeRefused_) [[unlikely]]
    return fail(writeRefusal());
  const auto nullInfo = storagePayload_->getNullBitset();

  // Maszyna detekcji gap żyje w metaData: rekord all-null poza fazą nullfill jest pochłaniany
  // (nie trafia do fizycznego magazynu), a jego brak zostanie oznaczony wpisem gap.
  if (recordIndex >= recordsCount_ && metaData_->absorbAppend(nullInfo)) return WriteStatus::Ok;

  // Asercja spójności TYLKO w Debug, z tego samego powodu co w read(): accessor_->count() to
  // syscall (stat() na każdy segment), a write() wykonuje się raz na strumień na takt, wewnątrz
  // tego samego mierzonego budżetu slotu. Różnica wobec read() jest wyłącznie w krotności.
#ifndef NDEBUG
  {
    RDB_TRY_ASSIGN(const size_t onMedium, accessor_->count());
    if (recordsCount_ != onMedium) {
      return fail(Errc::Logic, fmt::format("storage::write: internal record count mismatch: recordsCount_={} count()={} in {}",
                                           recordsCount_, onMedium, paths_.storageFile()));
    }
  }
#endif

  ssize_t result = 0;
  if (recordIndex >= recordsCount_) {
    result = accessor_->write(storagePayload_->span().data());  // <- Call to append Function
    if (result != 0) {
      if (result == ENOTSUP && isDeclared()) return WriteStatus::ReadOnly;
      return fail(Errc::IO,
                  fmt::format("storage::write: append to '{}' failed (result={}: {})", paths_.storageFile(), result,
                              strerror(static_cast<int>(result))),
                  static_cast<int>(result));
    }
    recordsCount_++;
    // `if constexpr` obejmuje całe wywołanie, nie tylko treść sondy: przy wyłączonej
    // sondzie z gorącej ścieżki zapisu musi zniknąć także wyliczenie argumentów
    // (isMemoryBackedStorage() porównuje napisy).
    if constexpr (rdb_probe_materialize) {
      probe::onMaterializedAppend(isMemoryBackedStorage(), descriptor.getSizeInBytes());
      // Kanoniczna szerokość liczona raz na magazyn: iteracja po polach w każdym zapisie
      // obciążałaby budżet slotu mierzony sondą E1.
      if (canonicalRecordBytes_ == 0) canonicalRecordBytes_ = probe::canonicalRecordBytes(descriptor);
      probe::onLogicalWrite(isSubstrate_, true, canonicalRecordBytes_);
    }

    metaData_->onRecordAppended(nullInfo);
    metaData_->flushCurrentEntry();
    // Bez tego indeks strumienia z retencja rosl bez konca, gdy uklad NULL sie zmienia (#707).
    if (metaData_->foldable()) metaData_->foldRecordsBefore(accessor_->firstRetained());
  } else {
    result = accessor_->write(storagePayload_->span().data(), recordIndex * descriptor.getSizeInBytes());
    if (result != 0) {
      if (result == ENOTSUP && isDeclared()) return WriteStatus::ReadOnly;
      return fail(Errc::IO,
                  fmt::format("storage::write: overwrite to '{}' at index {} failed (result={}: {})", paths_.storageFile(),
                              recordIndex, result, strerror(static_cast<int>(result))),
                  static_cast<int>(result));
    }
    // Nadpisanie nie zwiększa objętości magazynu, więc nie wchodzi do `bytes`. Do metryki
    // K23 wchodzi, bo tam jednostką jest zapis rekordu, nie przyrost objętości - inaczej
    // substrat na buforze kołowym raportowałby zero.
    if constexpr (rdb_probe_materialize) {
      probe::onMaterializedOverwrite(isMemoryBackedStorage());
      if (canonicalRecordBytes_ == 0) canonicalRecordBytes_ = probe::canonicalRecordBytes(descriptor);
      probe::onLogicalWrite(isSubstrate_, false, canonicalRecordBytes_);
    }

    RDB_TRY(metaData_->onRecordModified(recordIndex, nullInfo));  // polimorficznie: cień indeksu albo główny indeks
  }
  return WriteStatus::Ok;
}

void storage::configureGapDetection(boost::rational<int> rInterval, int nullFillCount) {
  rInterval_ = rInterval;
  if (metaData_) metaData_->configureGapDetection(nullFillCount);

  detectStartupState();
}

void storage::detectStartupState() {
  if (!metaData_) return;

  // Pusty magazyn nie moze czytac indeksu osieroconego przez starsza wersje silnika.
  // Numeru tamtej sesji nie znamy; archiwizacja odbywa sie teraz przy zamknieciu.
  // Tylko przy starcie planu: do #707 samo `open` w xtrdb kasowalo indeks strumienia VOLATILE.
  if (recordsCount_ == 0 && !metaData_->isEmpty()) {
    if (refFromCaller_) (*metaData_).reset();
    return;
  }

  if (!metaData_->gapDetectionEnabled()) return;

  // Fresh start with no previous records - nothing to gap from
  if (metaData_->isEmpty()) return;

  // Existing data: compute gap since data file was last written
  std::error_code ec;
  if (!std::filesystem::exists(paths_.storageFile(), ec) || rInterval_.numerator() <= 0) return;

  auto lastWriteFT = std::filesystem::last_write_time(paths_.storageFile(), ec);
  if (ec) return;

  auto lastWriteSC     = std::chrono::file_clock::to_sys(lastWriteFT);
  auto now             = std::chrono::system_clock::now();
  const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - lastWriteSC).count();
  if (elapsedNs <= 0) return;

  const auto intervalNs =
      static_cast<int64_t>(static_cast<double>(rInterval_.numerator()) / rInterval_.denominator() * 1'000'000'000.0);
  if (intervalNs <= 0) return;

  const auto gapDuration = static_cast<size_t>(elapsedNs / intervalNs);
  if (gapDuration > 0) metaData_->onTransmissionGap(gapDuration);
}

boost::rational<int> storage::getSamplingInterval() const { return rInterval_; }

}  // namespace rdb
