#include <gtest/gtest.h>

#include "logCapture.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/entryTail.hpp"
#include "rdb/metaData.hpp"
#include "rdbResult.hpp"
#include "syscallWrap.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Dysk, na ktorym zostalo g_disk_room bajtow: zapis miesci sie w calosci, w czesci albo konczy sie ENOSPC (#700).
// Wartosc ujemna wylacza ograniczenie.
static thread_local ssize_t g_disk_room = -1;

// Proces ginie w trakcie zapisu, zaraz po bajtach, na ktore starczylo g_disk_room (#739).
static thread_local bool g_die_in_write = false;
static constexpr int kDiedInWrite       = 42;

static size_t takeDiskRoom(const size_t count) {
  const size_t granted = std::min(count, static_cast<size_t>(g_disk_room));
  g_disk_room -= static_cast<ssize_t>(granted);
  if (granted == 0) errno = ENOSPC;
  return granted;
}

extern "C" {
ssize_t __real_write(int fd, const void *buf, size_t count);
ssize_t __real_pwrite(int fd, const void *buf, size_t count, off_t offset);

ssize_t __wrap_write(int fd, const void *buf, size_t count) {
  if (g_disk_room < 0) return __real_write(fd, buf, count);
  const size_t granted = takeDiskRoom(count);
  if (g_die_in_write) {
    const bool written = granted == 0 || std::cmp_equal(__real_write(fd, buf, granted), granted);
    ::_exit(written ? kDiedInWrite : 1);
  }
  return granted == 0 ? -1 : __real_write(fd, buf, granted);
}

ssize_t __wrap_pwrite(int fd, const void *buf, size_t count, off_t offset) {
  if (g_disk_room < 0) return __real_pwrite(fd, buf, count, offset);
  const size_t granted = takeDiskRoom(count);
  return granted == 0 ? -1 : __real_pwrite(fd, buf, granted, offset);
}
}

RDB_WRAP_SYSCALL(ssize_t, write, (int fd, const void *buf, size_t count), (fd, buf, count));
RDB_WRAP_SYSCALL(ssize_t, pwrite, (int fd, const void *buf, size_t count, off_t offset), (fd, buf, count, offset));

// Nazwa pliku tymczasowego podmiany indeksu (metaindexstore.meta-index-store.12).
static std::string temporaryName(const std::string &index, const pid_t process, const int number) {
  return index + ".tmp." + std::to_string(process) + "." + std::to_string(number);
}

// Pliki tymczasowe indeksu i wszystko, co ma podobna nazwe.
static std::vector<std::string> temporaryFiles(const std::string &index) {
  std::vector<std::string> found;
  for (const auto &entry : std::filesystem::directory_iterator("."))
    if (const auto name = entry.path().filename().string(); name.starts_with(index + ".tmp")) found.push_back(name);
  std::ranges::sort(found);
  return found;
}

// Zajmuje kazda nazwe, pod ktora ten proces moglby utworzyc plik tymczasowy, wiec podmiana konczy sie bledem takze
// u roota w kontenerze CI.
struct TakenTemporaryNames {
  const std::string index;
  explicit TakenTemporaryNames(std::string indexFile) : index(std::move(indexFile)) {
    for (int number = 0; number < rdb::MetaIndexStore::kTemporaryNames; ++number)
      std::filesystem::create_directory(temporaryName(index, ::getpid(), number));
  }
  ~TakenTemporaryNames() { release(); }
  TakenTemporaryNames(const TakenTemporaryNames &)            = delete;
  TakenTemporaryNames &operator=(const TakenTemporaryNames &) = delete;
  void release() const {
    for (int number = 0; number < rdb::MetaIndexStore::kTemporaryNames; ++number)
      std::filesystem::remove(temporaryName(index, ::getpid(), number));
  }
};

struct MetaTestFixture : public ::testing::Test {
  const std::string metaFile = "test_metaData.meta";
  void TearDown() override { std::remove(metaFile.c_str()); }
};

TEST_F(MetaTestFixture, header_lazy_tail_and_gap_have_exact_bytes_after_reopen) {
  // covers: metadata.meta-data.4~1, metadata.meta-data.5~2, metadata.meta-data.6~1, metadata.meta-data.7~1
  // covers: metadata.meta-data.8~1, metadata.meta-data.11~1, metadata.meta-data.13~1, metadata.meta-data.16~1
  // covers: metadata.meta-data.17~1, metadata.disk-tail-state.2~1, metadata.disk-tail-state.3~1, metadata.disk-tail-state.4~1
  // covers: metadata.disk-tail-state.5~1
  const rdb::Descriptor descriptor{{"a", 4, 1, rdb::INTEGER}, {"b", 4, 1, rdb::INTEGER}};
  const std::vector<bool> a{true, false};
  const std::vector<bool> b{false, true};
  const auto bytes = [&] {
    std::ifstream input(metaFile, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  std::string expected(8, '\0');
  const auto appendFrame = [&](bool gap, size_t count, char bits) {
    expected.push_back(gap ? 1 : 0);
    expected.append(reinterpret_cast<const char *>(&count), sizeof(count));
    const size_t bitCount = 2;
    expected.append(reinterpret_cast<const char *>(&bitCount), sizeof(bitCount));
    expected.push_back(bits);
  };
  {
    rdb::metaData meta(descriptor, metaFile);
    EXPECT_EQ(bytes(), expected);
    meta.onRecordAppended(a);
    EXPECT_EQ(bytes(), expected);
    meta.flushCurrentEntry();
    appendFrame(false, 1, 1);
    EXPECT_EQ(bytes(), expected);
    meta.onRecordAppended(a);
    EXPECT_EQ(bytes(), expected) << "rozszerzenie pozostaje lazy do flushu";
    meta.onRecordAppended(b);
    expected.resize(8);
    appendFrame(false, 2, 1);
    EXPECT_EQ(bytes(), expected);
    meta.onTransmissionGap(7);
    appendFrame(false, 1, 2);
    appendFrame(true, 7, 3);
    EXPECT_EQ(bytes(), expected);
    meta.onRecordAppended(a);
  }
  appendFrame(false, 1, 1);
  EXPECT_EQ(bytes(), expected);
  {
    rdb::metaData reopened(descriptor, metaFile);
    ASSERT_FALSE(reopened.initializationError());
    EXPECT_EQ(bytes(), expected) << "otwarcie musi zachować także ostatni segment";
    EXPECT_EQ(reopened.totalRecords(), 4U);
    EXPECT_EQ(reopened.getNullBitset(0), a);
    EXPECT_EQ(reopened.getNullBitset(1), a);
    EXPECT_EQ(reopened.getNullBitset(2), b);
    EXPECT_EQ(reopened.getNullBitset(3), a);
    EXPECT_TRUE(reopened.isGapBefore(3));
    EXPECT_FALSE(reopened.isGapBefore(0));
    EXPECT_EQ(reopened.nullBitsetFor(4), (std::vector<bool>{false, false}));
  }
  EXPECT_EQ(bytes(), expected) << "zamknięcie bez zmian nie dopisuje ostatniego segmentu";
}

TEST_F(MetaTestFixture, reopen_extends_last_run_once_and_never_across_a_gap) {
  // covers: metadata.meta-data.5~2, metadata.meta-data.16~1
  const rdb::Descriptor descriptor{{"a", 4, 1, rdb::INTEGER}};
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({true});
  }
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({true});
    const auto pending = meta.segments();
    ASSERT_EQ(pending.size(), 1U);
    EXPECT_EQ(pending.front().recordCount, 2U);
    EXPECT_EQ(meta.totalRecords(), 2U);
    meta.onRecordAppended({false});
    meta.onTransmissionGap(7);
  }
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({false});
  }
  rdb::metaData meta(descriptor, metaFile);
  const auto entries = meta.segments();
  ASSERT_EQ(entries.size(), 4U);
  EXPECT_EQ(meta.totalRecords(), 4U);
  EXPECT_EQ(entries[0].recordCount, 2U);
  EXPECT_EQ(entries[1].recordCount, 1U);
  EXPECT_TRUE(entries[2].isGap);
  EXPECT_EQ(entries[2].recordCount, 7U);
  EXPECT_EQ(entries[3].recordCount, 1U);
  EXPECT_TRUE(meta.isGapBefore(3));
  EXPECT_EQ(meta.getNullBitset(1), std::vector<bool>{true});
  EXPECT_EQ(meta.getNullBitset(2), std::vector<bool>{false});
  EXPECT_EQ(meta.getNullBitset(3), std::vector<bool>{false});
}

TEST_F(MetaTestFixture, reopen_then_edit_and_extend_last_run) {
  // covers: metadata.meta-data.2~1, metadata.meta-data.5~2
  const rdb::Descriptor descriptor{{"a", 4, 1, rdb::INTEGER}};
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({true});
  }
  {
    rdb::metaData meta(descriptor, metaFile);
    ASSERT_RDB_OK(meta.onRecordModified(0, {false}));
    meta.onRecordAppended({false});
  }
  rdb::metaData reopened(descriptor, metaFile);
  const auto entries = reopened.segments();
  ASSERT_EQ(entries.size(), 1U);
  EXPECT_EQ(entries.front().recordCount, 2U);
  EXPECT_EQ(entries.front().nullBitset, std::vector<bool>{false});
}

