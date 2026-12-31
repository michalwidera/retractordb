#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "rdb/descriptor.hpp"
#include "rdb/faccfs.hpp"
#include "rdb/faccposix.hpp"
#include "rdb/fainterface.hpp"
#include "rdb/memoryStore.hpp"
#include "rdb/payload.hpp"
#include "rdb/storage.hpp"
#include "rdb/storageRotation.hpp"
#include "rdbResult.hpp"

// Tests intentionally use raw arrays and direct optional access to exercise binary storage semantics.
// NOLINTBEGIN(modernize-avoid-c-arrays,bugprone-unchecked-optional-access)

// ctest -R '^ut-test_rdb' -V

const uint AREA_SIZE = 10;

// Helper: build a single-field Descriptor matching AREA_SIZE bytes
static rdb::Descriptor makeDesc(size_t size) { return {"f", static_cast<int>(size), 1, rdb::BYTE}; }

template <typename T, typename K>
bool test_1() {
  const int noPerCounter = -1;
  K binary1("testfile-fstream", makeDesc(AREA_SIZE), noPerCounter);
  {
    T xData[AREA_SIZE];
    std::memcpy(xData, "test data", AREA_SIZE);

    binary1.write(xData);

    if (std::memcmp(xData, "test data", AREA_SIZE) != 0) return false;

    T yData[AREA_SIZE];
    binary1.read(yData, 0);

    if (std::memcmp(yData, "test data", AREA_SIZE) != 0) return false;
  }
  auto statusRemove1 = remove(binary1.name().c_str());
  return static_cast<bool>(statusRemove1 == 0);
}

template <typename T, typename K>
bool test_2() {
  const int noPerCounter = -1;
  K dataStore("testfile-fstream", makeDesc(AREA_SIZE), noPerCounter);
  {
    T xData[AREA_SIZE];
    std::memcpy(xData, "test data", AREA_SIZE);

    dataStore.write(xData);
    dataStore.write(xData);  // Add one extra record

    if (std::memcmp(xData, "test data", AREA_SIZE) != 0) return false;

    T yData[AREA_SIZE];
    dataStore.read(yData, 0);

    if (std::memcmp(yData, "test data", AREA_SIZE) != 0) return false;
  }
  auto statusRemove1 = remove(dataStore.name().c_str());
  return static_cast<bool>(statusRemove1 == 0);
}

template <typename T, typename K>
bool test_3() {
  const int noPerCounter = -1;
  K dataStore("testfile-fstream", makeDesc(AREA_SIZE), noPerCounter);
  {
    T xData[AREA_SIZE];

    std::memcpy(xData, "test aaaa", AREA_SIZE);
    dataStore.write(xData);

    std::memcpy(xData, "test bbbb", AREA_SIZE);
    dataStore.write(xData);

    std::memcpy(xData, "test cccc", AREA_SIZE);
    dataStore.write(xData);

    std::memcpy(xData, "test xxxx", AREA_SIZE);
    dataStore.write(xData, AREA_SIZE);  // <- Update

    std::memcpy(xData, "test dddd", AREA_SIZE);
    dataStore.write(xData);

    T yData[AREA_SIZE];

    dataStore.read(yData, 0);

    if (std::memcmp(yData, "test aaaa", AREA_SIZE) != 0) return false;

    dataStore.read(yData, AREA_SIZE);

    if (std::memcmp(yData, "test xxxx", AREA_SIZE) != 0) return false;
  }
  auto statusRemove1 = remove(dataStore.name().c_str());
  return static_cast<bool>(statusRemove1 == 0);
}

TEST(xrdb, test_storage) {
  // covers: storage.storage.1~1, storage.storage.5~1
  // This structure is tricky
  // If not aligned - size is 15
  // If aligned - size is 16
  // Note that this should be packed and size should be 15

  union dataPayload {
    uint8_t ptr[15];
    struct __attribute__((packed)) {
      char Name[10];    // 10
      uint8_t Control;  // 1
      int TLen;         // 4
    };
  };

  static_assert(sizeof(dataPayload) == 15);

  auto dataDescriptor{rdb::Descriptor("Name", 1, 10, rdb::STRING) +  //
                      rdb::Descriptor("Control", 1, 1, rdb::BYTE) +  //
                      rdb::Descriptor("TLen", 4, 1, rdb::INTEGER)};

  // This assert will fail is structure is not packed.
  EXPECT_TRUE(dataDescriptor.getSizeInBytes() == sizeof(dataPayload));

  auto dAcc2Owner     = rdbtest::ok(rdb::storage::create("datafile-fstream2", "datafile-fstream2", ""));
  rdb::storage &dAcc2 = *dAcc2Owner;

  EXPECT_RDB_OK(dAcc2.attachDescriptor(&dataDescriptor));
  dAcc2.setDisposable(true);

  auto *pl = dAcc2.getPayload();

  pl->setItem(0, std::string("test data"));
  pl->setItem(1, static_cast<uint8_t>(0x22));
  pl->setItem(2, 0x66);

  // Verify fieldByteOffset("TLen") points to the correct location in raw memory
  {
    int tlenViaOffset;
    std::memcpy(&tlenViaOffset, pl->span().data() + dAcc2.descriptor.fieldByteOffset("TLen"), sizeof(int));
    EXPECT_EQ(std::any_cast<int>(pl->getItem(2).value()), tlenViaOffset);
  }

  ASSERT_EQ(rdbtest::ok(dAcc2.write()), rdb::WriteStatus::Ok);
  ASSERT_EQ(rdbtest::ok(dAcc2.write()), rdb::WriteStatus::Ok);
  ASSERT_EQ(rdbtest::ok(dAcc2.write()), rdb::WriteStatus::Ok);

  pl->setItem(0, std::string("xxxx xxxx"));
  pl->setItem(1, static_cast<uint8_t>(0x33));
  pl->setItem(2, 0x67);

  ASSERT_EQ(rdbtest::ok(dAcc2.write(1)), rdb::WriteStatus::Ok);

  static_cast<void>(dAcc2.revRead(dAcc2.getRecordsCount() - 1 - 1));

  EXPECT_EQ(std::any_cast<std::string>(pl->getItem(0).value()), "xxxx xxxx");
  EXPECT_EQ(std::any_cast<int>(pl->getItem(2).value()), 0x67);
  EXPECT_EQ(std::any_cast<uint8_t>(pl->getItem(1).value()), 0x33);
}

// ---------------------------------------------------------------------------
// Dysponowalny storage (setDisposable(true)) nie zostawia po sobie żadnych
// plików po destrukcji - ani danych, ani deskryptora, ani indeksu metadanych
// (.meta). Bez odłączenia metaData_ od pliku przed usunięciem
// (storage::~storage() woła metaData_->abandonFile()), automatyczny
// destruktor metaData_ (flushCurrentEntry()) odtworzyłby właśnie skasowany
// plik .meta, bo appendEntry() otwiera plik trybem ios::app.
// ---------------------------------------------------------------------------
TEST(xrdb, test_storage_disposal_removes_all_files) {
  // covers: storage.storage.2~2
  const std::string qryId = "disposal-fstream";
  auto desc               = makeDesc(AREA_SIZE);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(qryId, qryId, ""));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    s.setDisposable(true);

    auto *pl = s.getPayload();
    uint8_t xData[AREA_SIZE];
    std::memcpy(xData, "test data", AREA_SIZE);
    std::memcpy(pl->span().data(), xData, AREA_SIZE);

    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
  }  // ~storage(): isDisposable_ => usuwa plik danych, .desc i .meta

  EXPECT_FALSE(std::filesystem::exists(qryId));
  EXPECT_FALSE(std::filesystem::exists(qryId + ".desc"));
  EXPECT_FALSE(std::filesystem::exists(qryId + ".meta"));
}

