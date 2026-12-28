// Scenariusze użycia klasy storageShadow
//
// storageShadow to wariant metaData wstrzykiwany do storage dla magazynów,
// których accessor utrzymuje plik cienia danych (FileInterface::hasShadow()):
// aktualizacje rekordów trafiają do cienia indeksu (.meta.shadow, obiekt
// metaShadow) zamiast do głównego indeksu, a przy odczycie nadpisanie z cienia
// wygrywa. Cień danych zachowuje oryginalną zarejestrowaną zawartość; metaindeks
// rejestruje wartości null i przerwy w transmisji - to niezależne mechanizmy.

#include <gtest/gtest.h>

#include "rdb/descriptor.hpp"
#include "rdb/fagrp.hpp"
#include "rdb/storageShadow.hpp"
#include "rdbResult.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

// ── Warunek wstrzyknięcia: cień danych raportowany przez accessor ────

TEST(StorageShadowTest, hasShadow_raportowany_przez_accessor) {
  // covers: fagrp.group-file.10~1, fainterface.file-interface.7~1, storage.storage.7~1
  rdb::Descriptor desc("a", 4, 1, rdb::INTEGER);

  rdb::posixBinaryFileWithShadow shd("ut_ss_shd.bin", desc);
  EXPECT_TRUE(shd.hasShadow());

  rdb::posixBinaryFile plain("ut_ss_plain.bin", desc);
  EXPECT_FALSE(plain.hasShadow());

  // groupFile raportuje mechanizm cienia swoich segmentów.
  rdb::groupFile<rdb::posixBinaryFileWithShadow> grpShd("ut_ss_grp_shd.bin", desc, {}, -1);
  EXPECT_TRUE(grpShd.hasShadow());
  rdb::groupFile<rdb::posixBinaryFile> grpPlain("ut_ss_grp_plain.bin", desc, {}, -1);
  EXPECT_FALSE(grpPlain.hasShadow());

  for (const auto &f : {"ut_ss_shd.bin", "ut_ss_shd.bin.shadow", "ut_ss_plain.bin", "ut_ss_grp_shd.bin",
                        "ut_ss_grp_shd.bin.shadow", "ut_ss_grp_plain.bin"})
    std::remove(f);
}

TEST(StorageShadowTest, metaShadowFilePath_dopisuje_sufiks_shadow) {
  // covers: metashadow.meta-shadow.6~2, storageshadow.storage-shadow.9~1
  EXPECT_EQ(rdb::storageShadow::metaShadowFilePath("data.meta"), "data.meta.shadow");
  EXPECT_EQ(rdb::storageShadow::metaShadowFilePath(""), "");
}

// ── Wariant metaData z cieniem indeksu ─────────────────────────

struct StorageShadowFixture : public ::testing::Test {
  const std::string file       = "usage_storageShadow.meta";
  const std::string shadowFile = file + ".shadow";

  rdb::Descriptor descriptor;

  const std::vector<bool> allPresent = {false, false, false};
  const std::vector<bool> allNull    = {true, true, true};

  void SetUp() override {
    descriptor.append({{"val", 8, 0, rdb::DOUBLE}, {"flag", 4, 0, rdb::INTEGER}, {"temp", 8, 0, rdb::DOUBLE}});
  }
  void TearDown() override {
    std::remove(file.c_str());
    std::remove(shadowFile.c_str());
  }
};

// ---------------------------------------------------------------------------
// Scenariusz 1: Aktualizacja rekordu trafia do cienia, główny indeks nietknięty
//
// onRecordModified() nie modyfikuje głównego indeksu, lecz dopisuje nadpisanie
// wzorca null do cienia indeksu (.meta.shadow). Główny indeks pozostaje spójny
// z głównym plikiem danych; cień indeksu jest spójny z cieniem danych.
// ---------------------------------------------------------------------------
TEST_F(StorageShadowFixture, scenariusz_nadpisanie_w_cieniu) {
  // covers: fagrp.group-file.6~1, storageshadow.storage-shadow.3~1
  rdb::storageShadow meta(descriptor, file);

  // 5 rekordów allNull trafia do głównego indeksu (append nie używa cienia).
  for (int i = 0; i < 5; ++i)
    meta.onRecordAppended(allNull);

  // Korekta rekordu 2 → nadpisanie w .meta.shadow.
  ASSERT_RDB_OK(meta.onRecordModified(2, allPresent));

  // Widok logiczny uwzględnia nadpisanie...
  EXPECT_EQ(meta.getNullBitset(2), allPresent);
  EXPECT_EQ(meta.getNullBitset(1), allNull);

  // ...ale główny indeks pozostaje nietknięty (1 segment RLE [allNull,5]).
  auto segs = meta.segments();
  EXPECT_EQ(segs.size(), 1U);
  EXPECT_EQ(segs[0].recordCount, 5U);

  // Plik cienia indeksu powstał obok głównego.
  EXPECT_TRUE(std::filesystem::exists(shadowFile));

  // Aktualizacja poza zakresem głównego indeksu jest odrzucana - błędem Errc::Logic (do 2026-10
  // rzutem std::out_of_range).
  EXPECT_RDB_ERROR(meta.onRecordModified(5, allPresent), rdb::Errc::Logic, "out of range");
}