TEST_F(MetaTestFixture, reset_keeps_gap_detection_but_discards_tail_and_pending_gap) {
  // covers: metadata.meta-data.9~1, metadata.meta-data.10~1, metadata.meta-data.18~1, metadata.disk-tail-state.1~1
  const rdb::Descriptor descriptor{{"a", 4, 1, rdb::INTEGER}};
  rdb::metaData meta(descriptor, metaFile);
  meta.configureGapDetection(1);
  EXPECT_FALSE(meta.absorbAppend({true}));
  meta.onRecordAppended({true});
  meta.flushCurrentEntry();
  EXPECT_TRUE(meta.absorbAppend({true}));
  meta.reset();
  meta.flushPendingGap();
  EXPECT_TRUE(meta.gapDetectionEnabled());
  EXPECT_TRUE(meta.isEmpty());
  EXPECT_TRUE(meta.segments().empty());
  EXPECT_EQ(std::filesystem::file_size(metaFile), 8U);
  EXPECT_FALSE(meta.absorbAppend({true}));
  meta.onRecordAppended({true});
  EXPECT_TRUE(meta.absorbAppend({true}));
  EXPECT_FALSE(meta.absorbAppend({false}));
  meta.onRecordAppended({false});
  EXPECT_EQ(meta.totalRecords(), 2U);
  const auto entries = meta.segments();
  ASSERT_EQ(entries.size(), 3U);
  EXPECT_TRUE(entries[1].isGap);
  EXPECT_EQ(entries[1].recordCount, 1U);
}

TEST_F(MetaTestFixture, failed_rewrite_preserves_file_bytes_errno_and_the_live_index) {
  // covers: metadata.meta-data.2~1
  const rdb::Descriptor descriptor{{"a", 4, 1, rdb::INTEGER}};
  const auto bytes = [&] {
    std::ifstream input(metaFile, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({true});
    meta.onRecordAppended({true});
    meta.onRecordAppended({false});
    meta.flushCurrentEntry();
    const auto original = bytes();
    const TakenTemporaryNames taken(metaFile);
    const auto result = meta.onRecordModified(0, {false});
    ASSERT_RDB_ERROR(result, rdb::Errc::IO);
    EXPECT_EQ(result.error().err(), EEXIST);
    EXPECT_EQ(bytes(), original);
    EXPECT_EQ(meta.totalRecords(), 3U);
    EXPECT_EQ(meta.getNullBitset(0), std::vector<bool>{true});
    EXPECT_EQ(meta.getNullBitset(2), std::vector<bool>{false});
  }
  rdb::metaData reopened(descriptor, metaFile);
  EXPECT_EQ(reopened.totalRecords(), 3U);
  EXPECT_EQ(reopened.getNullBitset(0), std::vector<bool>{true});
  EXPECT_EQ(reopened.getNullBitset(2), std::vector<bool>{false});
}

// ── Low-level serialization ──────────────────────────────────────────

TEST(MetaDataIndexRecordTest, test_IndexRecord_serialization) {
  rdb::metaData::IndexRecord original;
  original.recordCount = 42;
  original.nullBitset  = {true, false, true, true, false};

  std::vector<std::byte> serialized = original.serialize();
  const auto deserialized           = rdb::metaData::IndexRecord::deserialize(serialized);
  ASSERT_TRUE(deserialized.has_value());
  EXPECT_EQ(deserialized->recordCount, original.recordCount);
  EXPECT_EQ(deserialized->nullBitset, original.nullBitset);

  // Wpis krotszy niz deklaruje (uszkodzony plik .meta) zwraca blad, bez odczytu poza buforem.
  serialized.pop_back();
  EXPECT_FALSE(rdb::metaData::IndexRecord::deserialize(serialized).has_value());
}

TEST(MetaDataIndexRecordTest, test_IndexRecord_gap_serialization) {
  rdb::metaData::IndexRecord gap;
  gap.isGap       = true;
  gap.recordCount = 5;
  gap.nullBitset  = {true, true};

  auto serialized   = gap.serialize();
  auto deserialized = rdb::metaData::IndexRecord::deserialize(serialized);
  ASSERT_TRUE(deserialized.has_value());
  EXPECT_TRUE(deserialized->isGap);
  EXPECT_EQ(deserialized->recordCount, 5U);
  EXPECT_EQ(deserialized->nullBitset, gap.nullBitset);
}

// ── Uszkodzony bitsetSize w pliku (#421) ────────────────────────────
//
// bitsetSize czytany z .meta jest porownywany z ramka wpisu przed zaokragleniem
// w packedByteCount; SIZE_MAX i SIZE_MAX-6 zawijaly tamto zaokraglenie do 0.

namespace {

// Offset pola bitsetSize we wpisie: flaga (1 B) + recordCount (8 B).
constexpr size_t kBitsetSizeOffset = sizeof(uint8_t) + sizeof(size_t);

std::vector<std::byte> withBitsetSize(std::vector<std::byte> buf, size_t bitsetSize) {
  std::memcpy(buf.data() + kBitsetSizeOffset, &bitsetSize, sizeof(bitsetSize));
  return buf;
}

}  // namespace

TEST(MetaDataIndexRecordTest, deserialize_odrzuca_bitsetSize_spoza_ramki) {
  // covers: indexrecord.index-record.4~1
  rdb::metaData::IndexRecord original;
  original.recordCount  = 7;
  original.nullBitset   = {true, false, true, true, false};
  const auto serialized = original.serialize();  // 1 bajt bitsetu = miejsce na 8 bitow

  for (const size_t bitsetSize : {SIZE_MAX, SIZE_MAX - 6, size_t{1} << 40, size_t{9}}) {
    SCOPED_TRACE(bitsetSize);
    EXPECT_FALSE(rdb::metaData::IndexRecord::deserialize(withBitsetSize(serialized, bitsetSize)).has_value());
  }
}

TEST(MetaDataIndexRecordTest, deserialize_przyjmuje_bitsetSize_na_granicy_ramki) {
  rdb::metaData::IndexRecord original;
  original.recordCount  = 7;
  original.nullBitset   = {true, false, true, true, false};
  const auto serialized = original.serialize();

  const auto same = rdb::metaData::IndexRecord::deserialize(serialized);
  ASSERT_TRUE(same.has_value());
  EXPECT_EQ(same->recordCount, 7U);
  EXPECT_EQ(same->nullBitset, original.nullBitset);

  const auto full = rdb::metaData::IndexRecord::deserialize(withBitsetSize(serialized, 8));
  ASSERT_TRUE(full.has_value());
  EXPECT_EQ(full->nullBitset, (std::vector<bool>{true, false, true, true, false, false, false, false}));
}

TEST_F(MetaTestFixture, otwarcie_uszkodzonego_meta_zwraca_blad_io) {
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({true});
  }  // destruktor zapisuje biezacy wpis
  {
    rdb::metaData meta(descriptor, metaFile);  // kontrola dodatnia
    EXPECT_FALSE(meta.initializationError().has_value());
  }

  constexpr size_t kHeaderSize = sizeof(int64_t);
  ASSERT_GT(std::filesystem::file_size(metaFile), kHeaderSize + kBitsetSizeOffset + sizeof(size_t));
  {
    std::fstream f(metaFile, std::ios::in | std::ios::out | std::ios::binary);
    const size_t corrupt = SIZE_MAX - 6;
    f.seekp(static_cast<std::streamoff>(kHeaderSize + kBitsetSizeOffset));
    f.write(reinterpret_cast<const char *>(&corrupt), sizeof(corrupt));
  }
  const auto readBytes = [&] {
    std::ifstream input(metaFile, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  const std::string before = readBytes();
  {
    rdb::metaData meta(descriptor, metaFile);
    ASSERT_TRUE(meta.initializationError().has_value());
    EXPECT_EQ(meta.initializationError()->code(), rdb::Errc::IO);
    EXPECT_EQ(meta.initializationError()->err(), EIO);
    EXPECT_TRUE(meta.initializationError()->message().contains(metaFile));
  }
  EXPECT_EQ(readBytes(), before) << "odmowa nie moze przepisac uszkodzonego indeksu";
}

// ── onRecordModified: committed-on-disk path (rewriteFile) ──────────
//
// Scenario-6 in usage tests only hits the in-memory (pending) path.
// This test covers the rewriteFile code path triggered when the modified
// record has already been committed to disk by a pattern change.

TEST_F(MetaTestFixture, test_modify_committed_entry_on_disk) {
  // covers: metadata.meta-data.2~1, metadata.meta-data.5~2
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});

  rdb::metaData meta(descriptor, metaFile);
  std::vector<bool> null_   = {true};
  std::vector<bool> noNull_ = {false};

  meta.onRecordAppended(null_);    // rec 0
  meta.onRecordAppended(null_);    // rec 1
  meta.onRecordAppended(null_);    // rec 2
  meta.onRecordAppended(noNull_);  // rec 3 - forces recs 0-2 to disk

  EXPECT_EQ(meta.segments().size(), 2U);

  ASSERT_RDB_OK(meta.onRecordModified(1, noNull_));  // triggers rewriteFile

  EXPECT_EQ(meta.totalRecords(), 4U);
  EXPECT_EQ(meta.getNullBitset(0), null_);
  EXPECT_EQ(meta.getNullBitset(1), noNull_);
  EXPECT_EQ(meta.getNullBitset(2), null_);
  EXPECT_EQ(meta.getNullBitset(3), noNull_);

  // [null_,2] split → [null_,1][noNull_,1][null_,1] + pending [noNull_,1] = 4 segments
  EXPECT_EQ(meta.segments().size(), 4U);
}

