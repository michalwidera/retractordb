#include "rdb/metaIndexStore.hpp"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <optional>
#include <span>
#include <string_view>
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

std::string temporaryName(const std::string_view index, const pid_t process, const int number) {
  return std::format("{}.tmp.{}.{}", index, process, number);
}

/// Czy @p name to nazwa, ktora dla indeksu @p index zbudowalaby temporaryName().
bool isTemporaryName(const std::string_view name, const std::string_view index) {
  const std::string prefix = std::format("{}.tmp.", index);
  if (!name.starts_with(prefix)) return false;
  const char *const end          = name.data() + name.size();
  pid_t process                  = 0;
  int number                     = 0;
  const auto [dot, processError] = std::from_chars(name.data() + prefix.size(), end, process);
  if (processError != std::errc{} || dot == end || process <= 0) return false;
  const auto [last, numberError] = std::from_chars(dot + 1, end, number);
  if (numberError != std::errc{} || last != end || number < 0 || number >= MetaIndexStore::kTemporaryNames) return false;
  return temporaryName(index, process, number) == name;  // odrzuca np. zera wiodace
}

/// Podmiana zapisuje plik od naglowka, wiec przerwana zostawia jego poczatek: zera do kHeaderSize albo do konca pliku.
bool beginsLikeIndex(const std::string &path) {
  const StorageFd in(path, O_RDONLY);
  if (!in.isOpen()) return false;
  std::array<std::byte, kHeaderSize> header{};
  const ssize_t length = in.readAt(header, 0);
  return length >= 0 && std::ranges::all_of(header, [](const std::byte b) { return b == std::byte{0}; });
}

}  // namespace

MetaIndexStore::MetaIndexStore(std::string metaFilePath, size_t entrySize)
    : metaFilePath_(std::move(metaFilePath)),
      entrySize_(entrySize),
      tail_(headerBytes(), entrySize) {}

MetaIndexStore::MetaIndexStore(InMemoryIndex /*inMemory*/, size_t entrySize) : MetaIndexStore(std::string{}, entrySize) {
  inMemory_ = true;
}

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
  if (!tail_.inSync()) {
    catchUp();
    return;
  }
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
    catchUp();
    return;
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

void MetaIndexStore::removeLeftovers() const {
  if (metaFilePath_.empty() || initializationError_) return;
  const std::filesystem::path index(metaFilePath_);
  const std::string name = index.filename().string();
  const auto directory   = index.has_parent_path() ? index.parent_path() : std::filesystem::path(".");
  std::error_code ec;
  for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
    if (!isTemporaryName(it->path().filename().string(), name)) continue;
    std::error_code failed;  // osobny: blad jednego pliku nie konczy przegladu
    if (it->symlink_status(failed).type() != std::filesystem::file_type::regular) continue;
    const std::string leftover = it->path().string();
    if (!beginsLikeIndex(leftover)) continue;
    if (std::filesystem::remove(leftover, failed))
      SPDLOG_WARN("MetaIndexStore: removed {} left by an interrupted rewrite", leftover);
    else if (failed)
      SPDLOG_ERROR("MetaIndexStore: cannot remove {} left by an interrupted rewrite: {}", leftover, failed.message());
  }
}

Result<> MetaIndexStore::rewrite(const std::vector<IndexRecord> &entries) {
  if (inert()) return {};
  if (inMemory_) {
    adopt(entries);  // kopia: wolajacy moze podac readAll()
    return {};
  }
  std::string tmpPath;
  std::error_code ec;
  {
    // O_EXCL: pod kazda nazwa moze lezec cudzy plik, takze zrodlo tego samego planu (#739).
    std::optional<StorageFd> out;
    int openErr = EEXIST;
    for (int number = 0; openErr == EEXIST && number < kTemporaryNames; ++number) {
      tmpPath = temporaryName(metaFilePath_, ::getpid(), number);
      out.emplace(tmpPath, O_WRONLY | O_CREAT | O_EXCL);
      openErr = out->isOpen() ? 0 : errno;
    }
    if (!out || !out->isOpen())
      return fail(Errc::IO, "MetaIndexStore::rewrite: cannot open " + tmpPath, openErr != 0 ? openErr : EIO);
    std::vector<std::byte> content;
    content.reserve(kHeaderSize + (entries.size() * entrySize_));
    std::ranges::copy(headerBytes(), std::back_inserter(content));
    for (const auto &rec : entries)
      std::ranges::copy(rec.serialize(), std::back_inserter(content));
    if (!out->write(content)) {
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