// Cien i segmenty retencji naleza do magazynu tak samo jak plik danych. Do 0.1.16 zostawaly po `quitdrop`: cien
// nadpisywal rekordy nowej bazy o tej samej nazwie, a segmenty wracaly do niej razem z danymi (#707).
TEST(xrdb, disposable_storage_leaves_no_file_of_any_type) {
  // covers: storage.storage.2~2, fagrp.group-file.16~1, fainterface.file-interface.9~1
  namespace fs       = std::filesystem;
  const fs::path dir = "disposable_storage";
  const auto field   = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  const auto use = [&](const std::string &type, const rdb::Descriptor &descriptor, const bool disposable) {
    SCOPED_TRACE(type + (descriptor == field && descriptor.size() == field.size() ? "" : " RETENTION"));
    rdb::Descriptor schema = descriptor + rdb::Descriptor(type, 0, 0, rdb::TYPE);
    auto owner             = rdbtest::ok(rdb::storage::create("o", "o", dir.string()));
    rdb::storage &s        = *owner;
    ASSERT_RDB_OK(s.attachDescriptor(&schema));
    EXPECT_EQ(s.getRecordsCount(), 0U) << "rekordy poprzedniej bazy";
    s.setDisposable(disposable);
    for (int value = 1; value <= 5; ++value) {
      s.getPayload()->setItem(0, value);
      ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    }
    ASSERT_EQ(rdbtest::ok(s.read(4)), rdb::ReadStatus::Ok);
    EXPECT_EQ(std::any_cast<int>(s.getPayload()->getItem(0).value()), 5) << "wartosc z cienia poprzedniej bazy";
    s.getPayload()->setItem(0, 9);
    ASSERT_EQ(rdbtest::ok(s.write(4)), rdb::WriteStatus::Ok);
  };
  const auto left = [&dir] {
    std::set<std::string> names;
    for (const auto &entry : fs::directory_iterator(dir))
      names.insert(entry.path().filename().string());
    return names;
  };

  for (const std::string type : {"DEFAULT", "DIRECT", "POSIX", "POSIXSHD", "GENERIC", "MEMORY"}) {
    for (const bool retention : {false, true}) {
      if (retention && type != "DEFAULT" && type != "DIRECT") continue;
      fs::remove_all(dir);
      fs::create_directory(dir);
      // Pliki o podobnych nazwach nie naleza do tego magazynu.
      const std::set<std::string> foreign = {"o_segment_x", "oo", "oo_segment_0", retention ? "o.old1" : "o_segment_7"};
      for (const auto &name : foreign)
        std::ofstream(dir / name) << "obcy";
      const auto descriptor = retention ? field + rdb::Descriptor("", 3, 2, rdb::RETENTION) : field;
      use(type, descriptor, true);
      EXPECT_EQ(left(), foreign) << type << " retention=" << retention;
      use(type, descriptor, true);
      EXPECT_EQ(left(), foreign) << type << " retention=" << retention << ", druga baza";
    }
  }
  fs::remove_all(dir);
}

TEST(crdb, genericBinaryFile_byte) {
  auto result1 = test_1<uint8_t, rdb::genericBinaryFile>();
  EXPECT_TRUE(result1);
  auto result2 = test_2<uint8_t, rdb::genericBinaryFile>();
  EXPECT_TRUE(result2);
  auto result3 = test_3<uint8_t, rdb::genericBinaryFile>();
  EXPECT_TRUE(result3);
}

TEST(crdb, posixBinaryFile_byte) {
  auto result1 = test_1<uint8_t, rdb::posixBinaryFile>();
  EXPECT_TRUE(result1);
  auto result2 = test_2<uint8_t, rdb::posixBinaryFile>();
  EXPECT_TRUE(result2);
  auto result3 = test_3<uint8_t, rdb::posixBinaryFile>();
  EXPECT_TRUE(result3);
}

TEST(xrdb, storage_persists_null_flags_via_metadata_stream) {
  const std::string streamName = "ut-null-meta-stream";
  const std::string dataFile   = "ut-null-meta-stream.bin";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    s.setDisposable(true);

    auto *pl = s.getPayload();

    pl->setItem(0, std::nullopt);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    pl->setItem(0, 77);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    ASSERT_EQ(rdbtest::ok(s.read(0)), rdb::ReadStatus::Ok);
    EXPECT_FALSE(pl->getItem(0).has_value());

    ASSERT_EQ(rdbtest::ok(s.read(1)), rdb::ReadStatus::Ok);
    ASSERT_TRUE(pl->getItem(0).has_value());
    EXPECT_EQ(std::any_cast<int>(pl->getItem(0).value()), 77);
  }

  std::filesystem::remove(metaFile);
}

// Rekord, ktorego nie ma, jest wartoscia NIEOKRESLONA - nie zerem.
//
// Do 2026-09-23 read() zwracalo `bool`, ktory nie mial jak tego powiedziec: kazda prawdziwa awaria
// konczyla sie FatalError, a brak rekordu wracal jako `true` z pamiecia wyzerowana i JAWNIE
// oznaczona jako nie-null. Przez to semantyka pochlaniania NULL-i sie nie wlaczala, a obsluga bledu
// u trzech wolajacych byla martwa. Ten test pilnuje obu polowek kontraktu naraz: statusu i bitsetu.
TEST(xrdb, storage_read_beyond_last_record_reports_no_such_record) {
  // covers: storage.storage.5~1
  const std::string streamName = "ut-no-such-record";
  const std::string dataFile   = "ut-no-such-record.bin";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER) + rdb::Descriptor("b", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    s.setDisposable(true);

    auto *pl = s.getPayload();
    pl->setItem(0, 11);
    pl->setItem(1, 22);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    // Rekord istniejacy: status Ok i wartosci nietkniete.
    ASSERT_EQ(rdbtest::ok(s.read(0)), rdb::ReadStatus::Ok);
    ASSERT_TRUE(pl->getItem(0).has_value());
    EXPECT_EQ(std::any_cast<int>(pl->getItem(0).value()), 11);

    // Rekord tuz za koncem magazynu: status NoSuchRecord, a KAZDE pole jest NULL - nie zerem.
    // Gdyby bitset mowil "nie-null", reduktor zlozylby to zero do MIN/MAX/SUM/AVG zamiast pominac,
    // a porownanie z zerem nie odroznilo by braku danych od danych rownych zeru.
    EXPECT_EQ(rdbtest::ok(s.read(1)), rdb::ReadStatus::NoSuchRecord);
    EXPECT_FALSE(pl->getItem(0).has_value());
    EXPECT_FALSE(pl->getItem(1).has_value());

    // Pozycja daleko za koncem - ten sam kontrakt, bez wzgledu na to, jak daleko.
    EXPECT_EQ(rdbtest::ok(s.read(99)), rdb::ReadStatus::NoSuchRecord);
    EXPECT_FALSE(pl->getItem(0).has_value());
  }

  std::filesystem::remove(metaFile);
}

// Zapis do zrodla deklarowanego jest odmowa, nie awaria (#269).
//
// Do 2026-10-03 write() zwracalo `bool` o jednej mozliwej wartosci, a akcesor zrodla tylko do
// odczytu odpowiadal ENOTSUP, co konczylo proces przez FatalError. Test pilnuje, ze odmowa wraca
// jako WriteStatus::ReadOnly, a licznik rekordow i plik zrodla zostaja nietkniete.
TEST(xrdb, storage_append_to_declared_source_reports_read_only) {
  const std::string streamName = "ut-readonly-source";
  const std::string dataFile   = "ut-readonly-source.txt";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string content    = "1 2\n";

  {
    std::ofstream(dataFile) << content;
    std::ofstream(descFile) << "{\tINTEGER a\n\tINTEGER b\n\tREF \"" << dataFile << "\"\n\tTYPE TEXTSOURCE\n}\n";
  }

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, streamName, "."));
    rdb::storage &s = *sOwner;
    ASSERT_RDB_OK(s.attachDescriptor());
    ASSERT_TRUE(s.isDeclared());

    EXPECT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::ReadOnly);
    EXPECT_EQ(s.getRecordsCount(), 0);
  }

  std::ifstream in(dataFile);
  std::stringstream after;
  after << in.rdbuf();
  EXPECT_EQ(after.str(), content);

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
}

// Magazyn pusty: pierwszy odczyt nie ma czego zwrocic. Ta sciezka jest zywa w silniku, bo
// revRead(0) nad strumieniem bez rekordow liczy `0 - 0 - 1` i wchodzi tu z pozycja SIZE_MAX.
TEST(xrdb, storage_read_from_empty_storage_reports_no_such_record) {
  const std::string streamName = "ut-empty-storage";
  const std::string dataFile   = "ut-empty-storage.bin";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    s.setDisposable(true);

    ASSERT_EQ(s.getRecordsCount(), 0U);
    EXPECT_EQ(rdbtest::ok(s.read(0)), rdb::ReadStatus::NoSuchRecord);
    EXPECT_FALSE(s.getPayload()->getItem(0).has_value());

    EXPECT_EQ(rdbtest::ok(s.revRead(0)), rdb::ReadStatus::NoSuchRecord);
    EXPECT_FALSE(s.getPayload()->getItem(0).has_value());
  }

  std::filesystem::remove(metaFile);
}

TEST(xrdb, storage_updates_null_flags_on_record_modify) {
  const std::string streamName = "ut-null-meta-modify";
  const std::string dataFile   = "ut-null-meta-modify.bin";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    s.setDisposable(true);

    auto *pl = s.getPayload();

    pl->setItem(0, 123);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    pl->setItem(0, std::nullopt);
    ASSERT_EQ(rdbtest::ok(s.write(0)), rdb::WriteStatus::Ok);

    ASSERT_EQ(rdbtest::ok(s.read(0)), rdb::ReadStatus::Ok);
    EXPECT_FALSE(pl->getItem(0).has_value());
  }

  std::filesystem::remove(metaFile);
}