// Nieudana podmiana .meta (#511). Do portu rename rzucal filesystem_error, potem przez chwile
// konczyl sie cichym sukcesem - indeks NULL na dysku zostawal stary. Katalog w miejscu pliku
// zatrzymuje rename takze roota w kontenerze CI, w przeciwienstwie do uprawnien.
TEST_F(MetaTestFixture, nieudana_podmiana_meta_wraca_bledem_io) {
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});

  rdb::metaData meta(descriptor, metaFile);
  meta.onRecordAppended({true});
  meta.onRecordAppended({true});
  meta.onRecordAppended({false});                    // rec 0-1 na dysku
  ASSERT_RDB_OK(meta.onRecordModified(0, {false}));  // kontrola dodatnia: ta sama droga przez rewrite

  std::filesystem::remove(metaFile);
  std::filesystem::create_directory(metaFile);
  std::ofstream(metaFile + "/blocker").put('x');

  EXPECT_RDB_ERROR(meta.onRecordModified(1, {false}), rdb::Errc::IO, metaFile);
  EXPECT_EQ(meta.getNullBitset(1), std::vector<bool>{true}) << "stan w pamieci nie moze wyprzedzic dysku";
  EXPECT_EQ(temporaryFiles(metaFile), std::vector<std::string>{});

  meta.abandonFile();
  std::filesystem::remove_all(metaFile);
}

// #696: zajęte nazwy plików tymczasowych blokują zmianę zatwierdzonego segmentu, ale nie odczyt indeksu.
TEST_F(MetaTestFixture, otwarcie_nie_wymaga_podmiany_indeksu) {
  // covers: metadata.meta-data.5~2
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({true});
  }  // destruktor zapisuje biezacy wpis
  const auto before = std::filesystem::file_size(metaFile);

  {
    const TakenTemporaryNames taken(metaFile);
    rdb::metaData meta(descriptor, metaFile);
    EXPECT_FALSE(meta.initializationError());
    EXPECT_EQ(std::filesystem::file_size(metaFile), before);
    EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{true});
    EXPECT_RDB_ERROR(meta.onRecordModified(0, {false}), rdb::Errc::IO, metaFile + ".tmp");
    EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{true});
  }
  EXPECT_EQ(std::filesystem::file_size(metaFile), before);
}

// ── Niepelna koncowka pliku (#696) ──────────────────────────────────
//
// Zapis przerwany w polowie (pelny dysk, zanik zasilania) zostawia w `.meta` poczatek wpisu albo
// naglowka. Otwarcie ma go nie ruszac, a dopisanie za nim przesuneloby wszystkie nastepne wpisy.
// Wzorcem jest indeks bez koncowki po tych samych operacjach: pliki maja byc rowne co do bajtu.

struct TornMetaFixture : public ::testing::Test {
  const rdb::Descriptor descriptor{{"a", 4, 1, rdb::INTEGER}};
  const std::string tornFile      = "test_metaData_torn.meta";
  const std::string controlFile   = "test_metaData_control.meta";
  static constexpr size_t kHeader = sizeof(int64_t);
  static constexpr size_t kEntry  = sizeof(uint8_t) + (2 * sizeof(size_t)) + 1;

  void clean() const {
    for (const auto &file : {tornFile, controlFile}) {
      std::filesystem::remove_all(file);
      for (const auto &temporary : temporaryFiles(file))
        std::filesystem::remove_all(temporary);
    }
  }
  void SetUp() override { clean(); }
  void TearDown() override { clean(); }

  static std::string bytes(const std::string &file) {
    std::ifstream input(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  }
  static void put(const std::string &file, const std::string &content) {
    std::ofstream(file, std::ios::binary | std::ios::trunc) << content;
  }
  // Rekordy 0-2: NULL, NULL, wartosc; opcjonalnie przerwa na koncu.
  std::string intactIndex(const bool endsWithGap) const {
    clean();
    {
      rdb::metaData meta(descriptor, controlFile);
      for (const bool isNull : {true, true, false})
        meta.onRecordAppended({isNull});
      if (endsWithGap) meta.onTransmissionGap(5);
    }
    return bytes(controlFile);
  }
  // Poczatek kolejnego, prawidlowego wpisu.
  static std::string tornEntry(const size_t length) {
    const auto entry = rdb::IndexRecord{.nullBitset = {true}, .recordCount = 9}.serialize();
    return {reinterpret_cast<const char *>(entry.data()), length};
  }
};

TEST_F(TornMetaFixture, otwarcie_czyta_pelne_wpisy_i_nie_zmienia_pliku) {
  // covers: entrytail.entry-tail.4~1
  // covers: metadata.meta-data.5~2, metaindexstore.meta-index-store.6~2
  for (const bool endsWithGap : {false, true}) {
    const std::string intact = intactIndex(endsWithGap);
    ASSERT_EQ(intact.size(), kHeader + ((endsWithGap ? 3 : 2) * kEntry));
    for (size_t length = 1; length < kEntry; ++length) {
      SCOPED_TRACE(testing::Message() << "przerwa na koncu: " << endsWithGap << ", koncowka: " << length << " B");
      const std::string torn = intact + tornEntry(length);
      put(tornFile, torn);
      {
        const rdb::metaData meta(descriptor, tornFile);
        ASSERT_FALSE(meta.initializationError());
        EXPECT_EQ(meta.segments().size(), endsWithGap ? 3U : 2U);
        EXPECT_EQ(meta.totalRecords(), 3U);
        EXPECT_EQ(meta.nullBitsetFor(1), std::vector<bool>{true});
        EXPECT_EQ(meta.nullBitsetFor(2), std::vector<bool>{false});
        EXPECT_EQ(meta.isGapBefore(3), endsWithGap);
      }
      EXPECT_EQ(bytes(tornFile), torn);
    }
  }
}

TEST_F(TornMetaFixture, pierwszy_zapis_usuwa_koncowke) {
  // covers: entrytail.entry-tail.2~1, storagefile.storage-fd.9~1
  // covers: metadata.meta-data.2~1, metadata.meta-data.16~1, metaindexstore.meta-index-store.6~2
  using Operation = void (*)(rdb::metaData &);
  const std::vector<std::pair<const char *, Operation>> operations{
      {"ten sam wzorzec", [](rdb::metaData &m) { m.onRecordAppended({false}); }},
      {"inny wzorzec", [](rdb::metaData &m) { m.onRecordAppended({true}); }},
      {"kazdy rekord z flush",
       [](rdb::metaData &m) {
         for (const bool isNull : {false, true, true, false}) {
           m.onRecordAppended({isNull});
           m.flushCurrentEntry();
         }
       }},
      {"przerwa", [](rdb::metaData &m) { m.onTransmissionGap(4); }},
      {"korekta rekordu", [](rdb::metaData &m) { ASSERT_RDB_OK(m.onRecordModified(0, {false})); }},
      {"purge i dopisanie",
       [](rdb::metaData &m) {
         m.reset();
         m.onRecordAppended({true});
       }},
  };
  for (const bool endsWithGap : {false, true}) {
    const std::string intact = intactIndex(endsWithGap);
    for (const auto &[name, operation] : operations) {
      for (size_t length = 1; length < kEntry; ++length) {
        SCOPED_TRACE(testing::Message() << name << ", przerwa na koncu: " << endsWithGap << ", koncowka: " << length << " B");
        put(controlFile, intact);
        put(tornFile, intact + tornEntry(length));
        const LogCapture log;
        for (const auto &file : {controlFile, tornFile}) {
          rdb::metaData meta(descriptor, file);
          operation(meta);
        }
        EXPECT_FALSE(log.text().contains("failed write")) << "usuniecie zastanej resztki to nie blad zapisu";
        ASSERT_EQ(bytes(tornFile), bytes(controlFile));
        EXPECT_NE(bytes(tornFile), intact) << "operacja musi zmienic indeks, inaczej niczego nie sprawdza";
      }
    }
  }
}

TEST_F(TornMetaFixture, niepelny_naglowek_wraca_przy_pierwszym_zapisie) {
  // covers: metaindexstore.meta-index-store.6~2
  {
    rdb::metaData meta(descriptor, controlFile);
    meta.onRecordAppended({true});
  }
  for (size_t length = 0; length < kHeader; ++length) {
    SCOPED_TRACE(length);
    const std::string torn(length, '\0');
    put(tornFile, torn);
    {
      rdb::metaData meta(descriptor, tornFile);
      EXPECT_TRUE(meta.isEmpty());
      EXPECT_EQ(bytes(tornFile), torn);
      meta.onRecordAppended({true});
    }
    EXPECT_EQ(bytes(tornFile), bytes(controlFile));
  }
}

// Usuniecie resztki tez moze sie nie udac (dysk nadal pelny). Indeks w pamieci liczy wtedy dalej, plik zostaje
// bez zmian, a nastepny zapis odtwarza komplet razem z wpisami z nieudanych prob.
TEST_F(TornMetaFixture, nieudane_usuniecie_koncowki_jest_ponawiane_z_kompletem_wpisow) {
  // covers: metaindexstore.meta-index-store.6~2, metaindexstore.meta-index-store.7~1
  const std::string intact = intactIndex(false);
  const std::string torn   = intact + tornEntry(3);
  put(tornFile, torn);

  const auto append = [](rdb::metaData &meta, const bool isNull) {
    meta.onRecordAppended({isNull});
    meta.flushCurrentEntry();
  };
  {
    rdb::metaData meta(descriptor, tornFile);
    g_disk_room = 0;
    append(meta, false);  // nadpisanie ostatniego wpisu
    append(meta, true);   // nowy wpis
    g_disk_room = -1;
    EXPECT_EQ(bytes(tornFile), torn);
    EXPECT_EQ(meta.totalRecords(), 5U);
    EXPECT_EQ(meta.nullBitsetFor(3), std::vector<bool>{false});
    EXPECT_EQ(meta.nullBitsetFor(4), std::vector<bool>{true});
    append(meta, false);
  }
  {
    rdb::metaData control(descriptor, controlFile);
    for (const bool isNull : {false, true, false})
      append(control, isNull);
  }
  EXPECT_EQ(bytes(tornFile), bytes(controlFile));
}

// ── Pelny dysk w trakcie sesji (#700) ──────────────────────────────
//
// Dzialajacy silnik dochodzi do tego stanu: dane mieszcza sie w ostatniej stronie pliku, a wpis `.meta`
// przekracza granice strony. Wzorcem jest indeks po tych samych operacjach na dysku z wolnym miejscem.

struct FullDiskMetaFixture : public TornMetaFixture {
  using Operation = void (*)(rdb::metaData &);

