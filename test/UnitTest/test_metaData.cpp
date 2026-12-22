#include <gtest/gtest.h>

#include "logCapture.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/metaData.hpp"
#include "rdbResult.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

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
    std::filesystem::create_directory(metaFile + ".tmp");
    const auto result = meta.onRecordModified(0, {false});
    ASSERT_RDB_ERROR(result, rdb::Errc::IO);
    EXPECT_EQ(result.error().err(), EISDIR);
    EXPECT_EQ(bytes(), original);
    EXPECT_EQ(meta.totalRecords(), 3U);
    EXPECT_EQ(meta.getNullBitset(0), std::vector<bool>{true});
    EXPECT_EQ(meta.getNullBitset(2), std::vector<bool>{false});
    std::filesystem::remove(metaFile + ".tmp");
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
  EXPECT_FALSE(std::filesystem::exists(metaFile + ".tmp"));

  meta.abandonFile();
  std::filesystem::remove_all(metaFile);
}

// #696: zajęta ścieżka .tmp blokuje zmianę zatwierdzonego segmentu, ale nie odczyt indeksu.
TEST_F(MetaTestFixture, otwarcie_nie_wymaga_podmiany_indeksu) {
  // covers: metadata.meta-data.5~2
  rdb::Descriptor descriptor;
  descriptor.append({{"x", 4, 0, rdb::INTEGER}});
  {
    rdb::metaData meta(descriptor, metaFile);
    meta.onRecordAppended({true});
  }  // destruktor zapisuje biezacy wpis
  const auto before = std::filesystem::file_size(metaFile);

  const std::string tmp = metaFile + ".tmp";
  std::filesystem::create_directory(tmp);
  std::ofstream(tmp + "/blocker").put('x');
  {
    rdb::metaData meta(descriptor, metaFile);
    EXPECT_FALSE(meta.initializationError());
    EXPECT_EQ(std::filesystem::file_size(metaFile), before);
    EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{true});
    EXPECT_RDB_ERROR(meta.onRecordModified(0, {false}), rdb::Errc::IO, tmp);
    EXPECT_EQ(meta.nullBitsetFor(0), std::vector<bool>{true});
  }
  EXPECT_EQ(std::filesystem::file_size(metaFile), before);
  std::filesystem::remove_all(tmp);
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
      std::filesystem::remove_all(file + ".tmp");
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
  // covers: metadata.meta-data.5~2, metaindexstore.meta-index-store.6~1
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
  // covers: metadata.meta-data.2~1, metadata.meta-data.16~1, metaindexstore.meta-index-store.6~1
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
        for (const auto &file : {controlFile, tornFile}) {
          rdb::metaData meta(descriptor, file);
          operation(meta);
        }
        ASSERT_EQ(bytes(tornFile), bytes(controlFile));
        EXPECT_NE(bytes(tornFile), intact) << "operacja musi zmienic indeks, inaczej niczego nie sprawdza";
      }
    }
  }
}

TEST_F(TornMetaFixture, niepelny_naglowek_wraca_przy_pierwszym_zapisie) {
  // covers: metaindexstore.meta-index-store.6~1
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

// Podmiana pliku tez moze sie nie udac (dysk nadal pelny). Indeks w pamieci liczy wtedy dalej, plik zostaje
// bez zmian, a nastepny zapis odtwarza komplet razem z wpisami z nieudanych prob.
TEST_F(TornMetaFixture, nieudana_podmiana_jest_ponawiana_z_kompletem_wpisow) {
  // covers: metaindexstore.meta-index-store.6~1
  const std::string intact = intactIndex(false);
  const std::string torn   = intact + tornEntry(3);
  put(tornFile, torn);
  std::filesystem::create_directory(tornFile + ".tmp");

  const auto append = [](rdb::metaData &meta, const bool isNull) {
    meta.onRecordAppended({isNull});
    meta.flushCurrentEntry();
  };
  {
    rdb::metaData meta(descriptor, tornFile);
    append(meta, false);  // nadpisanie ostatniego wpisu
    append(meta, true);   // nowy wpis
    EXPECT_EQ(bytes(tornFile), torn);
    EXPECT_EQ(meta.totalRecords(), 5U);
    EXPECT_EQ(meta.nullBitsetFor(3), std::vector<bool>{false});
    EXPECT_EQ(meta.nullBitsetFor(4), std::vector<bool>{true});
    std::filesystem::remove(tornFile + ".tmp");
    append(meta, false);
  }
  {
    rdb::metaData control(descriptor, controlFile);
    for (const bool isNull : {false, true, false})
      append(control, isNull);
  }
  EXPECT_EQ(bytes(tornFile), bytes(controlFile));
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

// Rotacja pod numerem, ktory ma juz archiwum, zostawia slad w logu (#281) - jak w faccposix.
// Pierwsza rotacja pod tym numerem jest kontrola: nie nadpisuje niczego i komunikatu nie ma.
TEST_F(RotateFixture, rotate_overwrite_is_logged) {
  rdb::metaData m(descriptor, meta);
  for (int session = 0; session < 2; ++session) {
    LogCapture log;
    m.onRecordAppended({false});
    ASSERT_RDB_OK(m.rotate(0));
    EXPECT_TRUE(std::filesystem::exists(metaOld0));
    const bool logged = log.text().find("overwrote existing archive " + metaOld0) != std::string::npos;
    EXPECT_EQ(logged, session == 1) << "session " << session << ", log: " << log.text();
  }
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
