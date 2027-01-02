#include "rdb/metaData.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <memory>
#include <ranges>

#include <system_error>
#include <utility>

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include "rdb/bitsetCodec.hpp"
#include "rdb/rleSegment.hpp"
#include "rdb/storageRotation.hpp"

namespace rdb {

namespace {
size_t entrySizeOf(const Descriptor &descriptor) {
  return sizeof(uint8_t) + (2 * sizeof(size_t)) + packedByteCount(descriptor.size());
}
}  // namespace

// ── Private helpers ──────────────────────────────────────────────────

void metaData::createNullBitsetTemplate() {
  currentEntry_.nullBitset.resize(descriptorRef_->size(), false);
  currentEntry_.recordCount = 0;
}

void metaData::flushCurrentEntry() {
  if (initializationError()) return;
  flushPendingEntry();
}

void metaData::flushPendingEntry() {
  if (currentEntry_.recordCount > 0) {
    if (tail_.shouldOverwrite()) {
      store_.overwriteLast(currentEntry_);
    } else {
      store_.appendEntry(currentEntry_);
    }
    committedRecordCount_ += currentEntry_.recordCount;
    tail_.markWritten(currentEntry_.recordCount);
    currentEntry_.recordCount = 0;
  }
}

void metaData::loadIndex() {
  const auto &allEntries = store_.readAll();
  if (initializationError()) return;

  committedRecordCount_ = sumNonGapRecords(allEntries);
  // Jak po flushPendingEntry(): dopiero dopisanie rekordu o tym samym wzorcu wciągnie
  // ostatni segment do currentEntry_. Po korekcie wcześniejszego rekordu możemy już
  // mieć własny, jeszcze niezapisany segment.
  tail_.reset();
  if (currentEntry_.recordCount == 0 && !allEntries.empty() && !allEntries.back().isGap) {
    currentEntry_.nullBitset = allEntries.back().nullBitset;
    tail_.markWritten(allEntries.back().recordCount);
  }
}

std::pair<std::optional<size_t>, size_t> metaData::locateRecord(size_t recordIndex) const {
  if (recordIndex < committedRecordCount_) {
    if (const size_t segment = store_.entryOf(recordIndex); segment < store_.entryCount())
      return {segment, recordIndex - store_.firstRecordOf(segment)};
    // committedRecordCount_ liczony jest z tych samych wpisow (loadIndex, rewrite) i utrzymywany
    // przyrostowo przez ten obiekt - rozjazd jest bledem w kodzie indeksu, nie stanem danych.
    rdb::fatal("metaData: committedRecordCount_ inconsistent with on-disk entries");
  }

  // Warunek wstepny wolajacych: onRecordModified() i nullBitsetFor() sprawdzaja zakres przed
  // wywolaniem, a getNullBitset() wolany wprost z indeksem spoza zakresu to blad wolajacego.
  RDB_ASSERT(recordIndex < committedRecordCount_ + currentEntry_.recordCount,
             "recordIndex {} out of range in metaData::locateRecord (records: {})", recordIndex,
             committedRecordCount_ + currentEntry_.recordCount);
  return {std::nullopt, recordIndex - committedRecordCount_};
}

// ── Construction / destruction ───────────────────────────────────────

metaData::metaData(const Descriptor &descriptor, std::string metaFilePath, const bool readOnly)
    : store_(std::move(metaFilePath), entrySizeOf(descriptor)),
      descriptorRef_(std::make_shared<Descriptor>(descriptor)) {
  createNullBitsetTemplate();
  loadIndex();
  if (readOnly) {
    store_.abandon();
    return;
  }
  store_.removeLeftovers();
  if (!store_.empty() && !store_.fileExists()) store_.saveHeader();
}

metaData::metaData(const Descriptor &descriptor, InMemoryIndex /*inMemory*/)
    : store_(kInMemoryIndex, entrySizeOf(descriptor)),
      descriptorRef_(std::make_shared<Descriptor>(descriptor)) {
  createNullBitsetTemplate();
}

metaData::~metaData() {
  // W destruktorze obowiazuje stan klasy bazowej; normalny flush zachowuje dispatch wirtualny.
  if (metaData::initializationError()) return;
  flushPendingEntry();
  store_.settle();
}

void metaData::abandonFile() { store_.abandon(); }

// ── Core update interface ────────────────────────────────────────────

void metaData::onRecordAppended(const std::vector<bool> &nullBitsetParam) {
  if (currentEntry_.nullBitset == nullBitsetParam && (currentEntry_.recordCount > 0 || tail_.hasPending())) {
    if (currentEntry_.recordCount == 0) {
      // Re-absorb last committed entry for lazy extension (lazy overwrite)
      currentEntry_.recordCount = tail_.committedCount;
      committedRecordCount_ -= tail_.committedCount;
      tail_.markDirty();
    }
    currentEntry_.recordCount++;
  } else {
    tail_.clearPending();
    flushCurrentEntry();
    currentEntry_.nullBitset  = nullBitsetParam;
    currentEntry_.recordCount = 1;
  }
}

Result<> metaData::onRecordModified(size_t recordIndex, const std::vector<bool> &nullBitsetParam) {
  // Rekord, ktorego indeks nie zna, ma w pliku danych - storage liczy rekordy z rozmiaru pliku
  // danych, a indeks z pliku .meta. Rozjazd bywa skutkiem usuniecia albo obciecia .meta poza
  // silnikiem, wiec wraca jako blad, nie konczy procesu.
  if (recordIndex >= totalRecords())
    return fail(Errc::Logic, fmt::format("recordIndex {} out of range in metaData::onRecordModified (records: {})", recordIndex,
                                         totalRecords()));
  auto [segIdx, offset]     = locateRecord(recordIndex);
  const bool inCurrentEntry = !segIdx.has_value();

  if (inCurrentEntry) {
    if (currentEntry_.nullBitset == nullBitsetParam) return {};

    auto parts         = splitSegment(currentEntry_, offset, nullBitsetParam);
    IndexRecord newCur = parts.back();
    parts.pop_back();

    bool isFirst = true;
    for (const auto &part : parts) {
      if (isFirst && tail_.shouldOverwrite()) {
        store_.overwriteLast(part);  // replace stale on-disk entry, not append after it
      } else {
        store_.appendEntry(part);
      }
      committedRecordCount_ += part.recordCount;
      isFirst = false;
    }

    tail_.reset();
    currentEntry_ = newCur;
    return {};
  }

  auto allEntries = store_.readAll();
  // Gdy ostatni wpis na dysku jest przestarzały (został wciągnięty do currentEntry_
  // mechanizmem lazy overwrite), usuń go przed rewrite - w przeciwnym razie
  // logicznie nadpisany wpis zostałby utrwalony i policzony podwójnie.
  if (tail_.shouldOverwrite() && !allEntries.empty()) allEntries.pop_back();

  auto &seg = allEntries[*segIdx];
  if (seg.nullBitset == nullBitsetParam) return {};

  auto replacement = splitSegment(seg, offset, nullBitsetParam);
  allEntries.erase(allEntries.begin() + static_cast<std::ptrdiff_t>(*segIdx));
  allEntries.insert(allEntries.begin() + static_cast<std::ptrdiff_t>(*segIdx), replacement.begin(), replacement.end());

  RDB_TRY(store_.rewrite(allEntries));
  loadIndex();  // rewrite odświeżył cache, więc nie czytamy pliku ponownie
  return {};
}

void metaData::foldRecordsBefore(const size_t firstRetained) { store_.foldRecordsBefore(firstRetained); }

// ── Query interface ──────────────────────────────────────────────────

std::vector<bool> metaData::getNullBitset(size_t recordIndex) const {
  auto [segIdx, offset] = locateRecord(recordIndex);
  if (!segIdx) return currentEntry_.nullBitset;
  return store_.readAll()[*segIdx].nullBitset;
}

std::vector<bool> metaData::nullBitsetFor(size_t recordIndex) const {
  if (recordIndex < totalRecords()) return getNullBitset(recordIndex);
  return std::vector<bool>(descriptorRef_->size(), false);
}

size_t metaData::totalRecords() const { return committedRecordCount_ + currentEntry_.recordCount; }

std::vector<metaData::IndexRecord> metaData::segments() const {
  auto result = store_.readAll();
  if (tail_.shouldOverwrite() && !result.empty()) result.pop_back();
  if (currentEntry_.recordCount > 0) result.push_back(currentEntry_);
  return result;
}

// ── Transmission-gap interface ───────────────────────────────────────

void metaData::onTransmissionGap(size_t gapDuration) {
  flushCurrentEntry();
  tail_.reset();

  IndexRecord gapMarker{
      .nullBitset = std::vector<bool>(descriptorRef_->size(), true), .recordCount = gapDuration, .isGap = true};
  store_.appendEntry(gapMarker);
}

bool metaData::isGapBefore(size_t recordIndex) const {
  if (recordIndex == 0) return false;

  size_t cumulative = 0;
  for (const auto &e : store_.readAll()) {
    if (e.isGap) {
      if (cumulative == recordIndex) return true;
      continue;
    }
    cumulative += e.recordCount;
  }
  return false;
}

bool metaData::isEmpty() const { return totalRecords() == 0; }

Result<> metaData::rotate(int percounter, const bool reopen) {
  flushCurrentEntry();
  store_.settle();  // archiwum nie dostanie juz brakujacych wpisow
  if (percounter >= 0 && !store_.empty()) {
    std::string rotatedPath = std::format("{}.old{}", store_.path(), percounter);
    std::error_code ec;
    const bool exists = std::filesystem::exists(store_.path(), ec);
    if (ec) SPDLOG_ERROR("metaData::rotate: checking '{}' failed: {}", store_.path(), ec.message());
    if (ec || (exists && !rotateStorageFile(store_.path(), rotatedPath))) {
      // Nie obcinamy niezarchiwizowanego indeksu przez reset(). Zamkniecie nie rzuca,
      // a dalsza praca musi dostac blad zamiast pozornego sukcesu rotacji.
      if (reopen) return fail(Errc::IO, std::format("metaData::rotate: rotation to '{}' failed", rotatedPath), EIO);
      abandonFile();
      return {};
    }
  }
  if (reopen)
    reset();
  else
    abandonFile();
  return {};
}

void metaData::reset() {
  createNullBitsetTemplate();
  committedRecordCount_ = 0;
  tail_.reset();
  gapDetector_.resetCounters();
  store_.saveHeader();
}

// ── Gap-detection state machine (przejęte od storage) ────────────────

void metaData::configureGapDetection(int nullFillCount) { gapDetector_.configure(nullFillCount); }

bool metaData::absorbAppend(const std::vector<bool> &nullBitset) {
  if (!gapDetector_.enabled()) return false;

  const bool isAllNull = !nullBitset.empty() && std::ranges::all_of(nullBitset, [](bool b) { return b; });
  const bool absorbed  = gapDetector_.absorb(isAllNull);
  if (!absorbed && !isAllNull) flushPendingGap();
  return absorbed;
}

void metaData::flushPendingGap() {
  if (auto gap = gapDetector_.takePendingGap(); gap > 0) onTransmissionGap(gap);
}

}  // namespace rdb