  void SetUp() override {
    TornMetaFixture::SetUp();
    g_disk_room = -1;
  }
  void TearDown() override {
    g_disk_room = -1;
    TornMetaFixture::TearDown();
  }
  static void append(rdb::metaData &meta, const bool isNull) {
    meta.onRecordAppended({isNull});
    meta.flushCurrentEntry();
  }
  // Zapisy, ktorym zabraklo miejsca: nowy wpis, nadpisanie ostatniego, przerwa, purge i kilka naraz.
  static std::vector<std::pair<const char *, Operation>> failingOperations() {
    return {
        {"nowy wpis", [](rdb::metaData &m) { append(m, true); }},
        {"nadpisanie ostatniego", [](rdb::metaData &m) { append(m, false); }},
        {"przerwa", [](rdb::metaData &m) { m.onTransmissionGap(4); }},
        {"purge", [](rdb::metaData &m) { m.reset(); }},
        {"kilka zapisow",
         [](rdb::metaData &m) {
           for (const bool isNull : {true, false, false, true})
             append(m, isNull);
         }},
    };
  }
  static size_t occurrences(const std::string &text, const std::string &phrase) {
    size_t found = 0;
    for (size_t at = text.find(phrase); at != std::string::npos; at = text.find(phrase, at + phrase.size()))
      ++found;
    return found;
  }
  static void begin(rdb::metaData &meta) {
    for (const bool isNull : {true, true, false})
      append(meta, isNull);
  }
};

TEST_F(FullDiskMetaFixture, nastepny_zapis_uzupelnia_plik) {
  // covers: metadata.meta-data.21~1, metaindexstore.meta-index-store.7~1, entrytail.entry-tail.1~1, entrytail.entry-tail.2~1
  for (const auto &[name, failing] : failingOperations()) {
    for (size_t room = 0; room < kEntry; ++room) {
      SCOPED_TRACE(testing::Message() << name << ", wolne bajty: " << room);
      clean();
      for (const auto &file : {controlFile, tornFile}) {
        rdb::metaData meta(descriptor, file);
        begin(meta);
        if (file == tornFile) g_disk_room = static_cast<ssize_t>(room);
        failing(meta);
        g_disk_room = -1;
        append(meta, false);
        append(meta, true);
        if (file == tornFile) {
          EXPECT_EQ(bytes(tornFile), bytes(controlFile)) << "plik ma byc kompletny przed zamknieciem";
        }
      }
      rdb::metaData reopened(descriptor, tornFile);
      ASSERT_FALSE(reopened.initializationError());
      EXPECT_EQ(reopened.totalRecords(), rdb::metaData(descriptor, controlFile).totalRecords());
    }
  }
}

TEST_F(FullDiskMetaFixture, zamkniecie_ponawia_nieudany_zapis) {
  // covers: metadata.meta-data.21~1, metaindexstore.meta-index-store.7~1, entrytail.entry-tail.4~1
  for (const auto &[name, failing] : failingOperations()) {
    for (size_t room = 0; room < kEntry; ++room) {
      SCOPED_TRACE(testing::Message() << name << ", wolne bajty: " << room);
      clean();
      for (const auto &file : {controlFile, tornFile}) {
        rdb::metaData meta(descriptor, file);
        begin(meta);
        if (file == tornFile) g_disk_room = static_cast<ssize_t>(room);
        failing(meta);
        g_disk_room = -1;
      }
      EXPECT_EQ(bytes(tornFile), bytes(controlFile));
    }
  }
}

// Dysk pelny do konca: na nosniku zostaja pelne wpisy sprzed bledu i najwyzej jedna resztka, ktora umie
// pominac otwarcie (#696).
TEST_F(FullDiskMetaFixture, dysk_pelny_do_zamkniecia_zostawia_czytelny_poczatek) {
  {
    rdb::metaData meta(descriptor, tornFile);
    begin(meta);
    g_disk_room = 5;
    for (const bool isNull : {true, false, true})
      append(meta, isNull);
    EXPECT_EQ(meta.totalRecords(), 6U);
    EXPECT_EQ(meta.nullBitsetFor(3), std::vector<bool>{true});
    EXPECT_EQ(meta.nullBitsetFor(4), std::vector<bool>{false});
  }
  g_disk_room = -1;
  rdb::metaData reopened(descriptor, tornFile);
  ASSERT_FALSE(reopened.initializationError());
  EXPECT_EQ(reopened.totalRecords(), 3U);
  EXPECT_EQ(reopened.nullBitsetFor(1), std::vector<bool>{true});
  EXPECT_EQ(reopened.nullBitsetFor(2), std::vector<bool>{false});
}

// Wpis, ktorego nie dalo sie nawet otworzyc do zapisu (np. brak deskryptorow), wypadal z pamieci, choc licznik
// rekordow rosl: odczyt konczyl proces, a nastepny rekord nadpisywal cudzy wpis.
TEST_F(FullDiskMetaFixture, nieudane_otwarcie_pliku_nie_gubi_wpisu) {
  // covers: metaindexstore.meta-index-store.2~2, metaindexstore.meta-index-store.7~1
  const std::string aside = tornFile + ".tmp";
  for (const auto &file : {controlFile, tornFile}) {
    rdb::metaData meta(descriptor, file);
    begin(meta);
    if (file == tornFile) {
      std::filesystem::rename(tornFile, aside);
      std::filesystem::create_directory(tornFile);
    }
    append(meta, true);
    append(meta, true);
    if (file == tornFile) {
      std::filesystem::remove(tornFile);
      std::filesystem::rename(aside, tornFile);
    }
    ASSERT_EQ(meta.segments().size(), 3U);
    EXPECT_EQ(meta.nullBitsetFor(3), std::vector<bool>{true});
    append(meta, false);
  }
  EXPECT_EQ(bytes(tornFile), bytes(controlFile));
}

TEST_F(FullDiskMetaFixture, rotacja_uzupelnia_archiwum) {
  // covers: metadata.meta-data.21~1
  const std::string archive = tornFile + ".old3";
  {
    rdb::metaData meta(descriptor, tornFile);
    begin(meta);
    g_disk_room = 5;
    append(meta, true);
    g_disk_room = -1;
    ASSERT_RDB_OK(meta.rotate(3));
  }
  EXPECT_EQ(rdb::metaData(descriptor, archive).totalRecords(), 4U);
  std::filesystem::remove(archive);
}

// Dlugi pelny dysk: kazda proba kosztuje najwyzej jedna porcje, a postep przerwanej proby zostaje w pliku.
TEST_F(FullDiskMetaFixture, zaleglosci_sa_zapisywane_porcjami) {
  // covers: entrytail.entry-tail.3~1, entrytail.entry-tail.5~1
  constexpr size_t kEntries = 1000;
  const std::string path    = tornFile;
  rdb::EntryTail tail(std::vector<std::byte>(kHeader), kEntry);
  size_t serialized  = 0;
  const auto entryAt = [&](const size_t index) {
    ++serialized;
    return rdb::IndexRecord{.nullBitset = {index % 2 == 1}, .recordCount = index + 1}.serialize();
  };
  LogCapture log;
  g_disk_room = 0;
  errno       = ENOSPC;
  tail.fellBehind(0, path);
  tail.catchUp(path, kEntries, entryAt);
  EXPECT_FALSE(tail.inSync());
  EXPECT_EQ(serialized, 0U) << "bez miejsca na naglowek nie ma co serializowac";

  g_disk_room = static_cast<ssize_t>(kHeader + (300 * kEntry) + 7);
  tail.catchUp(path, kEntries, entryAt);
  EXPECT_FALSE(tail.inSync());
  EXPECT_EQ(tail.intactEntries(), 256U);
  EXPECT_LE(serialized, 512U);
  EXPECT_EQ(rdb::metaData(descriptor, path).segments().size(), 300U) << "pelne wpisy przerwanej porcji sa czytelne";
  EXPECT_EQ(occurrences(log.text(), "misses its latest entry"), 1U) << "jeden wpis w logu na przejscie w stan zaleglosci";

  g_disk_room = -1;
  tail.settle(path, kEntries, entryAt);
  EXPECT_TRUE(tail.inSync());
  EXPECT_EQ(std::filesystem::file_size(path), kHeader + (kEntries * kEntry));
  const auto segments = rdb::metaData(descriptor, path).segments();
  ASSERT_EQ(segments.size(), kEntries);
  for (size_t index = 0; index < kEntries; ++index)
    ASSERT_EQ(segments[index].recordCount, index + 1);
}

// ── Scalanie wpisow rekordow usunietych przez retencje (#707) ───────

struct FoldMetaFixture : public FullDiskMetaFixture {
  static constexpr size_t kRing = 5;
  static bool isNull(const size_t record) { return record % 3 == 0; }