TEST(xrdb, storage_purge_resets_metadata_stream_state) {
  // covers: storage.storage.9~1
  const std::string streamName = "ut-purge-meta-reset";
  const std::string dataFile   = "ut-purge-meta-reset.bin";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  // Clean up any stale files from a previous failed run
  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
  std::filesystem::remove("./" + dataFile + ".shadow");

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));

    auto *pl = s.getPayload();

    pl->setItem(0, std::nullopt);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    ASSERT_EQ(s.getRecordsCount(), 1U);

    ASSERT_RDB_OK(s.purge());
    ASSERT_EQ(s.getRecordsCount(), 0U);

    pl->setItem(0, 1234);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    ASSERT_EQ(s.getRecordsCount(), 1U);

    ASSERT_EQ(rdbtest::ok(s.read(0)), rdb::ReadStatus::Ok);
    ASSERT_TRUE(pl->getItem(0).has_value());
    EXPECT_EQ(std::any_cast<int>(pl->getItem(0).value()), 1234);
  }

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
  std::filesystem::remove("./" + dataFile + ".shadow");
}

TEST(xrdb, storage_first_write_persists_first_meta_record) {
  const std::string streamName = "ut-meta-first-record";
  const std::string dataFile   = "ut-meta-first-record.bin";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));

    auto *pl = s.getPayload();
    pl->setItem(0, std::nullopt);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    // Meta index is flushed to disk at destructor (lazy-write per spec):
    // "zapis pierwszego rekordu do pliku indeksu nie jest wymagany natychmiast"
  }

  // After storage is closed, meta file must contain at least one RLE entry
  ASSERT_TRUE(std::filesystem::exists(metaFile));
  constexpr uintmax_t headerSize = sizeof(int64_t);
  EXPECT_GT(std::filesystem::file_size(metaFile), headerSize);

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
}

TEST(xrdb, storage_auto_gap_detection_marks_gap_after_null_records) {
  // covers: storage.storage.10~1
  const std::string streamName = "ut-auto-gap";
  const std::string dataFile   = "ut-auto-gap.bin";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));

    // nullFillCount=2: first 2 consecutive all-null appends go to storage (nullfill phase)
    // gap phase starts when consecutiveNullCount_ > nullFillCount_
    s.configureGapDetection(boost::rational<int>(1, 100), 2);

    auto *pl = s.getPayload();
    const std::vector<bool> allNull(desc.size(), true);
    const std::vector<bool> nonNull(desc.size(), false);

    // Nullfill phase: 2 all-null records written to storage as records 0 and 1
    pl->setNullBitset(allNull);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    // Gap phase: 2 more all-null records NOT written to storage (activeGapDuration_ = 2)
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    // Non-null record: flushPendingGap(2) marks gap, then written as record 2
    pl->setNullBitset(nonNull);
    pl->setItem(0, 42);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    EXPECT_TRUE(s.hasGapBefore(2));
  }

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
}

TEST(xrdb, storage_gap_flushed_on_destructor) {
  // covers: metadata.meta-data.10~1
  const std::string streamName = "ut-auto-gap-dtor";
  const std::string dataFile   = "ut-auto-gap-dtor.bin";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    s.configureGapDetection(boost::rational<int>(1, 100), 1);

    auto *pl = s.getPayload();
    const std::vector<bool> allNull(desc.size(), true);

    // Nullfill phase: 1 all-null record written to storage as record 0
    pl->setNullBitset(allNull);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    // Gap phase: 1 more all-null record NOT written (activeGapDuration_ = 1)
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    // Destructor fires here - flushPendingGap() must persist the gap to meta file
  }

  // Reopen and verify gap was saved
  {
    auto s2Owner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s2 = *s2Owner;
    EXPECT_RDB_OK(s2.attachDescriptor(&desc));

    // Record 0 was written; gap marker should be before record 1 (which doesn't exist yet,
    // but isGapBefore is based on meta entries, not record count)
    EXPECT_TRUE(s2.hasGapBefore(1));
  }

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
}

TEST(xrdb, storage_auto_gap_not_triggered_on_fast_writes) {
  const std::string streamName = "ut-auto-gap-fast";
  const std::string dataFile   = "ut-auto-gap-fast.bin";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));

    // rInterval=1 (1 second), nullFillCount=2
    // All writes happen within milliseconds so no gap should be detected
    s.configureGapDetection(boost::rational<int>(1), 2);

    auto *pl = s.getPayload();

    for (int i = 0; i < 5; ++i) {
      pl->setItem(0, i);
      ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    }

    EXPECT_FALSE(s.hasGapBefore(0));
  }

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
}

TEST(xrdb, storage_auto_gap_not_triggered_on_modify) {
  const std::string streamName = "ut-auto-gap-modify";
  const std::string dataFile   = "ut-auto-gap-modify.bin";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));

    // rInterval=1/100 (10ms), nullFillCount=2
    s.configureGapDetection(boost::rational<int>(1, 100), 2);

    auto *pl = s.getPayload();

    pl->setItem(0, 10);
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

    // Wait longer than threshold
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Modify existing record - auto-gap should NOT be triggered for modifications
    pl->setItem(0, 99);
    ASSERT_EQ(rdbtest::ok(s.write(0)), rdb::WriteStatus::Ok);

    EXPECT_FALSE(s.hasGapBefore(0));
  }

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
}

TEST(xrdb, storage_setSamplingInterval_propagates_to_meta) {
  // covers: storage.storage.10~1
  const std::string streamName = "ut-interval-prop";
  const std::string dataFile   = "ut-interval-prop.bin";
  const std::string descFile   = "./" + streamName + ".desc";
  const std::string metaFile   = "./" + dataFile + ".meta";

  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER);

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(streamName, dataFile, "."));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));

    s.configureGapDetection(boost::rational<int>(1, 10));

    auto *pl = s.getPayload();

    // Write 3 records and verify meta tracks them
    for (int i = 0; i < 3; ++i) {
      pl->setItem(0, i * 10);
      ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    }

    EXPECT_FALSE(s.isMetaIndexEmpty());
    EXPECT_EQ(s.getRecordsCount(), 3U);
  }

  std::filesystem::remove(dataFile);
  std::filesystem::remove(descFile);
  std::filesystem::remove(metaFile);
}

// Rotacja zamyka dane, indeks i oba cienie w tej samej sesji, bez detekcji gap.
// Korekta rekordu 0 sprawdza niepusty cien, a ponowny odczyt archiwum - jego NULL-e.
TEST(xrdb, storage_rotates_data_and_null_indexes_on_shutdown) {
  // covers: metadata.meta-data.14~1, storage.storage.7~1, storage.storage.12~2, storageshadow.storage-shadow.1~1
  // covers: storageshadow.storage-shadow.8~1
  const auto desc = rdb::Descriptor("v", 4, 1, rdb::INTEGER);
  for (const std::string type : {"DIRECT", "DEFAULT", "POSIX", "POSIXSHD", "GENERIC"}) {
    SCOPED_TRACE(type);
    const std::filesystem::path root = "ut-rotation-" + type;
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "view");
    const auto dataFile = root / "result";
    const auto metaFile = root / "result.meta";
    const bool shadow   = type == "DEFAULT" || type == "POSIXSHD";
    for (int session = 0; session < 2; ++session) {
      {
        auto sOwner     = rdbtest::ok(rdb::storage::create("result", "result", root.string(), type, false, false, session));
        rdb::storage &s = *sOwner;
        ASSERT_RDB_OK(s.attachDescriptor(&desc));
        EXPECT_EQ(s.getRecordsCount(), 0U);
        EXPECT_TRUE(s.isMetaIndexEmpty());
        auto *pl = s.getPayload();
        pl->setItem(0, session == 0 ? std::optional<std::any>{std::nullopt} : std::optional<std::any>{42});
        EXPECT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
        pl->setItem(0, 100 + session);
        EXPECT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
        pl->setItem(0, session == 0 ? std::optional<std::any>{77} : std::optional<std::any>{std::nullopt});
        EXPECT_EQ(rdbtest::ok(s.write(0)), rdb::WriteStatus::Ok);
        EXPECT_EQ(rdbtest::ok(s.read(0)), rdb::ReadStatus::Ok);
        EXPECT_EQ(pl->getNullBitset(), std::vector<bool>{session == 1});
        if (session == 0) EXPECT_EQ(std::any_cast<int>(pl->getItem(0).value()), 77);
      }

      const std::string suffix = ".old" + std::to_string(session);
      ASSERT_TRUE(std::filesystem::exists(dataFile.string() + suffix));
      ASSERT_TRUE(std::filesystem::exists(metaFile.string() + suffix));
      EXPECT_FALSE(std::filesystem::exists(dataFile));
      EXPECT_FALSE(std::filesystem::exists(metaFile));
      for (const auto &name : {"result.shadow", "result.meta.shadow"}) {
        EXPECT_FALSE(std::filesystem::exists(root / name));
        EXPECT_EQ(std::filesystem::exists(root / (name + suffix)), shadow);
      }

      // Archiwum odtwarzamy pod nazwami roboczymi, aby sprawdzic normalna sciezke storage::read.
      for (const auto &name : {"result", "result.meta", "result.shadow", "result.meta.shadow"}) {
        if (!shadow && std::string(name).ends_with("shadow")) continue;
        std::filesystem::copy_file(root / (name + suffix), root / "view" / name,
                                   std::filesystem::copy_options::overwrite_existing);
      }
      {
        auto viewOwner = rdbtest::ok(rdb::storage::create("result", "result", (root / "view").string(), type, false, false, -1));
        rdb::storage &view = *viewOwner;
        ASSERT_RDB_OK(view.attachDescriptor(&desc));
        EXPECT_EQ(view.getRecordsCount(), 2U);
        EXPECT_EQ(rdbtest::ok(view.read(0)), rdb::ReadStatus::Ok);
        EXPECT_EQ(view.getPayload()->getNullBitset(), std::vector<bool>{session == 1});
        if (session == 0) EXPECT_EQ(std::any_cast<int>(view.getPayload()->getItem(0).value()), 77);
        EXPECT_EQ(rdbtest::ok(view.read(1)), rdb::ReadStatus::Ok);
        EXPECT_EQ(view.getPayload()->getNullBitset(), std::vector<bool>{false});
        EXPECT_EQ(std::any_cast<int>(view.getPayload()->getItem(0).value()), 100 + session);
      }
    }
    std::filesystem::remove_all(root);
  }
}

