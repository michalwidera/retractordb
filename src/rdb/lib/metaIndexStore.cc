#include "rdb/metaIndexStore.hpp"

#include <fcntl.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <span>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "rdb/storageFile.hpp"

namespace rdb {

namespace {

// Naglowek pliku `.meta`: 8 bajtow ZAREZERWOWANYCH, zapisywanych jako zero.
// Do 2026-09-02 nioslo to czas utworzenia; pole wycofane, bo nikt go nie odczytywal.
// Bajty zostaja: kHeaderSize wchodzi we wszystkie offsety wpisow, stare pliki maja
// pozostac czytelne, a oracle bramek badawczych adresuja wpisy od stalego offsetu 8.
constexpr size_t kHeaderSize = sizeof(int64_t);

// Pliki `.meta` otwiera StorageFd, czyli bez podazania za dowiazaniem (#374).
std::vector<std::byte> headerBytes() { return std::vector<std::byte>(kHeaderSize, std::byte{0}); }

}  // namespace

MetaIndexStore::MetaIndexStore(std::string metaFilePath, size_t entrySize)
    : metaFilePath_(std::move(metaFilePath)),
      entrySize_(entrySize),
      tail_(headerBytes(), entrySize) {}

MetaIndexStore::MetaIndexStore(InMemoryIndex, size_t entrySize) : MetaIndexStore(std::string{}, entrySize) { inMemory_ = true; }

bool MetaIndexStore::fileExists() const {
  std::error_code ec;
  return !metaFilePath_.empty() && std::filesystem::exists(metaFilePath_, ec);
}

void MetaIndexStore::remember(IndexRecord entry) const {
  const size_t before = recordEnds_.empty() ? 0 : recordEnds_.back();
  recordEnds_.push_back(before + (entry.isGap ? 0 : entry.recordCount));
  entriesCache_.push_back(std::move(entry));
}

void MetaIndexStore::adopt(std::vector<IndexRecord> entries) {
  entriesCache_.clear();
  recordEnds_.clear();
  for (auto &entry : entries)
    remember(std::move(entry));
  cacheValid_ = true;
}

void MetaIndexStore::catchUp() {
  tail_.catchUp(metaFilePath_, entriesCache_.size(), [this](const size_t entry) { return entriesCache_[entry].serialize(); });
}

void MetaIndexStore::settle() {
  if (metaFilePath_.empty()) return;
  tail_.settle(metaFilePath_, entriesCache_.size(), [this](const size_t entry) { return entriesCache_[entry].serialize(); });
}

void MetaIndexStore::saveHeader() {
  if (inert()) return;
  entriesCache_.clear();
  recordEnds_.clear();
  cacheValid_ = true;
  if (inMemory_) return;
  const StorageFd out(metaFilePath_, O_WRONLY | O_CREAT | O_TRUNC);
  if (out.isOpen() && out.write(headerBytes()))
    tail_.matches(0);
  else
    tail_.fellBehind(0, metaFilePath_);
}

const std::vector<IndexRecord> &MetaIndexStore::readAll() const {
  if (cacheValid_) return entriesCache_;

  entriesCache_.clear();
  recordEnds_.clear();
  cacheValid_ = true;
  if (metaFilePath_.empty()) return entriesCache_;

  const StorageFd in(metaFilePath_, O_RDONLY);
  if (!in.isOpen()) return entriesCache_;

  const off_t fileSize = in.size();
  if (fileSize <= 0 || std::cmp_less_equal(fileSize, kHeaderSize)) {
    tail_.matches(0, fileSize >= 0 && std::cmp_less(fileSize, kHeaderSize));
    return entriesCache_;
  }

  const auto payloadSize = static_cast<size_t>(fileSize) - kHeaderSize;
  if (payloadSize % entrySize_ != 0)
    SPDLOG_WARN("MetaIndexStore: unexpected payload alignment (payloadSize={}, entrySize={})", payloadSize, entrySize_);

  std::vector<std::byte> fileData(payloadSize);
  (void)in.readAt(fileData, static_cast<off_t>(kHeaderSize));

  std::span<const std::byte> remaining(fileData);
  while (remaining.size() >= entrySize_) {
    auto entry = IndexRecord::deserialize(remaining.subspan(0, entrySize_));
    if (!entry) {
      initializationError_ = Error(Errc::IO, entry.error().message() + " in " + metaFilePath_, EIO);
      entriesCache_.clear();
      recordEnds_.clear();
      return entriesCache_;
    }
    remember(std::move(*entry));
    remaining = remaining.subspan(entrySize_);
  }

  tail_.matches(entriesCache_.size(), !remaining.empty());
  return entriesCache_;
}

size_t MetaIndexStore::entryOf(const size_t recordIndex) const {
  // Koniec przerwy rowna sie koncowi wpisu przed nia, wiec pierwszy koniec za recordIndex nalezy do wpisu z rekordami.
  return static_cast<size_t>(std::ranges::upper_bound(recordEnds_, recordIndex) - recordEnds_.begin());
}

size_t MetaIndexStore::firstRecordOf(const size_t entry) const { return entry == 0 ? 0 : recordEnds_[entry - 1]; }

// Pamiec dostaje wpis przed plikiem i niezaleznie od niego: metaData liczy rekordy sama, wiec wpis pominiety
// po bledzie zapisu rozszedlby sie z jej licznikiem (#700).
void MetaIndexStore::appendEntry(const IndexRecord &entry) {
  if (inert()) return;
  if (!cacheValid_) (void)readAll();
  remember(entry);
  if (inMemory_) return;
  if (!tail_.inSync()) return catchUp();
  const StorageFd out(metaFilePath_, O_WRONLY | O_CREAT | O_APPEND);
  if (out.isOpen() && out.write(entry.serialize()))
    tail_.appended();
  else
    tail_.fellBehind(tail_.intactEntries(), metaFilePath_);
}

void MetaIndexStore::overwriteLast(const IndexRecord &entry) {
  if (inert()) return;
  if (!cacheValid_) (void)readAll();
  if (entriesCache_.empty()) return;
  // Przypisanie w miejscu, nie remember(): ta sciezka biegnie co rekord, dopoki uklad NULL sie nie zmienia, i nie
  // moze za kazdym razem alokowac bitsetu.
  const size_t before  = entriesCache_.size() - 1;
  entriesCache_.back() = entry;
  recordEnds_.back()   = firstRecordOf(before) + (entry.isGap ? 0 : entry.recordCount);
  if (inMemory_) return;
  if (!tail_.inSync()) {
    tail_.changedFrom(before);
    return catchUp();
  }
  const StorageFd f(metaFilePath_, O_RDWR);
  const off_t fileSize = f.isOpen() ? f.size() : -1;
  if (std::cmp_less(fileSize, kHeaderSize + entrySize_) ||
      !f.writeAt(entry.serialize(), fileSize - static_cast<off_t>(entrySize_)))
    tail_.fellBehind(before, metaFilePath_);
}

void MetaIndexStore::foldRecordsBefore(const size_t firstRetained) {
  const size_t total = entriesCache_.size();
  if (inert() || total < std::max(kMinFoldedEntries, nextFoldEntries_)) return;

  // Ostatni wpis zostaje zawsze: metaData moze go jeszcze wydluzyc (lazy overwrite).
  size_t needless = std::min(entryOf(firstRetained), total - 1);
  while (needless > 0 && entriesCache_[needless - 1].isGap)
    --needless;
  if (needless < std::max(kMinFoldedEntries, total - needless)) return;

  std::vector<IndexRecord> folded;
  folded.reserve(total - needless + 1);
  // Wzorzec samych NULL, jak dla kazdego rekordu, ktorego magazyn nie ma (storage::read). Przerwy sprzed
  // pierwszego rekordu nie zostawiaja wpisu z zerem rekordow.
  if (const size_t records = recordEnds_[needless - 1]; records > 0)
    folded.push_back({.nullBitset = std::vector<bool>(entriesCache_.back().nullBitset.size(), true), .recordCount = records});
  folded.insert(folded.end(), entriesCache_.begin() + static_cast<std::ptrdiff_t>(needless), entriesCache_.end());

  const auto rewritten = rewrite(folded);
  if (!rewritten) SPDLOG_ERROR("MetaIndexStore: index of removed records stays unfolded: {}", rewritten.error().message());
  nextFoldEntries_ = rewritten ? 0 : 2 * total;
}

Result<> MetaIndexStore::rewrite(const std::vector<IndexRecord> &entries) {
  if (inert()) return {};
  if (inMemory_) {
    adopt(entries);  // kopia: wolajacy moze podac readAll()
    return {};
  }
  const std::string tmpPath = std::format("{}.tmp", metaFilePath_);
  std::error_code ec;
  {
    const StorageFd out(tmpPath, O_WRONLY | O_CREAT | O_TRUNC);
    if (const int err = errno; !out.isOpen())
      return fail(Errc::IO, "MetaIndexStore::rewrite: cannot open " + tmpPath, err != 0 ? err : EIO);
    std::vector<std::byte> content;
    content.reserve(kHeaderSize + (entries.size() * entrySize_));
    std::ranges::copy(headerBytes(), std::back_inserter(content));
    for (const auto &rec : entries)
      std::ranges::copy(rec.serialize(), std::back_inserter(content));
    if (!out.write(content)) {
      const int err = errno != 0 ? errno : EIO;
      std::filesystem::remove(tmpPath, ec);
      return fail(Errc::IO, "MetaIndexStore::rewrite: cannot write " + tmpPath, err);
    }
  }
  // Do #511 nieudana podmiana rzucala filesystem_error; plik na dysku i cache zostaja wtedy w
  // stanie sprzed wywolania, a wolajacy dostaje blad zamiast cichego sukcesu.
  std::filesystem::rename(tmpPath, metaFilePath_, ec);
  if (ec) {
    const int err           = ec.value();
    const std::string cause = ec.message();
    std::filesystem::remove(tmpPath, ec);
    return fail(Errc::IO, std::format("MetaIndexStore::rewrite: cannot replace {}: {}", metaFilePath_, cause), err);
  }
  adopt(entries);  // kopia: wolajacy moze podac readAll()
  tail_.matches(entriesCache_.size());
  return {};
}

}  // namespace rdb