  static void appendInRing(rdb::metaData &meta, const size_t record) {
    append(meta, isNull(record));
    if (meta.foldable() && record + 1 > kRing) meta.foldRecordsBefore(record + 1 - kRing);
  }
  static void expectRetained(const rdb::metaData &meta, const size_t total, const size_t retained) {
    ASSERT_EQ(meta.totalRecords(), total);
    for (size_t record = total - retained; record < total; ++record)
      ASSERT_EQ(meta.nullBitsetFor(record), std::vector<bool>{isNull(record)}) << record;
  }
};

TEST_F(FoldMetaFixture, indeks_pierscienia_ma_stala_granice_i_te_same_wzorce) {
  // covers: metadata.meta-data.22~1, metaindexstore.meta-index-store.8~1, metaindexstore.meta-index-store.9~1
  // covers: metaindexstore.meta-index-store.10~1
  constexpr size_t kWritten = 3000;
  constexpr size_t kLimit   = (2 * kRing) + rdb::MetaIndexStore::kMinFoldedEntries;
  {
    rdb::metaData meta(descriptor, tornFile);
    for (size_t record = 0; record < kWritten; ++record) {
      appendInRing(meta, record);
      ASSERT_LE(meta.segments().size(), kLimit) << record;
      expectRetained(meta, record + 1, std::min(record + 1, kRing));
    }
  }
  EXPECT_LE(std::filesystem::file_size(tornFile), kHeader + (kLimit * kEntry));
  rdb::metaData reopened(descriptor, tornFile);
  ASSERT_FALSE(reopened.initializationError());
  expectRetained(reopened, kWritten, kRing);
  EXPECT_EQ(reopened.nullBitsetFor(0), std::vector<bool>{true}) << "rekordu juz nie ma, wiec wzorzec jak w storage::read";
}

// Zestaw artefaktow bez NULL ma zostac bajt w bajt taki sam, a zapis nie moze podmieniac pliku.
TEST_F(FoldMetaFixture, jeden_wzorzec_nie_podmienia_pliku) {
  // covers: metaindexstore.meta-index-store.10~1
  rdb::metaData meta(descriptor, tornFile);
  append(meta, false);
  std::filesystem::create_hard_link(tornFile, controlFile);
  for (size_t record = 1; record < 1000; ++record) {
    append(meta, false);
    EXPECT_FALSE(meta.foldable());
    meta.foldRecordsBefore(record);
  }
  EXPECT_TRUE(std::filesystem::equivalent(tornFile, controlFile)) << "plik podmieniono";
  EXPECT_EQ(std::filesystem::file_size(tornFile), kHeader + kEntry);
}

TEST_F(FoldMetaFixture, przerwa_przed_pierwszym_zachowanym_rekordem_zostaje) {
  // covers: metaindexstore.meta-index-store.9~1
  constexpr size_t kBefore = 200;
  rdb::metaData meta(descriptor, tornFile);
  meta.onTransmissionGap(2);
  for (size_t record = 0; record < kBefore; ++record) {
    append(meta, record % 2 == 0);
    if (record == 100) meta.onTransmissionGap(7);
  }
  meta.onTransmissionGap(9);
  append(meta, true);
  append(meta, false);

  meta.foldRecordsBefore(kBefore);
  const auto segments = meta.segments();
  ASSERT_EQ(segments.size(), 4U);
  EXPECT_FALSE(segments[0].isGap);
  EXPECT_EQ(segments[0].recordCount, kBefore);
  EXPECT_TRUE(segments[1].isGap);
  EXPECT_EQ(segments[1].recordCount, 9U);
  EXPECT_TRUE(meta.isGapBefore(kBefore));
  EXPECT_EQ(meta.nullBitsetFor(kBefore), std::vector<bool>{true});
  EXPECT_EQ(meta.nullBitsetFor(kBefore + 1), std::vector<bool>{false});
  EXPECT_EQ(meta.totalRecords(), kBefore + 2);
}

// Nieudana podmiana zostawia plik i pamiec bez zmian; ponowienie dopiero przy podwojonej liczbie wpisow.
TEST_F(FoldMetaFixture, nieudana_podmiana_jest_ponawiana_po_podwojeniu) {
  // covers: metaindexstore.meta-index-store.10~1
  constexpr size_t kWritten = 1000;
  const TakenTemporaryNames taken(tornFile);
  LogCapture log;
  rdb::metaData meta(descriptor, tornFile);
  for (size_t record = 0; record < kWritten; ++record)
    appendInRing(meta, record);
  expectRetained(meta, kWritten, kRing);
  EXPECT_LE(occurrences(log.text(), "stays unfolded"), 5U);
  EXPECT_GE(occurrences(log.text(), "stays unfolded"), 1U);

  taken.release();
  for (size_t record = kWritten; record < 3 * kWritten; ++record)
    appendInRing(meta, record);
  expectRetained(meta, 3 * kWritten, kRing);
  EXPECT_LE(meta.segments().size(), (2 * kRing) + rdb::MetaIndexStore::kMinFoldedEntries);
  EXPECT_EQ(temporaryFiles(tornFile), std::vector<std::string>{});
}

// ── Plik tymczasowy podmiany (#739) ─────────────────────────────────
//
// Do 0.1.18 podmiana obcinala i przenosila na indeks wszystko, co lezalo pod stala nazwa `<indeks>.tmp`, takze
// zrodlo tego samego planu.

TEST_F(FoldMetaFixture, podmiana_nie_rusza_cudzych_plikow) {
  // covers: metaindexstore.meta-index-store.12~1
  constexpr size_t kWritten = 1000;
  constexpr size_t kLimit   = (2 * kRing) + rdb::MetaIndexStore::kMinFoldedEntries;
  {
    rdb::metaData control(descriptor, controlFile);
    for (size_t record = 0; record < kWritten; ++record)
      appendInRing(control, record);
    ASSERT_LE(control.segments().size(), kLimit) << "bez scalania test niczego nie sprawdza";
  }

  rdb::metaData meta(descriptor, tornFile);
  // Po otwarciu, czyli po sprzataniu resztek: pierwsza nazwa niesie nawet zerowy naglowek indeksu.
  const std::map<std::string, std::string> foreign{
      {tornFile + ".tmp", "stala nazwa do 0.1.18"},
      {temporaryName(tornFile, ::getpid(), 0), std::string(64, '\0')},
      {temporaryName(tornFile, ::getpid(), 1), "druga nazwa"},
      {controlFile + ".tmp.target", "cel dowiazania"},
  };
  for (const auto &[file, content] : foreign)
    put(file, content);
  std::filesystem::create_symlink(controlFile + ".tmp.target", temporaryName(tornFile, ::getpid(), 2));
  std::filesystem::create_symlink("nie_ma_takiego_pliku", temporaryName(tornFile, ::getpid(), 3));
  const auto before = temporaryFiles(tornFile);

  for (size_t record = 0; record < kWritten; ++record)
    appendInRing(meta, record);
  expectRetained(meta, kWritten, kRing);
  EXPECT_EQ(bytes(tornFile), bytes(controlFile)) << "scalanie dalo inny indeks niz bez cudzych plikow";
  EXPECT_EQ(temporaryFiles(tornFile), before);
  for (const auto &[file, content] : foreign)
    EXPECT_EQ(bytes(file), content) << file;
  EXPECT_FALSE(std::filesystem::exists("nie_ma_takiego_pliku"));
}

TEST_F(FoldMetaFixture, otwarcie_usuwa_tylko_resztki_podmiany) {
  // covers: metaindexstore.meta-index-store.13~1
  const std::string index = intactIndex(true);
  put(tornFile, index);
  const std::vector<std::string> leftovers{temporaryName(tornFile, 1, 0), temporaryName(tornFile, 4242, 15)};
  const std::map<std::string, std::string> foreign{
      {tornFile + ".tmp", index},                          // stala nazwa do 0.1.18: nie wiadomo czyja
      {tornFile + ".tmp.4242", index},                     // bez numeru
      {tornFile + ".tmp.4242.", index},                    //
      {tornFile + ".tmp..0", index},                       //
      {tornFile + ".tmp.4242.0.bak", index},               //
      {tornFile + ".tmp.4242.007", index},                 // tak silnik nie zapisuje liczby
      {tornFile + ".tmp.-4242.0", index},                  //
      {tornFile + ".tmp.0.0", index},                      //
      {tornFile + ".tmp.99999999999999999999.0", index},   //
      {tornFile + ".tmp.kopia.0", index},                  //
      {temporaryName(tornFile, 4242, 16), index},          // za ostatnia nazwa, ktora probuje podmiana
      {temporaryName(tornFile, 4242, 1), "1\nNULL\n2\n"},  // nazwa jak u silnika, tresc nie
      {temporaryName(tornFile, 4242, 2), "7"},             // krotszy niz naglowek
      {temporaryName(controlFile, 4242, 0), index},        // resztka innego indeksu
      {temporaryName("x" + tornFile, 4242, 0), index},     //
  };
  const auto expectForeign = [&] {
    for (const auto &[file, content] : foreign)
      EXPECT_EQ(bytes(file), content) << file;
    EXPECT_TRUE(std::filesystem::is_directory(temporaryName(tornFile, 4242, 3)));
    EXPECT_TRUE(std::filesystem::is_symlink(temporaryName(tornFile, 4242, 4)));
  };
  for (const auto &file : leftovers)
    put(file, index);
  for (const auto &[file, content] : foreign)
    put(file, content);
  std::filesystem::create_directory(temporaryName(tornFile, 4242, 3));
  std::filesystem::create_symlink(controlFile, temporaryName(tornFile, 4242, 4));

  {
    const rdb::metaData archive(descriptor, tornFile, true);
    EXPECT_EQ(archive.totalRecords(), 3U);
  }
  for (const auto &file : leftovers)
    EXPECT_EQ(bytes(file), index) << "otwarcie tylko do odczytu niczego nie usuwa: " << file;
  expectForeign();

  // Indeks odrzucony przy otwarciu nie zmienia katalogu: resztka moze byc jedyna czytelna kopia.
  std::string corrupt                                 = index;
  corrupt[kHeader + sizeof(uint8_t) + sizeof(size_t)] = '\x7f';  // rozmiar bitsetu ponad miejsce we wpisie
  put(tornFile, corrupt);
  {
    const rdb::metaData refused(descriptor, tornFile);
    ASSERT_TRUE(refused.initializationError());
  }
  for (const auto &file : leftovers)
    EXPECT_EQ(bytes(file), index) << "indeks uszkodzony: " << file;

  put(tornFile, index);
  {
    const rdb::metaData meta(descriptor, tornFile);
    EXPECT_EQ(meta.totalRecords(), 3U);
  }
  for (const auto &file : leftovers)
    EXPECT_FALSE(std::filesystem::exists(file)) << file;
  expectForeign();
  EXPECT_EQ(bytes(tornFile), index);
  std::filesystem::remove(temporaryName("x" + tornFile, 4242, 0));
}

// Proces potomny ginie w zapisie pliku tymczasowego: przed pierwszym bajtem, w naglowku, we wpisie i po calosci.
TEST_F(FoldMetaFixture, resztki_po_przerwanym_procesie_nie_gromadza_sie) {
  // covers: metaindexstore.meta-index-store.12~1, metaindexstore.meta-index-store.13~1
  put(tornFile, intactIndex(false));
  const std::string index = bytes(tornFile);
  for (const size_t written : {size_t{0}, size_t{5}, kHeader + 3, size_t{4096}}) {
    SCOPED_TRACE(written);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
      rdb::metaData meta(descriptor, tornFile);
      g_disk_room    = static_cast<ssize_t>(written);
      g_die_in_write = true;
      (void)meta.onRecordModified(0, {false});
      ::_exit(1);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), kDiedInWrite);
    // Resztke po poprzednim procesie usunal ten, ktory otworzyl indeks po nim.
    EXPECT_EQ(temporaryFiles(tornFile), std::vector<std::string>{temporaryName(tornFile, child, 0)});
    EXPECT_EQ(bytes(tornFile), index);
  }
  rdb::metaData meta(descriptor, tornFile);
  EXPECT_EQ(temporaryFiles(tornFile), std::vector<std::string>{});
  EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{true});
  ASSERT_RDB_OK(meta.onRecordModified(0, {false}));
  EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{false});
}