// When data and meta counts match (no rotation), configureGapDetection must NOT
// rotate the meta index - existing records remain accessible.
// Uklad NULL zmienia sie co rekord, wiec bez przycinania indeks mialby tyle wpisow, ile zapisano rekordow - takze
// tych, ktorych magazyn juz nie trzyma (#707). Granica ma zalezec od liczby rekordow zachowanych, nie zapisanych.
TEST(xrdb, null_index_size_follows_the_retained_records) {
  // covers: storage.storage.13~1, metadata.meta-data.22~1
  constexpr int written          = 5000;
  constexpr uintmax_t entryBytes = sizeof(uint8_t) + (2 * sizeof(size_t)) + 1;
  constexpr uintmax_t sizeLimit  = 200 * entryBytes;
  const auto root                = std::filesystem::temp_directory_path() / "test_rdb_null_index_size";
  const auto isNull              = [](const int record) { return record % 2 == 1; };

  for (const std::string type : {"DEFAULT", "DIRECT", "MEMORY"}) {
    SCOPED_TRACE(type);
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const bool inMemory = type == "MEMORY";
    const int retained  = inMemory ? 8 : 30;
    auto descriptor     = rdb::Descriptor("a", 4, 1, rdb::INTEGER) + rdb::Descriptor(type, 0, 0, rdb::TYPE) +
                      (inMemory ? rdb::Descriptor("retention-mem", retained, 1, rdb::RETMEMORY)
                                : rdb::Descriptor("retention", 3, 10, rdb::RETENTION));

    const auto expectRetained = [&](rdb::storage &stream) {
      ASSERT_EQ(stream.getRecordsCount(), written);
      for (int back = 0; back < retained; ++back) {
        const int record = written - 1 - back;
        ASSERT_EQ(rdbtest::ok(stream.revRead(back)), rdb::ReadStatus::Ok) << record;
        ASSERT_EQ(stream.getPayload()->getNullBitset().front(), isNull(record)) << record;
      }
    };
    {
      auto owner           = rdbtest::ok(rdb::storage::create("bounded", "bounded", root.string(), type));
      rdb::storage &stream = *owner;
      ASSERT_RDB_OK(stream.attachDescriptor(&descriptor));
      uintmax_t largest = 0;
      for (int record = 0; record < written; ++record) {
        std::vector<bool> nulls(descriptor.size(), false);
        nulls.front() = isNull(record);
        stream.getPayload()->setItem(0, record);
        stream.getPayload()->setNullBitset(nulls);
        ASSERT_EQ(rdbtest::ok(stream.write()), rdb::WriteStatus::Ok);
        if (!inMemory) largest = std::max(largest, std::filesystem::file_size(root / "bounded.meta"));
      }
      EXPECT_LT(largest, sizeLimit);
      EXPECT_EQ(std::filesystem::exists(root / "bounded.meta"), !inMemory);
      expectRetained(stream);
    }
    if (!inMemory) {
      auto reopened = rdbtest::ok(rdb::storage::create("bounded", "bounded", root.string(), type));
      ASSERT_RDB_OK(reopened->attachDescriptor());
      expectRetained(*reopened);
    }
  }
  std::filesystem::remove_all(root);
}

// #742: granica musi zgadzac sie z tym, co read() naprawde odda - rekord z niej jest, a poprzedni juz nie.
TEST(xrdb, first_retained_is_the_oldest_readable_record) {
  // covers: storage.storage.16~1
  constexpr std::size_t written = 40;
  constexpr int ring            = 8;
  const auto root               = std::filesystem::temp_directory_path() / "test_rdb_first_retained";
  // RETENTION 10 2: po rotacji zostaje pelny segment i niepelny, wiec granica skacze co 10 rekordow.
  const auto segmented = [](const std::size_t count) { return count <= 20 ? 0 : (((count - 1) / 10) - 1) * 10; };
  const auto ringed    = [](const std::size_t count) { return count - std::min<std::size_t>(count, ring); };
  const auto unlimited = [](const std::size_t) { return std::size_t{0}; };
  const auto disk      = rdb::Descriptor("retention", 2, 10, rdb::RETENTION);

  struct Scenario {
    std::string type;
    rdb::Descriptor policy;
    std::function<std::size_t(std::size_t)> oldest;
  };
  for (const auto &[type, policy, oldest] :
       {Scenario{.type = "DEFAULT", .policy = disk, .oldest = segmented},
        Scenario{.type = "DIRECT", .policy = disk, .oldest = segmented},
        Scenario{.type = "MEMORY", .policy = rdb::Descriptor("retention-mem", ring, 1, rdb::RETMEMORY), .oldest = ringed},
        Scenario{.type = "DEFAULT", .policy = rdb::Descriptor(), .oldest = unlimited}}) {
    SCOPED_TRACE(type);
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto descriptor = rdb::Descriptor("a", 4, 1, rdb::INTEGER) + rdb::Descriptor(type, 0, 0, rdb::TYPE) + policy;

    const auto expectOldest = [&](rdb::storage &stream, const std::size_t count) {
      ASSERT_EQ(stream.getRecordsCount(), count);
      ASSERT_EQ(stream.firstRetained(), oldest(count)) << count;
      if (count == 0) return;
      ASSERT_EQ(rdbtest::ok(stream.read(stream.firstRetained())), rdb::ReadStatus::Ok) << count;
      ASSERT_EQ(std::any_cast<int>(*stream.getPayload()->getItem(0)), static_cast<int>(oldest(count))) << count;
    };
    {
      auto owner           = rdbtest::ok(rdb::storage::create("kept", "kept", root.string(), type));
      rdb::storage &stream = *owner;
      ASSERT_RDB_OK(stream.attachDescriptor(&descriptor));
      expectOldest(stream, 0);
      for (std::size_t record = 0; record < written; ++record) {
        stream.getPayload()->setItem(0, static_cast<int>(record));
        ASSERT_EQ(rdbtest::ok(stream.write()), rdb::WriteStatus::Ok);
        expectOldest(stream, record + 1);
        // Pierscien MEMORY oddalby tu cudzy rekord, a nie blad, dlatego sprawdzany jest tylko dysk.
        if (type != "MEMORY" && stream.firstRetained() > 0)
          EXPECT_RDB_ERROR(stream.read(stream.firstRetained() - 1), rdb::Errc::IO);
      }
    }
    if (type != "MEMORY") {
      auto reopened = rdbtest::ok(rdb::storage::create("kept", "kept", root.string(), type));
      ASSERT_RDB_OK(reopened->attachDescriptor());
      expectOldest(*reopened, written);
    }
  }

  std::ofstream(root / "input.txt") << "1 2 3";
  const auto source = rdb::Descriptor("a", 4, 1, rdb::INTEGER) + rdb::Descriptor((root / "input.txt").string(), 0, 0, rdb::REF);
  auto declared     = rdbtest::ok(rdb::storage::create("source", "unused", root.string(), "TEXTSOURCE", true));
  ASSERT_RDB_OK(declared->attachDescriptor(&source));
  declared->setCapacity(2);
  for (std::size_t count = 1; count <= 3; ++count) {
    declared->bufferState = rdb::sourceState::flux;
    ASSERT_EQ(rdbtest::ok(declared->revRead(0)), rdb::ReadStatus::Ok);
    declared->fire();
    ASSERT_EQ(declared->getRecordsCount(), count);
    EXPECT_EQ(declared->firstRetained(), count == 3 ? 1U : 0U);
  }
  declared.reset();
  std::filesystem::remove_all(root);
}