// ---------------------------------------------------------------------------
// Scenariusz 2: Persystencja cienia po restarcie i mergeShadow()
//
// Nowa instancja wczytuje nadpisania z pliku cienia w konstruktorze.
// mergeShadow() scala nadpisania do głównego indeksu i usuwa cień
// (jak merge() pliku cienia danych).
// ---------------------------------------------------------------------------
TEST_F(StorageShadowFixture, scenariusz_persystencja_i_merge) {
  // covers: storageshadow.storage-shadow.4~1, storageshadow.storage-shadow.5~1
  {
    rdb::storageShadow meta(descriptor, file);
    for (int i = 0; i < 5; ++i)
      meta.onRecordAppended(allNull);
    ASSERT_RDB_OK(meta.onRecordModified(2, allPresent));
  }

  // Persystencja cienia po restarcie: nadpisanie nadal widoczne.
  rdb::storageShadow meta(descriptor, file);
  EXPECT_EQ(meta.getNullBitset(2), allPresent);

  // Scalenie cienia do głównego indeksu - jak merge() pliku cienia danych.
  ASSERT_RDB_OK(meta.mergeShadow());

  // Teraz główny indeks jest rozbity na 3 segmenty, a cień usunięty.
  auto segs = meta.segments();
  EXPECT_EQ(segs.size(), 3U);
  EXPECT_EQ(segs[1].nullBitset, allPresent);
  EXPECT_FALSE(std::filesystem::exists(shadowFile));
  EXPECT_EQ(meta.getNullBitset(2), allPresent);
}

// ---------------------------------------------------------------------------
// Scenariusz 3: discardShadow() odrzuca cień bez scalania; reset() czyści oba
//
// discardShadow() odzwierciedla usunięcie pliku .shadow danych bez merge -
// widok wraca do głównego indeksu. reset() (purge/rotacja w storage) czyści
// główny indeks i odrzuca cień.
// ---------------------------------------------------------------------------
TEST_F(StorageShadowFixture, scenariusz_discard_i_reset) {
  // covers: metadata.meta-data.20~1, metashadow.meta-shadow.5~1, storageshadow.storage-shadow.6~1
  // covers: storageshadow.storage-shadow.7~1
  rdb::storageShadow meta(descriptor, file);
  for (int i = 0; i < 3; ++i)
    meta.onRecordAppended(allNull);
  ASSERT_RDB_OK(meta.onRecordModified(1, allPresent));
  ASSERT_TRUE(std::filesystem::exists(shadowFile));

  meta.discardShadow();
  EXPECT_EQ(meta.getNullBitset(1), allNull);  // nadpisanie odrzucone - widok z głównego indeksu
  EXPECT_FALSE(std::filesystem::exists(shadowFile));

  ASSERT_RDB_OK(meta.onRecordModified(1, allPresent));
  meta.reset();
  EXPECT_TRUE(meta.isEmpty());
  EXPECT_FALSE(std::filesystem::exists(shadowFile));
}

TEST_F(StorageShadowFixture, polymorphic_updates_preserve_main_bytes_and_merge_in_arrival_order) {
  // covers: metadata.meta-data.20~1, metashadow.meta-shadow.5~1, storage.storage.6~1, storageshadow.storage-shadow.2~1
  // covers: storageshadow.storage-shadow.5~1
  const auto bytes = [&] {
    std::ifstream input(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  {
    rdb::storageShadow shadow(descriptor, file);
    rdb::metaData &base = shadow;
    base.onRecordAppended(allPresent);
    base.onRecordAppended(allNull);
    base.flushCurrentEntry();
    const auto mainBytes = bytes();
    ASSERT_RDB_OK(base.onRecordModified(0, allNull));
    ASSERT_RDB_OK(base.onRecordModified(0, allPresent));
    ASSERT_RDB_OK(base.onRecordModified(1, allPresent));
    EXPECT_EQ(bytes(), mainBytes);
    EXPECT_EQ(base.getNullBitset(0), allPresent);
    EXPECT_EQ(base.getNullBitset(1), allPresent);
    ASSERT_RDB_OK(shadow.mergeShadow());
    EXPECT_FALSE(std::filesystem::exists(shadowFile));
  }
  rdb::metaData reopened(descriptor, file);
  EXPECT_EQ(reopened.totalRecords(), 2U);
  EXPECT_EQ(reopened.getNullBitset(0), allPresent);
  EXPECT_EQ(reopened.getNullBitset(1), allPresent);
}

// ---------------------------------------------------------------------------
// Nadpisanie, ktorego nie dalo sie zapisac (#700): zamkniecie ponawia zapis, a magazyn odlaczony od plikow
// przed ich usunieciem nie odtwarza cienia.
// ---------------------------------------------------------------------------
TEST_F(StorageShadowFixture, zamkniecie_ponawia_zapis_cienia_o_ile_nie_odlaczono_pliku) {
  // covers: storageshadow.storage-shadow.10~1, metashadow.meta-shadow.8~1, metashadow.meta-shadow.9~1
  for (const bool abandoned : {false, true}) {
    SCOPED_TRACE(abandoned);
    std::filesystem::remove(file);
    std::filesystem::remove(shadowFile);
    {
      rdb::storageShadow meta(descriptor, file);
      meta.onRecordAppended(allPresent);
      meta.flushCurrentEntry();
      std::filesystem::create_directory(shadowFile);
      ASSERT_RDB_OK(meta.onRecordModified(0, allNull));
      std::filesystem::remove(shadowFile);
      EXPECT_EQ(meta.getNullBitset(0), allNull);
      if (abandoned) meta.abandonFile();
    }
    EXPECT_EQ(std::filesystem::exists(shadowFile), !abandoned);
    if (!abandoned) {
      EXPECT_EQ(rdb::storageShadow(descriptor, file).getNullBitset(0), allNull);
    }
  }
}