// Na pelnym dysku podmiana usuwa swoj plik i zostawia poprzedni indeks, a po zwolnieniu miejsca udaje sie.
TEST_F(FoldMetaFixture, pelny_dysk_w_podmianie_nie_zostawia_pliku) {
  // covers: metaindexstore.meta-index-store.3~1, metaindexstore.meta-index-store.12~1
  put(tornFile, intactIndex(false));
  const std::string index = bytes(tornFile);
  rdb::metaData meta(descriptor, tornFile);
  for (const size_t room : {size_t{0}, size_t{5}, kHeader + 3}) {
    SCOPED_TRACE(room);
    g_disk_room       = static_cast<ssize_t>(room);
    const auto result = meta.onRecordModified(0, {false});
    g_disk_room       = -1;
    ASSERT_RDB_ERROR(result, rdb::Errc::IO);
    EXPECT_EQ(result.error().err(), ENOSPC);
    EXPECT_EQ(temporaryFiles(tornFile), std::vector<std::string>{});
    EXPECT_EQ(bytes(tornFile), index);
    EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{true});
  }
  ASSERT_RDB_OK(meta.onRecordModified(0, {false}));
  EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{false});
  EXPECT_EQ(temporaryFiles(tornFile), std::vector<std::string>{});
}

// ── Indeks bez pliku (#711) ─────────────────────────────────────────
//
// Wzorcem jest indeks z plikiem po tych samych operacjach: segmenty, wzorce i przerwy maja byc rowne po kazdej z nich.
TEST_F(FoldMetaFixture, indeks_bez_pliku_dziala_jak_indeks_z_plikiem) {
  // covers: metadata.meta-data.24~1, metaindexstore.meta-index-store.11~1
  const auto segmentsOf = [](const rdb::metaData &meta) {
    std::vector<std::vector<std::byte>> retVal;
    for (const auto &segment : meta.segments())
      retVal.push_back(segment.serialize());
    return retVal;
  };
  rdb::metaData withFile(descriptor, controlFile);
  rdb::metaData inMemory(descriptor, rdb::kInMemoryIndex);
  std::mt19937 random(711);
  size_t folds = 0;
  for (int step = 0; step < 2000; ++step) {
    const bool isNull   = random() % 2 == 0;
    const auto choice   = random() % 1000;
    const size_t total  = withFile.totalRecords();
    const size_t record = total - 1 - (random() % kRing);  // tylko przy total >= kRing
    const size_t before = withFile.segments().size();
    for (rdb::metaData *meta : {&withFile, &inMemory}) {
      if (choice == 0)
        meta->reset();
      else if (choice < 50)
        meta->onTransmissionGap(1 + (choice % 7));
      else if (choice < 200 && total >= kRing)
        ASSERT_RDB_OK(meta->onRecordModified(record, {isNull}));
      else
        append(*meta, isNull);
      if (meta->foldable() && meta->totalRecords() > kRing) meta->foldRecordsBefore(meta->totalRecords() - kRing);
    }
    if (choice != 0 && withFile.segments().size() < before) ++folds;
    ASSERT_EQ(inMemory.totalRecords(), withFile.totalRecords()) << step;
    ASSERT_EQ(segmentsOf(inMemory), segmentsOf(withFile)) << step;
    for (size_t back = 1; back <= std::min(kRing, withFile.totalRecords()); ++back) {
      const size_t retained = withFile.totalRecords() - back;
      ASSERT_EQ(inMemory.nullBitsetFor(retained), withFile.nullBitsetFor(retained)) << step;
      ASSERT_EQ(inMemory.isGapBefore(retained), withFile.isGapBefore(retained)) << step;
    }
  }
  EXPECT_GT(folds, 5U) << "przebieg ma obejmowac scalanie";
}

TEST_F(FoldMetaFixture, indeks_bez_pliku_ma_te_sama_granice_i_nie_dotyka_dysku) {
  // covers: metadata.meta-data.24~1, metaindexstore.meta-index-store.11~1
  const auto listing = [] {
    std::set<std::string> names;
    for (const auto &entry : std::filesystem::directory_iterator("."))
      names.insert(entry.path().filename().string());
    return names;
  };
  constexpr size_t kWritten = 3000;
  const auto before         = listing();
  LogCapture log;
  g_disk_room = 0;
  {
    rdb::metaData meta(descriptor, rdb::kInMemoryIndex);
    for (size_t record = 0; record < kWritten; ++record) {
      appendInRing(meta, record);
      ASSERT_LE(meta.segments().size(), (2 * kRing) + rdb::MetaIndexStore::kMinFoldedEntries) << record;
    }
    expectRetained(meta, kWritten, kRing);
    EXPECT_EQ(listing(), before);
  }
  g_disk_room = -1;
  EXPECT_EQ(listing(), before);
  EXPECT_EQ(log.text(), "") << "zapis bez miejsca na dysku zostawilby blad";

  rdb::MetaIndexStore store(rdb::kInMemoryIndex, kEntry);
  store.appendEntry({.nullBitset = {true}, .recordCount = 1});
  store.abandon();
  store.appendEntry({.nullBitset = {false}, .recordCount = 1});
  EXPECT_EQ(store.readAll().size(), 1U) << "po abandon() kazda operacja jest no-opem, jak dla magazynu z plikiem";
}

TEST_F(TornMetaFixture, uszkodzony_wpis_przed_koncowka_nadal_jest_odmowa) {
  // covers: metadata.meta-data.5~2
  std::string corrupt                      = intactIndex(false) + tornEntry(3);
  corrupt[kHeader + kBitsetSizeOffset + 1] = '\x7f';
  put(tornFile, corrupt);
  {
    rdb::metaData meta(descriptor, tornFile);
    ASSERT_TRUE(meta.initializationError().has_value());
    EXPECT_EQ(meta.initializationError()->code(), rdb::Errc::IO);
    meta.onRecordAppended({true});
    meta.flushCurrentEntry();
  }
  EXPECT_EQ(bytes(tornFile), corrupt) << "odmowa nie moze przepisac uszkodzonego indeksu";
}