TEST(xrdb, storage_no_rotation_when_counts_match) {
  const std::string qryID2    = "ut-no-rotation";
  const std::string dataFile2 = "ut-no-rotation.bin";
  const std::string descFile2 = qryID2 + ".desc";
  const std::string metaFile2 = dataFile2 + ".meta";

  auto desc = rdb::Descriptor("v", 4, 1, rdb::INTEGER);

  // First lifecycle: percounter=-1 so data file is NOT renamed.
  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(qryID2, dataFile2, ".", "POSIX", false, false, -1));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    auto *pl = s.getPayload();
    for (int i = 0; i < 3; ++i) {
      pl->setItem(0, i);
      ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    }
  }

  EXPECT_TRUE(std::filesystem::exists(dataFile2));  // not renamed
  EXPECT_TRUE(std::filesystem::exists(metaFile2));

  // Second lifecycle: counts match → no rotation.
  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(qryID2, dataFile2, ".", "POSIX", false, false, -1));
    rdb::storage &s = *sOwner;
    EXPECT_RDB_OK(s.attachDescriptor(&desc));
    s.configureGapDetection({1, 10});

    // Meta still has the original 3 records (not rotated).
    EXPECT_FALSE(s.isMetaIndexEmpty());
    EXPECT_EQ(s.getRecordsCount(), 3U);
  }

  for (const auto &f : {dataFile2, descFile2, metaFile2})
    std::filesystem::remove(f);
}

TEST(xrdb, startup_gap_uses_the_data_file_age_and_survives_reopen) {
  // covers: metadata.meta-data.15~1, storage.storage.11~1
  const std::filesystem::path root = "ut-startup-gap";
  std::filesystem::remove_all(root);
  std::filesystem::create_directory(root);
  const rdb::Descriptor descriptor("v", 4, 1, rdb::INTEGER);
  {
    auto storage = rdbtest::ok(rdb::storage::create("result", "result", root.string(), "POSIX"));
    ASSERT_RDB_OK(storage->attachDescriptor(&descriptor));
    storage->getPayload()->setItem(0, 7);
    ASSERT_EQ(rdbtest::ok(storage->write()), rdb::WriteStatus::Ok);
  }
  std::filesystem::last_write_time(root / "result", std::filesystem::file_time_type::clock::now() - std::chrono::minutes(125));
  {
    auto storage = rdbtest::ok(rdb::storage::create("result", "result", root.string(), "POSIX"));
    ASSERT_RDB_OK(storage->attachDescriptor(&descriptor));
    storage->configureGapDetection({3600, 1});
    EXPECT_TRUE(storage->hasGapBefore(1));
    storage->getPayload()->setItem(0, 99);
    ASSERT_EQ(rdbtest::ok(storage->write()), rdb::WriteStatus::Ok);
    EXPECT_EQ(storage->getRecordsCount(), 2U);
  }
  {
    rdb::metaData reopened(descriptor, (root / "result.meta").string());
    EXPECT_EQ(reopened.totalRecords(), 2U);
    EXPECT_TRUE(reopened.isGapBefore(1));
    const auto segments = reopened.segments();
    ASSERT_EQ(segments.size(), 3U);
    EXPECT_TRUE(segments[1].isGap);
    EXPECT_EQ(segments[1].recordCount, 2U);
  }
  std::filesystem::remove_all(root);
}

// Lista plikow do archiwum decyduje o numerze calej sesji, wiec nie moze pominac zadnego pliku, ktory zamkniecie
// przemianuje, ani podac cudzego. Zmiana numeru obejmuje je wszystkie, takze indeks z cieniem (#740).
TEST(xrdb, storage_lists_every_rotated_file_and_moves_them_under_one_number) {
  // covers: storage.storage.17~1
  const std::filesystem::path root = "ut-rotated-files";
  const rdb::Descriptor descriptor("v", 4, 1, rdb::INTEGER);
  const auto filesIn = [&root] {
    std::vector<std::string> names;
    for (const auto &entry : std::filesystem::directory_iterator(root))
      if (entry.path().extension() != ".desc") names.push_back(entry.path().string());
    std::ranges::sort(names);
    return names;
  };
  for (const std::string type : {"DIRECT", "DEFAULT", "POSIX", "POSIXSHD", "GENERIC", "MEMORY"}) {
    for (const auto &[opened, changed] : std::vector<std::pair<int, int>>{{3, 3}, {3, 8}, {3, rdb::kLiveFile}, {-1, 8}}) {
      SCOPED_TRACE(type + ": " + std::to_string(opened) + " -> " + std::to_string(changed));
      std::filesystem::remove_all(root);
      std::filesystem::create_directory(root);
      const bool rotates = opened >= 0 && type != "MEMORY";
      std::vector<std::string> live;
      {
        auto storage = rdbtest::ok(rdb::storage::create("result", "result", root.string(), type, false, false, opened));
        EXPECT_TRUE(storage->rotatedFiles().empty()) << "przed attachDescriptor() nie ma plikow";
        ASSERT_RDB_OK(storage->attachDescriptor(&descriptor));
        storage->getPayload()->setItem(0, 1);
        EXPECT_EQ(rdbtest::ok(storage->write()), rdb::WriteStatus::Ok);
        EXPECT_EQ(rdbtest::ok(storage->write(0)), rdb::WriteStatus::Ok);
        live       = filesIn();
        auto files = storage->rotatedFiles();
        std::ranges::sort(files);
        EXPECT_EQ(files, rotates ? live : std::vector<std::string>{});
        storage->setRotationNumber(changed);
      }
      if (rotates && changed >= 0)
        for (auto &file : live)
          file = rdb::archiveName(file, changed);
      std::ranges::sort(live);
      EXPECT_EQ(filesIn(), live);
    }
  }
  // Magazyn dysponowalny znika przy zamknieciu, wiec niczego nie archiwizuje.
  auto disposable = rdbtest::ok(rdb::storage::create("result", "result", root.string(), "DEFAULT", false, false, 3));
  ASSERT_RDB_OK(disposable->attachDescriptor(&descriptor));
  EXPECT_FALSE(disposable->rotatedFiles().empty());
  disposable->setDisposable(true);
  EXPECT_TRUE(disposable->rotatedFiles().empty());
  disposable.reset();
  std::filesystem::remove_all(root);
}

TEST(xrdb, empty_data_file_discards_orphaned_metadata_before_the_first_write) {
  // covers: storage.storage.12~2
  const std::filesystem::path root = "ut-orphaned-meta";
  std::filesystem::remove_all(root);
  std::filesystem::create_directory(root);
  const rdb::Descriptor descriptor("v", 4, 1, rdb::INTEGER);
  {
    rdb::metaData orphan(descriptor, (root / "result.meta").string());
    orphan.onRecordAppended({true});
  }
  {
    auto storage = rdbtest::ok(rdb::storage::create("result", "result", root.string(), "POSIX"));
    ASSERT_RDB_OK(storage->attachDescriptor(&descriptor));
    EXPECT_EQ(storage->getRecordsCount(), 0U);
    EXPECT_TRUE(storage->isMetaIndexEmpty());
    EXPECT_EQ(std::filesystem::file_size(root / "result.meta"), 8U);
    storage->getPayload()->setItem(0, 55);
    EXPECT_EQ(rdbtest::ok(storage->write()), rdb::WriteStatus::Ok);
    EXPECT_EQ(rdbtest::ok(storage->read(0)), rdb::ReadStatus::Ok);
    EXPECT_EQ(storage->getPayload()->getNullBitset(), std::vector<bool>{false});
    EXPECT_EQ(std::any_cast<int>(*storage->getPayload()->getItem(0)), 55);
  }
  std::filesystem::remove_all(root);
}

TEST(xrdb, declared_history_replays_values_and_nulls_without_another_source_read) {
  // covers: storage.storage.6~1, storage.storage.8~1
  const std::filesystem::path root = "ut-declared-history";
  std::filesystem::remove_all(root);
  std::filesystem::create_directory(root);
  std::ofstream(root / "input.txt") << "1 NULL 3";
  const auto descriptor =
      rdb::Descriptor("v", 4, 1, rdb::INTEGER) + rdb::Descriptor((root / "input.txt").string(), 0, 0, rdb::REF);
  {
    auto storage = rdbtest::ok(rdb::storage::create("source", "unused", root.string(), "TEXTSOURCE", true));
    ASSERT_RDB_OK(storage->attachDescriptor(&descriptor));
    storage->setCapacity(2);
    EXPECT_EQ(storage->historyCapacity(), 2U);
    for (int slot = 0; slot < 3; ++slot) {
      storage->bufferState = rdb::sourceState::flux;
      EXPECT_EQ(rdbtest::ok(storage->revRead(0)), rdb::ReadStatus::Ok);
      storage->fire();
      for (int repeat = 0; repeat < 2; ++repeat) {
        EXPECT_EQ(rdbtest::ok(storage->revRead(0)), rdb::ReadStatus::Ok);
        const auto value = storage->getPayload()->getItem(0);
        EXPECT_EQ(value.has_value(), slot != 1);
        if (value) EXPECT_EQ(std::any_cast<int>(*value), slot == 0 ? 1 : 3);
      }
    }
    EXPECT_EQ(rdbtest::ok(storage->revRead(1)), rdb::ReadStatus::Ok);
    EXPECT_FALSE(storage->getPayload()->getItem(0));
    EXPECT_EQ(storage->getRecordsCount(), 3U);
    EXPECT_FALSE(std::filesystem::exists(root / "input.txt.meta"));
  }
  std::filesystem::remove_all(root);
}

// REF z wczytanego `.desc` a uprawnienia magazynu (#278). REF moze prowadzic poza katalog magazynu
// - tak opisuje sie zewnetrzne zrodla DECLARE - ale wziety wylacznie z pliku nie kieruje zapisu
// poza katalog magazynu i `storage.ref_dirs`, a porzadkowanie magazynu nie usuwa pliku spoza nich.
// REF podany przez wolajacego (plan) jest decyzja operatora i musi zgadzac sie z zachowanym `.desc`.
namespace {
struct RefScene {
  std::string store   = "ut-ref-store";
  std::string outside = "ut-ref-outside";
  std::string stream  = "ut-ref";
  std::string desc    = "ut-ref-store/ut-ref.desc";

  RefScene() {
    std::filesystem::remove_all(store);
    std::filesystem::remove_all(outside);
    std::filesystem::create_directory(store);
    std::filesystem::create_directory(outside);
  }
  ~RefScene() {
    std::filesystem::remove_all(store);
    std::filesystem::remove_all(outside);
  }
  RefScene(const RefScene &)            = delete;
  RefScene &operator=(const RefScene &) = delete;

  void keep(const std::string &ref, const std::string &type) const {
    std::ofstream(desc) << "{ INTEGER a REF \"" << ref << "\" TYPE " << type << " }\n";
  }
};
}  // namespace

// Odczyt zewnetrznego zrodla dziala jak dotad, ale `rox` nie usuwa pliku, ktorego instancja nie posiada.
TEST(xrdb, storage_ref_outside_store_reads_but_is_not_removed) {
  // covers: storage.storage.2~2
  RefScene scene;
  const std::string source = scene.outside + "/source.txt";
  std::ofstream(source) << "1\n2\n";
  scene.keep(source, "TEXTSOURCE");

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store));
    rdb::storage &s = *sOwner;
    ASSERT_RDB_OK(s.attachDescriptor());
    EXPECT_TRUE(s.isDeclared());
    s.setDisposable(true);
  }

  EXPECT_TRUE(std::filesystem::exists(source));
  EXPECT_FALSE(std::filesystem::exists(scene.desc));
}

// Zapisywalny magazyn przeniesiony przez REF poza katalog magazynu: odmowa przed pierwszym
// dotknieciem sciezki - plik nie powstaje, a `.desc` zostaje do wgladu operatora.
TEST(xrdb, storage_writable_ref_outside_store_is_refused) {
  RefScene scene;
  const std::string target = scene.outside + "/target.bin";
  scene.keep(target, "POSIX");

  {
    auto sOwner         = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store));
    rdb::storage &s     = *sOwner;
    const auto attached = s.attachDescriptor();
    ASSERT_RDB_ERROR(attached, rdb::Errc::Compile);
    const std::string &error = attached.error().message();
    EXPECT_EQ(error, "storage: " + scene.desc + " moves the POSIX data file to '" + target +
                         "', outside the storage directory; add its directory to storage.ref_dirs in retractor.toml to "
                         "allow it");
  }

  EXPECT_FALSE(std::filesystem::exists(target));
  EXPECT_FALSE(std::filesystem::exists(target + ".meta"));
  EXPECT_TRUE(std::filesystem::exists(scene.desc));
}

// Katalog z `storage.ref_dirs` to jawnie dozwolona relokacja: zapis tam trafia, a porzadkowanie
// magazynu usuwa plik jak kazdy inny plik instancji.
TEST(xrdb, storage_writable_ref_into_allowed_dir_works) {
  RefScene scene;
  const std::string target = scene.outside + "/target.bin";
  scene.keep(target, "POSIX");

  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store));
    rdb::storage &s = *sOwner;
    s.allowRefDirs({std::filesystem::absolute(scene.outside).string()});
    ASSERT_RDB_OK(s.attachDescriptor());
    *reinterpret_cast<int *>(s.getPayload()->span().data()) = 7;
    ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
    EXPECT_EQ(std::filesystem::file_size(target), sizeof(int));
    s.setDisposable(true);
  }

  EXPECT_FALSE(std::filesystem::exists(target));
  EXPECT_FALSE(std::filesystem::exists(scene.desc));
}

// REF z planu wygrywa: zachowany `.desc` o innym REF - albo z REF, ktorego plan nie daje (SELECT) -
// jest odmowa, zanim cokolwiek zostanie otwarte. Ten sam REF przechodzi.
TEST(xrdb, storage_kept_ref_must_match_the_plan) {
  RefScene scene;
  const std::string planned = scene.outside + "/planned.txt";
  const std::string foreign = scene.outside + "/foreign.txt";
  std::ofstream(planned) << "1\n";
  std::ofstream(foreign) << "1\n";

  const auto attach = [&](const rdb::Descriptor &plan) {
    auto sOwner     = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store));
    rdb::storage &s = *sOwner;
    auto result     = s.attachDescriptor(&plan);
    if (result) s.setDisposable(true);  // jak dataModel: DISPOSABLE dopiero po udanym otwarciu
    return result;
  };
  const rdb::Descriptor field("a", sizeof(int), 1, rdb::INTEGER);

  scene.keep(foreign, "TEXTSOURCE");
  const auto attached0 =
      attach(field + rdb::Descriptor(planned, 0, 0, rdb::REF) + rdb::Descriptor("TEXTSOURCE", 0, 0, rdb::TYPE));
  ASSERT_RDB_ERROR(attached0, rdb::Errc::Compile);
  EXPECT_EQ(attached0.error().message(), "storage: " + scene.desc + " names data file '" + foreign + "', but the plan gives '" +
                                             planned + "'; remove " + scene.desc + " to start the stream afresh");

  scene.keep(foreign, "POSIX");
  const auto attached1 = attach(field);
  ASSERT_RDB_ERROR(attached1, rdb::Errc::Compile);
  EXPECT_EQ(attached1.error().message(), "storage: " + scene.desc + " names data file '" + foreign +
                                             "', but the plan gives none; remove " + scene.desc + " to start the stream afresh");
  EXPECT_TRUE(std::filesystem::exists(foreign));
  EXPECT_TRUE(std::filesystem::exists(scene.desc)) << "odmowa nie usuwa zachowanego .desc";

  // REF planu zgodny z plikiem: odczyt dziala, a DISPOSABLE z planu usuwa zrodlo jak dotad.
  scene.keep(planned, "TEXTSOURCE");
  EXPECT_RDB_OK(attach(field + rdb::Descriptor(planned, 0, 0, rdb::REF) + rdb::Descriptor("TEXTSOURCE", 0, 0, rdb::TYPE)));
  EXPECT_FALSE(std::filesystem::exists(planned));
  EXPECT_TRUE(std::filesystem::exists(foreign));
}

// Dowiazanie pod nazwa pliku magazynu (#374). Kto ma prawo zapisu do katalogu magazynu, kladzie
// tam dowiazanie do pliku dostepnego dla konta uslugi; pliki magazynu otwierane z O_NOFOLLOW nie
// zapisuja ani nie obcinaja jego celu. Katalog magazynu bedacy dowiazaniem i REF podany przez
// wolajacego (#278) dzialaja jak dotad.
namespace {
struct LinkScene : RefScene {
  std::string sentinel           = outside + "/sentinel";
  const std::string sentinelText = "wartownik\n";
  const rdb::Descriptor plan     = rdb::Descriptor("a", sizeof(int), 1, rdb::INTEGER);
  const std::string eloopMessage = std::strerror(ELOOP);

  LinkScene() { std::ofstream(sentinel) << sentinelText; }

  // Dowiazanie wzgledne, jakie zalozylby ktos z prawem zapisu do katalogu magazynu.
  void link(const std::string &name, const std::string &target = "sentinel") const {
    std::filesystem::create_symlink("../" + outside + "/" + target, store + "/" + name);
  }
  [[nodiscard]] bool sentinelIntact() const {
    std::ifstream in(sentinel);
    std::stringstream content;
    content << in.rdbuf();
    return content.str() == sentinelText;
  }
};

void writeValue(rdb::storage &s, const int value, const size_t position = std::numeric_limits<size_t>::max()) {
  *reinterpret_cast<int *>(s.getPayload()->span().data()) = value;
  ASSERT_EQ(rdbtest::ok(s.write(position)), rdb::WriteStatus::Ok);
}
}  // namespace