// ── Stress ───────────────────────────────────────────────────────────

TEST_F(MetaTestFixture, test_large_data_volume) {
  rdb::Descriptor descriptor;
  descriptor.append({{"f1", 4, 0, rdb::INTEGER}, {"f2", 4, 0, rdb::INTEGER}});

  constexpr size_t N = 100'000;
  {
    rdb::metaData meta(descriptor, metaFile);
    std::vector<bool> patA = {true, false};
    std::vector<bool> patB = {false, true};

    for (size_t i = 0; i < N; ++i)
      meta.onRecordAppended((i % 100 < 50) ? patA : patB);

    EXPECT_EQ(meta.totalRecords(), N);
    EXPECT_EQ(meta.getNullBitset(0), patA);
    EXPECT_EQ(meta.getNullBitset(49), patA);
    EXPECT_EQ(meta.getNullBitset(50), patB);
    EXPECT_EQ(meta.getNullBitset(99), patB);
    EXPECT_EQ(meta.getNullBitset(N - 1), (((N - 1) % 100 < 50) ? patA : patB));
  }

  rdb::metaData meta(descriptor, metaFile);
  EXPECT_EQ(meta.totalRecords(), N);
  std::vector<bool> patA = {true, false};
  EXPECT_EQ(meta.getNullBitset(0), patA);
}

// ── Reset persistence ────────────────────────────────────────────────
//
// Scenario-7 in usage tests verifies in-memory reset behaviour.
// This test adds the persistence dimension: after reset + destructor,
// a freshly loaded instance must see an empty stream.

TEST_F(MetaTestFixture, test_reset_clears_all_data) {
  // covers: metadata.meta-data.18~1
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});

  {
    rdb::metaData meta(descriptor, metaFile);
    std::vector<bool> pat = {true};
    for (int i = 0; i < 10; ++i)
      meta.onRecordAppended(pat);
    EXPECT_EQ(meta.totalRecords(), 10U);
    meta.reset();
    EXPECT_EQ(meta.totalRecords(), 0U);
    EXPECT_TRUE(meta.isEmpty());
  }

  rdb::metaData meta(descriptor, metaFile);
  EXPECT_TRUE(meta.isEmpty());
  EXPECT_EQ(meta.totalRecords(), 0U);
}

// ── Gap + modify interaction ─────────────────────────────────────────

TEST_F(MetaTestFixture, integration_gap_markers_with_operations) {
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});

  rdb::metaData meta(descriptor, metaFile);
  std::vector<bool> normal = {false};
  std::vector<bool> error  = {true};

  meta.onRecordAppended(normal);  // rec 0
  meta.onRecordAppended(normal);  // rec 1
  meta.onTransmissionGap();       // gap before rec 2
  meta.onRecordAppended(error);   // rec 2
  meta.onRecordAppended(error);   // rec 3
  meta.onTransmissionGap();       // gap before rec 4
  meta.onRecordAppended(normal);  // rec 4
  meta.onRecordAppended(normal);  // rec 5

  EXPECT_EQ(meta.totalRecords(), 6U);

  EXPECT_FALSE(meta.isGapBefore(0));
  EXPECT_FALSE(meta.isGapBefore(1));
  EXPECT_TRUE(meta.isGapBefore(2));
  EXPECT_FALSE(meta.isGapBefore(3));
  EXPECT_TRUE(meta.isGapBefore(4));

  {
    auto segs     = meta.segments();
    size_t gapCnt = std::count_if(segs.begin(), segs.end(), [](const auto &e) { return e.isGap; });
    EXPECT_EQ(gapCnt, 2U);
  }

  ASSERT_RDB_OK(meta.onRecordModified(2, normal));
  ASSERT_RDB_OK(meta.onRecordModified(3, normal));

  EXPECT_EQ(meta.getNullBitset(2), normal);
  EXPECT_EQ(meta.getNullBitset(3), normal);
}

// ── Gap persistence ──────────────────────────────────────────────────

TEST_F(MetaTestFixture, test_transmission_gaps_persistence) {
  // covers: metadata.meta-data.8~1
  rdb::Descriptor descriptor;
  descriptor.append({{"v", 4, 0, rdb::INTEGER}});

  {
    rdb::metaData meta(descriptor, metaFile);
    std::vector<bool> pat = {false};
    meta.onRecordAppended(pat);
    meta.onTransmissionGap();
    meta.onRecordAppended(pat);
    meta.onTransmissionGap();

    auto e = meta.segments();
    EXPECT_EQ(std::count_if(e.begin(), e.end(), [](const auto &x) { return x.isGap; }), 2U);
  }

  rdb::metaData meta(descriptor, metaFile);
  auto e = meta.segments();
  EXPECT_EQ(std::count_if(e.begin(), e.end(), [](const auto &x) { return x.isGap; }), 2U);
}

// ── Lazy overwrite (tailDirty_) ──────────────────────────────────────

// File size must not change when the overwrite-in-place path is taken.
TEST_F(MetaTestFixture, test_lazy_overwrite_file_size_stable) {
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});

  // entrySize for 1 field: uint8_t(1) + size_t(8) + size_t(8) + ceil(1/8)(1) = 18
  // kHeaderSize = sizeof(int64_t) = 8
  constexpr std::uintmax_t kExpectedSize = 8U + 18U;

  rdb::metaData meta(descriptor, metaFile);
  std::vector<bool> patA = {true};

  meta.onRecordAppended(patA);
  meta.onRecordAppended(patA);
  meta.flushCurrentEntry();

  EXPECT_EQ(std::filesystem::file_size(metaFile), kExpectedSize);

  meta.onRecordAppended(patA);  // tailDirty_=true - file must NOT shrink

  EXPECT_EQ(std::filesystem::file_size(metaFile), kExpectedSize);

  meta.flushCurrentEntry();  // overwrite-in-place - still same size

  EXPECT_EQ(std::filesystem::file_size(metaFile), kExpectedSize);
}

// Merged count must survive a full serialize → reload round-trip.
TEST_F(MetaTestFixture, test_lazy_overwrite_persistence) {
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});
  std::vector<bool> patA = {false};

  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended(patA);  // rec 0
    meta.onRecordAppended(patA);  // rec 1
    meta.flushCurrentEntry();     // disk: [A,2]
    meta.onRecordAppended(patA);  // rec 2 - tailDirty_=true
    meta.onRecordAppended(patA);  // rec 3
    // destructor: overwrite disk → [A,4]
  }

  rdb::metaData meta(descriptor, metaFile);
  EXPECT_EQ(meta.totalRecords(), 4U);
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(meta.getNullBitset(i), patA) << "rec " << i;
}

// A transmission gap must trigger the overwrite of the dirty tail entry
// before the gap marker is appended.
TEST_F(MetaTestFixture, test_lazy_overwrite_gap_flushes_dirty_tail) {
  // covers: metadata.disk-tail-state.4~1
  rdb::Descriptor descriptor;
  descriptor.append({{"v", 4, 0, rdb::INTEGER}});

  rdb::metaData meta(descriptor, metaFile);
  std::vector<bool> patA = {false};

  meta.onRecordAppended(patA);  // rec 0
  meta.onRecordAppended(patA);  // rec 1
  meta.onRecordAppended(patA);  // rec 2
  meta.flushCurrentEntry();     // disk: [A,3]
  meta.onRecordAppended(patA);  // rec 3 - tailDirty_=true, currentEntry_={A,4}
  meta.onTransmissionGap();     // must overwrite [A,3]→[A,4] then append gap

  auto committed = meta.segments();
  ASSERT_EQ(committed.size(), 2U);
  EXPECT_FALSE(committed[0].isGap);
  EXPECT_EQ(committed[0].recordCount, 4U);
  EXPECT_TRUE(committed[1].isGap);
  EXPECT_TRUE(meta.isGapBefore(4));
  EXPECT_EQ(meta.totalRecords(), 4U);
}

// ── metaData::rotate() ────────────────────────────────────────────────

struct RotateFixture : public ::testing::Test {
  const std::string meta     = "rotate_test.meta";
  const std::string metaOld0 = meta + ".old0";
  const std::string metaOld1 = meta + ".old1";
  rdb::Descriptor descriptor;

  void SetUp() override { descriptor.append({{"v", 4, 0, rdb::INTEGER}}); }
  void TearDown() override {
    for (const auto &f : {meta, metaOld0, metaOld1})
      std::remove(f.c_str());
  }
};

// rotate() renames current file to .old<N> and clears all in-memory state.
TEST_F(RotateFixture, rotate_renames_file_and_clears_state) {
  // covers: metadata.meta-data.14~1
  {
    rdb::metaData m(descriptor, meta);
    m.onRecordAppended({false});
    m.onRecordAppended({false});
    m.onRecordAppended({true});
  }

  rdb::metaData m(descriptor, meta);
  ASSERT_EQ(m.totalRecords(), 3U);

  ASSERT_RDB_OK(m.rotate(0));

  EXPECT_TRUE(m.isEmpty());
  EXPECT_EQ(m.totalRecords(), 0U);
  EXPECT_TRUE(std::filesystem::exists(metaOld0));
  EXPECT_TRUE(std::filesystem::exists(meta));
}