// Plik danych i cien danych: otwarcie konczy sie odmowa z ELOOP, a nie zapisem do celu.
TEST(xrdb, storage_data_file_symlink_is_refused) {
  for (const std::string type : {"POSIX", "POSIXSHD", "DEFAULT", "DIRECT"}) {
    LinkScene scene;
    scene.link(scene.stream);
    {
      auto sOwner         = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store, type, false, false, -1));
      rdb::storage &s     = *sOwner;
      const auto attached = s.attachDescriptor(&scene.plan);
      ASSERT_RDB_ERROR(attached, rdb::Errc::IO);
      const std::string &error = attached.error().message();
      EXPECT_NE(error.find(scene.eloopMessage), std::string::npos) << type << ": " << error;
    }
    EXPECT_TRUE(scene.sentinelIntact()) << type;
  }
  for (const std::string type : {"POSIXSHD", "DEFAULT"}) {
    LinkScene scene;
    scene.link(scene.stream + ".shadow");
    {
      auto sOwner         = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store, type, false, false, -1));
      rdb::storage &s     = *sOwner;
      const auto attached = s.attachDescriptor(&scene.plan);
      ASSERT_RDB_ERROR(attached, rdb::Errc::IO);
      const std::string &error = attached.error().message();
      EXPECT_NE(error.find(scene.eloopMessage), std::string::npos) << type << ": " << error;
    }
    EXPECT_TRUE(scene.sentinelIntact()) << type;
  }
}

// GENERIC otwiera plik przy kazdej operacji: odmowa przychodzi z pierwszym zapisem.
TEST(xrdb, storage_generic_symlink_is_not_written) {
  LinkScene scene;
  scene.link(scene.stream);
  {
    // Indeks zgodny z dwoma rekordami celu dowiazania: inaczej zapis zatrzymalaby juz blokada niezgodnego indeksu (#707).
    rdb::metaData index(scene.plan, (std::filesystem::path(scene.store) / (scene.stream + ".meta")).string());
    index.onRecordAppended(std::vector<bool>(scene.plan.size(), false));
    index.onRecordAppended(std::vector<bool>(scene.plan.size(), false));
  }
  auto sOwner     = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store, "GENERIC", false, false, -1));
  rdb::storage &s = *sOwner;
  ASSERT_RDB_OK(s.attachDescriptor(&scene.plan));
  s.getPayload()->setItem(0, 7);
  EXPECT_RDB_ERROR(s.write(), rdb::Errc::IO, "failed");
  EXPECT_TRUE(scene.sentinelIntact());
}

// Indeks `.meta` i jego cien: magazyn pracuje dalej (indeks jest wtorny), ale cel dowiazania
// nie zostaje obciety ani dopisany. DISPOSABLE usuwa samo dowiazanie, cel zostaje.
TEST(xrdb, storage_meta_symlink_is_not_written) {
  for (const std::string suffix : {".meta", ".meta.shadow"}) {
    LinkScene scene;
    scene.link(scene.stream + suffix);
    {
      auto sOwner     = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store, "POSIXSHD", false, false, -1));
      rdb::storage &s = *sOwner;
      ASSERT_RDB_OK(s.attachDescriptor(&scene.plan)) << suffix;
      writeValue(s, 7);
      writeValue(s, 8, 0);  // aktualizacja rekordu dopisuje wpis do `.meta.shadow`
      s.setDisposable(true);
    }
    EXPECT_TRUE(scene.sentinelIntact()) << suffix;
    EXPECT_FALSE(std::filesystem::is_symlink(scene.store + "/" + scene.stream + suffix)) << suffix;
  }
}

// `.desc` bedacy dowiazaniem: istniejacy cel nie jest czytany jako deskryptor, a nieistniejacy
// nie powstaje przez dowiazanie.
TEST(xrdb, storage_descriptor_symlink_is_refused) {
  LinkScene scene;
  scene.link(scene.stream + ".desc");
  {
    auto sOwner         = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store, "POSIX", false, false, -1));
    rdb::storage &s     = *sOwner;
    const auto attached = s.attachDescriptor(&scene.plan);
    ASSERT_RDB_ERROR(attached, rdb::Errc::IO);
    const std::string &error = attached.error().message();
    EXPECT_NE(error.find(scene.eloopMessage), std::string::npos) << error;
  }
  EXPECT_TRUE(scene.sentinelIntact());

  std::filesystem::remove(scene.desc);
  scene.link(scene.stream + ".desc", "created");
  {
    auto sOwner         = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store, "POSIX", false, false, -1));
    rdb::storage &s     = *sOwner;
    const auto attached = s.attachDescriptor(&scene.plan);
    ASSERT_RDB_ERROR(attached, rdb::Errc::IO, "failed to open descriptor file for writing");
    EXPECT_EQ(attached.error().err(), ELOOP);
  }
  EXPECT_FALSE(std::filesystem::exists(scene.outside + "/created"));
}

// Katalog magazynu wskazany dowiazaniem dziala jak dotad - O_NOFOLLOW dotyczy ostatniego komponentu.
TEST(xrdb, storage_directory_symlink_works) {
  LinkScene scene;
  const std::string storeLink = scene.store + "-link";
  std::filesystem::remove(storeLink);
  std::filesystem::create_directory_symlink(scene.store, storeLink);
  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, storeLink, "POSIX", false, false, -1));
    rdb::storage &s = *sOwner;
    ASSERT_RDB_OK(s.attachDescriptor(&scene.plan));
    writeValue(s, 7);
  }
  EXPECT_EQ(std::filesystem::file_size(scene.store + "/" + scene.stream), sizeof(int));
  std::filesystem::remove(storeLink);
}

// REF podany przez wolajacego jest decyzja operatora (#278): dowiazanie pod nim prowadzi zapis do celu.
TEST(xrdb, storage_caller_ref_symlink_works) {
  // covers: accessorfactory.make-accessor.3~1
  LinkScene scene;
  const std::string link   = scene.outside + "/link";
  const std::string target = scene.outside + "/target.bin";
  std::filesystem::create_symlink("target.bin", link);
  const rdb::Descriptor plan = scene.plan + rdb::Descriptor(link, 0, 0, rdb::REF) + rdb::Descriptor("POSIX", 0, 0, rdb::TYPE);
  {
    auto sOwner     = rdbtest::ok(rdb::storage::create(scene.stream, scene.stream, scene.store));
    rdb::storage &s = *sOwner;
    ASSERT_RDB_OK(s.attachDescriptor(&plan));
    writeValue(s, 7);
  }
  EXPECT_TRUE(std::filesystem::is_symlink(link));
  EXPECT_EQ(std::filesystem::file_size(target), sizeof(int));
}

// Status akcesora nie moze zamienic nieudanego otwarcia w pusty strumien (#488).
TEST(xrdb, declared_source_open_failure_is_io_with_the_original_errno) {
  const std::filesystem::path root = "ut-missing-source";
  std::filesystem::remove_all(root);
  std::filesystem::create_directory(root);
  std::ofstream(root / "file") << "1\n";
  for (const std::string type : {"TEXTSOURCE", "BINFILE", "DEVICE"}) {
    for (const auto &[path, expected] : std::vector<std::pair<std::string, int>>{{(root / "absent").string(), ENOENT},
                                                                                 {(root / "file/input").string(), ENOTDIR}}) {
      auto storage          = rdbtest::ok(rdb::storage::create("src", "unused", root.string(), type));
      const auto descriptor = rdb::Descriptor("a", 4, 1, rdb::INTEGER) + rdb::Descriptor(path, 0, 0, rdb::REF);
      const auto result     = storage->attachDescriptor(&descriptor);
      ASSERT_RDB_ERROR(result, rdb::Errc::IO, path);
      EXPECT_EQ(result.error().err(), expected);
      // Kolejna odmowa ma znowu czytac sciezke z planu, a nie zachowany .desc.
      std::filesystem::remove(root / "src.desc");
    }
  }
  std::filesystem::remove_all(root);
}

// Indeks i dane rozeszly sie poza silnikiem (#707). Magazyn otwiera sie do odczytu i podaje obie liczby, a zapis czeka na
// purge: dopisany rekord dostalby wzorzec NULL innego rekordu.
TEST(xrdb, index_that_disagrees_with_the_data_blocks_writes_until_purge) {
  // covers: storage.storage.14~1
  const std::filesystem::path root = "ut-index-mismatch";
  const rdb::Descriptor descriptor("v", 4, 1, rdb::INTEGER);
  const auto meta = root / "result.meta";
  const auto data = root / "result";

  struct Case {
    std::string name;
    std::function<void()> damage;
    size_t records;
    size_t described;
  };
  // Trzy rekordy: 0, NULL, 2 - trzy wpisy indeksu.
  constexpr uintmax_t entryBytes = sizeof(uint8_t) + (2 * sizeof(size_t)) + 1;
  const std::vector<Case> cases{
      {"no index", [&] { std::filesystem::remove(meta); }, 3, 0},
      {"empty index", [&] { std::filesystem::resize_file(meta, 0); }, 3, 0},
      {"index cut by one entry", [&] { std::filesystem::resize_file(meta, std::filesystem::file_size(meta) - entryBytes); }, 3,
       2},
      {"data cut by one record", [&] { std::filesystem::resize_file(data, 8); }, 2, 3},
      {"data emptied", [&] { std::filesystem::resize_file(data, 0); }, 0, 3},
  };
  for (const std::string type : {"DEFAULT", "DIRECT", "POSIX", "POSIXSHD", "GENERIC"})
    for (const auto &broken : cases) {
      SCOPED_TRACE(type + ": " + broken.name);
      std::filesystem::remove_all(root);
      std::filesystem::create_directory(root);
      const auto open = [&] { return rdbtest::ok(rdb::storage::create("result", "result", root.string(), type)); };
      {
        auto stream = open();
        ASSERT_RDB_OK(stream->attachDescriptor(&descriptor));
        for (int record = 0; record < 3; ++record) {
          stream->getPayload()->setItem(0,
                                        record == 1 ? std::optional<std::any>{std::nullopt} : std::optional<std::any>{record});
          ASSERT_EQ(rdbtest::ok(stream->write()), rdb::WriteStatus::Ok);
        }
        EXPECT_EQ(stream->indexWarning(), "");
      }
      {
        auto intact = open();
        ASSERT_RDB_OK(intact->attachDescriptor());
        EXPECT_EQ(intact->indexWarning(), "");
      }
      broken.damage();
      {
        auto stream = open();
        ASSERT_RDB_OK(stream->attachDescriptor());
        EXPECT_EQ(stream->getRecordsCount(), broken.records);
        const std::string warning = stream->indexWarning();
        EXPECT_NE(warning.find(std::to_string(broken.records) + " record(s)"), std::string::npos) << warning;
        EXPECT_NE(warning.find("describes " + std::to_string(broken.described)), std::string::npos) << warning;
        if (broken.records > 0) EXPECT_EQ(rdbtest::ok(stream->read(0)), rdb::ReadStatus::Ok);
        EXPECT_RDB_ERROR(stream->write(), rdb::Errc::Config);
        EXPECT_RDB_ERROR(stream->write(0), rdb::Errc::Config);
        EXPECT_EQ(std::filesystem::file_size(data), broken.records * 4);

        ASSERT_RDB_OK(stream->purge());
        EXPECT_EQ(stream->indexWarning(), "");
        stream->getPayload()->setItem(0, 7);
        EXPECT_EQ(rdbtest::ok(stream->write()), rdb::WriteStatus::Ok);
      }
      auto reopened = open();
      ASSERT_RDB_OK(reopened->attachDescriptor());
      EXPECT_EQ(reopened->getRecordsCount(), 1U);
      EXPECT_EQ(reopened->indexWarning(), "");
    }
  std::filesystem::remove_all(root);
}

// Strumien MEMORY nie zostawia na dysku indeksu, a plik po wczesniejszym wydaniu nie wplywa na magazyn (#711).
TEST(xrdb, memory_stream_ignores_a_leftover_index_file) {
  // covers: accessorfactory.make-meta-index.4~2, storage.storage.12~2
  const std::filesystem::path root = "ut-memory-index";
  std::filesystem::remove_all(root);
  std::filesystem::create_directory(root);
  const auto descriptor = rdb::Descriptor("v", 4, 1, rdb::INTEGER) + rdb::Descriptor("MEMORY", 0, 0, rdb::TYPE);
  const auto meta       = root / "ring.meta";
  for (const bool leftover : {false, true}) {
    SCOPED_TRACE(leftover);
    if (leftover) {
      rdb::metaData old(descriptor, meta.string());
      old.onRecordAppended(std::vector<bool>(descriptor.size(), true));
    }
    const auto bytes = leftover ? std::filesystem::file_size(meta) : 0;
    rdb::MemoryStore memory;
    auto stream = rdbtest::ok(rdb::storage::create("ring", "ring", root.string(), "MEMORY", false, false, -1, &memory));
    ASSERT_RDB_OK(leftover ? stream->attachDescriptor() : stream->attachDescriptor(&descriptor));
    EXPECT_TRUE(stream->isMetaIndexEmpty());
    EXPECT_EQ(stream->indexWarning(), "");
    for (const bool isNull : {false, true}) {
      stream->getPayload()->setItem(0, isNull ? std::optional<std::any>{std::nullopt} : std::optional<std::any>{5});
      ASSERT_EQ(rdbtest::ok(stream->write()), rdb::WriteStatus::Ok);
    }
    for (const bool isNull : {false, true}) {
      ASSERT_EQ(rdbtest::ok(stream->revRead(isNull ? 0 : 1)), rdb::ReadStatus::Ok);
      EXPECT_EQ(stream->getPayload()->getNullBitset().front(), isNull);
    }
    stream.reset();
    ASSERT_EQ(std::filesystem::exists(meta), leftover);
    if (leftover) EXPECT_EQ(std::filesystem::file_size(meta), bytes);
  }
  std::filesystem::remove_all(root);
}

// Archiwum czyta sie na miejscu, z NULL-ami i nadpisaniami swojej sesji, i nie zmienia zadnego pliku (#707).
TEST(xrdb, rotation_archive_opens_read_only_in_place) {
  // covers: storage.storage.15~1
  const rdb::Descriptor plain("v", 4, 1, rdb::INTEGER);
  const auto retained = plain + rdb::Descriptor("retention", 2, 2, rdb::RETENTION);
  for (const auto &[type, descriptor] : std::vector<std::pair<std::string, rdb::Descriptor>>{{"DEFAULT", plain},
                                                                                             {"DIRECT", plain},
                                                                                             {"POSIX", plain},
                                                                                             {"POSIXSHD", plain},
                                                                                             {"GENERIC", plain},
                                                                                             {"DEFAULT", retained},
                                                                                             {"DIRECT", retained}}) {
    SCOPED_TRACE(type + (descriptor == plain ? "" : " RETENTION"));
    const std::filesystem::path root = "ut-archive";
    std::filesystem::remove_all(root);
    std::filesystem::create_directory(root);
    for (int session = 0; session < 2; ++session) {
      auto stream = rdbtest::ok(rdb::storage::create("result", "result", root.string(), type, false, false, session));
      ASSERT_RDB_OK(stream->attachDescriptor(&descriptor));
      for (int record = 0; record < 6; ++record) {
        stream->getPayload()->setItem(0, record == 4 ? std::optional<std::any>{std::nullopt} : std::optional<std::any>{record});
        ASSERT_EQ(rdbtest::ok(stream->write()), rdb::WriteStatus::Ok);
      }
      stream->getPayload()->setItem(0, 100 + session);
      ASSERT_EQ(rdbtest::ok(stream->write(5)), rdb::WriteStatus::Ok);
    }
    const auto snapshot = [&] {
      std::map<std::string, std::string> files;
      for (const auto &entry : std::filesystem::directory_iterator(root)) {
        std::ifstream input(entry.path(), std::ios::binary);
        files[entry.path().filename().string()] = std::string(std::istreambuf_iterator<char>(input), {});
      }
      return files;
    };
    const auto before = snapshot();
    const auto open   = [&](const std::string &name, const int number) {
      return rdbtest::ok(rdb::storage::openArchive(name, name, number, root.string(), type));
    };
    for (int session = 0; session < 2; ++session) {
      auto archive = open("result", session);
      ASSERT_RDB_OK(archive->attachDescriptor());
      EXPECT_TRUE(archive->isArchive());
      EXPECT_EQ(archive->indexWarning(), "");
      EXPECT_EQ(archive->metaIndexFile(), (root / "result.meta.old").string() + std::to_string(session));
      ASSERT_EQ(archive->getRecordsCount(), 6U);
      ASSERT_EQ(rdbtest::ok(archive->read(4)), rdb::ReadStatus::Ok);
      EXPECT_TRUE(archive->getPayload()->getNullBitset().front());
      ASSERT_EQ(rdbtest::ok(archive->read(5)), rdb::ReadStatus::Ok);
      EXPECT_FALSE(archive->getPayload()->getNullBitset().front());
      EXPECT_EQ(std::any_cast<int>(archive->getPayload()->getItem(0).value()), 100 + session);
      EXPECT_RDB_ERROR(archive->write(), rdb::Errc::Config);
      EXPECT_RDB_ERROR(archive->write(5), rdb::Errc::Config);
      EXPECT_RDB_ERROR(archive->purge(), rdb::Errc::Config);
      archive->setDisposable(true);
    }
    EXPECT_FALSE(open("result", 2)->attachDescriptor().has_value());
    EXPECT_FALSE(open("other", 0)->attachDescriptor(&descriptor).has_value());  // bez .desc, wiec bez zapisu nowego
    EXPECT_EQ(snapshot(), before);
    std::filesystem::remove_all(root);
  }
}

// NOLINTEND(modernize-avoid-c-arrays,bugprone-unchecked-optional-access)