// rotate(-1) resets state without renaming the file.
TEST_F(RotateFixture, rotate_negative_percounter_resets_without_rename) {
  {
    rdb::metaData m(descriptor, meta);
    m.onRecordAppended({false});
    m.onRecordAppended({true});
  }

  rdb::metaData m(descriptor, meta);
  ASSERT_EQ(m.totalRecords(), 2U);

  ASSERT_RDB_OK(m.rotate(-1));

  EXPECT_TRUE(m.isEmpty());
  EXPECT_FALSE(std::filesystem::exists(meta + ".old-1"));
}

// Renamed .old file contains the original records.
TEST_F(RotateFixture, rotate_preserves_data_in_renamed_file) {
  // covers: metadata.meta-data.14~1
  {
    rdb::metaData m(descriptor, meta);
    m.onRecordAppended({false});
    m.onRecordAppended({true});
  }

  {
    rdb::metaData m(descriptor, meta);
    ASSERT_RDB_OK(m.rotate(1));
  }

  rdb::metaData old(descriptor, metaOld1);
  EXPECT_EQ(old.totalRecords(), 2U);
  EXPECT_EQ(old.getNullBitset(0), (std::vector<bool>{false}));
  EXPECT_EQ(old.getNullBitset(1), (std::vector<bool>{true}));
}

// Numer, ktory ma juz archiwum: rotacja konczy sie bledem, archiwum zostaje, a indeks niczego nie traci (#740).
// Pierwsza rotacja pod tym numerem jest kontrola: niczego nie zastaje i komunikatu nie ma.
TEST_F(RotateFixture, rotate_keeps_an_existing_archive) {
  rdb::metaData m(descriptor, meta);
  {
    LogCapture log;
    m.onRecordAppended({false});
    ASSERT_RDB_OK(m.rotate(0));
    EXPECT_EQ(log.text().find("already exists"), std::string::npos) << log.text();
  }
  LogCapture log;
  m.onRecordAppended({true});
  m.onRecordAppended({true});
  EXPECT_RDB_ERROR(m.rotate(0), rdb::Errc::IO, metaOld0);
  EXPECT_NE(log.text().find("'" + metaOld0 + "' already exists"), std::string::npos) << log.text();
  EXPECT_EQ(m.totalRecords(), 2U);

  const rdb::metaData archive(descriptor, metaOld0);
  EXPECT_EQ(archive.totalRecords(), 1U);
  EXPECT_EQ(archive.getNullBitset(0), (std::vector<bool>{false}));
}

// After rotation, new records can be appended and queried correctly.
TEST_F(RotateFixture, rotate_allows_records_after_rotation) {
  // covers: metadata.meta-data.14~1
  {
    rdb::metaData m(descriptor, meta);
    for (int i = 0; i < 5; ++i)
      m.onRecordAppended({false});
  }

  rdb::metaData m(descriptor, meta);
  ASSERT_RDB_OK(m.rotate(0));

  m.onRecordAppended({false});
  m.onRecordAppended({true});
  EXPECT_EQ(m.totalRecords(), 2U);
  EXPECT_EQ(m.getNullBitset(1), (std::vector<bool>{true}));
}

// ── Multiple consecutive flush → re-merge cycles must each produce
// the correct merged count without accumulating stale entries.
TEST_F(MetaTestFixture, test_lazy_overwrite_multiple_cycles) {
  // covers: metadata.meta-data.16~1, metadata.disk-tail-state.1~1, metadata.disk-tail-state.2~1, metadata.disk-tail-state.3~1
  // covers: metadata.disk-tail-state.5~1
  rdb::Descriptor descriptor;
  descriptor.append({{"z", 4, 0, rdb::INTEGER}});

  rdb::metaData meta(descriptor, metaFile);
  std::vector<bool> patA = {false};
  std::vector<bool> patB = {true};

  meta.onRecordAppended(patA);
  meta.onRecordAppended(patA);
  meta.onRecordAppended(patA);
  meta.flushCurrentEntry();     // disk: [A,3]
  meta.onRecordAppended(patA);  // tailDirty_=true, {A,4}
  meta.onRecordAppended(patA);  // {A,5}

  meta.onRecordAppended(patB);  // flush A×5 via overwrite, currentEntry_={B,1}
  meta.flushCurrentEntry();     // disk: [A,5][B,1]
  meta.onRecordAppended(patB);  // tailDirty_=true, {B,2}
  meta.onRecordAppended(patB);  // {B,3}
  meta.flushCurrentEntry();     // overwrite [B,1]→[B,3]

  auto committed = meta.segments();
  ASSERT_EQ(committed.size(), 2U);
  EXPECT_EQ(committed[0].nullBitset, patA);
  EXPECT_EQ(committed[0].recordCount, 5U);
  EXPECT_EQ(committed[1].nullBitset, patB);
  EXPECT_EQ(committed[1].recordCount, 3U);
  EXPECT_EQ(meta.totalRecords(), 8U);
}

// ── tailDirty_ + onRecordModified interaction ────────────────────────
//
// Bug: when tailDirty_=true, onRecordModified() on a non-last record in
// currentEntry_ used to appendEntry() after the stale on-disk entry
// instead of overwriting it. The stale entry remained on disk and shadowed
// the new split entries, causing getNullBitset() to return the wrong pattern.

TEST_F(MetaTestFixture, test_modify_non_last_in_current_entry_while_tail_dirty) {
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});

  rdb::metaData meta(descriptor, metaFile);
  const std::vector<bool> A = {false};
  const std::vector<bool> B = {true};

  // Set up tailDirty_: flush 3 records, then append same-pattern record (no flush).
  meta.onRecordAppended(A);  // rec 0
  meta.onRecordAppended(A);  // rec 1
  meta.onRecordAppended(A);  // rec 2
  meta.flushCurrentEntry();  // disk: [{A,3}], pendingCommittedCount_=3

  meta.onRecordAppended(A);  // rec 3 - tailDirty_=true, currentEntry_={A,4}, committed=0

  // Modify non-last record in currentEntry_ (rec 1, offset 1, two records follow).
  // The stale on-disk entry [{A,3}] must be overwritten with the prefix [{A,1}],
  // not left as-is with new entries appended after it.
  ASSERT_RDB_OK(meta.onRecordModified(1, B));

  meta.flushCurrentEntry();  // flush suffix {A,2}

  ASSERT_EQ(meta.totalRecords(), 4U);
  EXPECT_EQ(meta.getNullBitset(0), A);  // prefix
  EXPECT_EQ(meta.getNullBitset(1), B);  // modified
  EXPECT_EQ(meta.getNullBitset(2), A);  // suffix
  EXPECT_EQ(meta.getNullBitset(3), A);  // suffix (cont.)

  // Disk must contain exactly 3 segments: [{A,1},{B,1},{A,2}].
  auto segs = meta.segments();
  ASSERT_EQ(segs.size(), 3U);
  EXPECT_EQ(segs[0].recordCount, 1U);
  EXPECT_EQ(segs[0].nullBitset, A);
  EXPECT_EQ(segs[1].recordCount, 1U);
  EXPECT_EQ(segs[1].nullBitset, B);
  EXPECT_EQ(segs[2].recordCount, 2U);
  EXPECT_EQ(segs[2].nullBitset, A);
}

// ── tailDirty_ + onRecordModified on a committed (on-disk) entry ──────
//
// Bug: when tailDirty_=true (last on-disk entry was re-absorbed into
// currentEntry_ via lazy overwrite) and onRecordModified() targets an
// EARLIER committed entry, onRecordModified() used to rewrite
// the file from readCommittedEntries(), which still contained the stale
// tail. The stale entry was then persisted AND counted, while currentEntry_
// still represented the same records - double counting (totalRecords off
// by the stale count) and wrong patterns at the logical tail.

TEST_F(MetaTestFixture, test_modify_committed_entry_while_tail_dirty) {
  // covers: metadata.meta-data.16~1
  rdb::Descriptor descriptor;
  descriptor.append({{"f1", 4, 0, rdb::INTEGER}, {"f2", 4, 0, rdb::INTEGER}});

  rdb::metaData meta(descriptor, metaFile);
  const std::vector<bool> A = {true, false};
  const std::vector<bool> B = {false, true};
  const std::vector<bool> C = {true, true};

  meta.onRecordAppended(A);  // rec 0
  meta.onRecordAppended(A);  // rec 1
  meta.onRecordAppended(A);  // rec 2
  meta.flushCurrentEntry();  // disk: [{A,3}]
  meta.onRecordAppended(B);  // rec 3
  meta.flushCurrentEntry();  // disk: [{A,3},{B,1}]
  meta.onRecordAppended(B);  // rec 4 - re-absorb {B,1}: tailDirty_=true, currentEntry_={B,2}

  ASSERT_EQ(meta.totalRecords(), 5U);

  // Modify an earlier committed record (rec 1) while the on-disk tail is stale.
  ASSERT_RDB_OK(meta.onRecordModified(1, C));

  ASSERT_EQ(meta.totalRecords(), 5U);
  EXPECT_EQ(meta.getNullBitset(0), A);
  EXPECT_EQ(meta.getNullBitset(1), C);  // modified
  EXPECT_EQ(meta.getNullBitset(2), A);
  EXPECT_EQ(meta.getNullBitset(3), B);
  EXPECT_EQ(meta.getNullBitset(4), B);

  // [{A,1},{C,1},{A,1}] on disk + pending {B,2} = 4 segments, no stale {B,1}.
  auto segs = meta.segments();
  ASSERT_EQ(segs.size(), 4U);
  EXPECT_EQ(segs[3].recordCount, 2U);
  EXPECT_EQ(segs[3].nullBitset, B);
}
