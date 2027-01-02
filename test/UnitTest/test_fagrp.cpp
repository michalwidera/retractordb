#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "logCapture.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/fagrp.hpp"
#include "rdbResult.hpp"
#include "syscallWrap.hpp"

static rdb::Descriptor makeDesc(size_t size) { return {"f", static_cast<int>(size), 1, rdb::BYTE}; }

using BYTE = unsigned char;

// ctest -R '^ut-test_fagrp' -V

// Source under test:
// src/rdb/lib/fagrp.cc

// Licznik fsync(): jedno wywolanie to 4-5 ms w watku liczacym slot (#707).
static thread_local int g_fsync_calls = 0;

extern "C" {
int __real_fsync(int fd);

int __wrap_fsync(int fd) {
  ++g_fsync_calls;
  return __real_fsync(fd);
}
}

RDB_WRAP_SYSCALL(int, fsync, (int fd), (fd));

// --- Helpers ---

std::ifstream::pos_type filesize(const std::string &filename) {
  std::ifstream in(filename, std::ifstream::ate | std::ifstream::binary);
  return in.tellg();
}

std::vector<BYTE> readFile(const std::string &filename) {
  std::ifstream file(filename, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

struct fileInfo {
  int sizeFromSystem;
  std::vector<BYTE> fileContents;
};

// --- Test fixture ---
// Creates a clean sandbox directory before each test and removes it after

class GroupFileTest : public ::testing::Test {
 protected:
  const std::filesystem::path sandBoxFolder = std::filesystem::temp_directory_path() / "test_fagrp";
  const std::string filename                = "test_file";
  const size_t recsize                      = sizeof(BYTE);

  void SetUp() override {
    if (std::filesystem::is_directory(sandBoxFolder)) {
      std::filesystem::remove_all(sandBoxFolder);
    }
    std::filesystem::create_directories(sandBoxFolder);
    std::filesystem::permissions(              //
        sandBoxFolder,                         //
        std::filesystem::perms::others_all,    //
        std::filesystem::perm_options::remove  //
    );
    std::filesystem::current_path(sandBoxFolder);
  }

  void TearDown() override {
    if (std::filesystem::is_directory(sandBoxFolder)) {
      std::filesystem::remove_all(sandBoxFolder);
    }
  }

  // Collect all files in sandbox with their sizes and contents
  std::map<std::string, fileInfo> collectFiles() {
    std::map<std::string, fileInfo> mapOfFiles;
    for (const auto &entry : std::filesystem::directory_iterator(sandBoxFolder)) {
      const auto name = entry.path().filename().string();
      if (name.ends_with(".shadow") || name.ends_with(".meta")) {
        continue;
      }
      mapOfFiles[entry.path().string()] = fileInfo(static_cast<int>(filesize(entry.path().string())),
                                                   readFile(entry.path().string()));  // NOLINT(bugprone-narrowing-conversions)
    }
    return mapOfFiles;
  }

  std::string sandboxPath(const std::string &name) { return (sandBoxFolder / name).string(); }
};

// ============================================================
// groupFile tests
// ============================================================

TEST_F(GroupFileTest, failed_later_segment_keeps_earlier_segment_without_rotation) {
  std::ofstream(filename + "_segment_0", std::ios::binary).put(static_cast<char>(42));
  std::filesystem::create_directory(filename + "_segment_1");
  {
    rdb::groupFile<> file(filename, makeDesc(recsize), rdb::retention_t{2, 1}, 7);
    EXPECT_FALSE(file.initializationError().empty());
  }
  EXPECT_EQ(readFile(filename + "_segment_0"), std::vector<BYTE>({42}));
  EXPECT_FALSE(std::filesystem::exists(filename + "_segment_0.old7"));
}

// Status z konstruktora segmentu obsluguje tylko import planu. Nowy segment przy rotacji w pracy
// ciaglej, ktorego nie da sie otworzyc, konczy write() statusem EIO i wpisem w logu z nazwa
// pliku (storage zamienia EIO na blad Errc::IO) - bez tego segment z fd=-1 oddawalby z write()
// samo errno, a przy errno==0 cichy sukces bez zapisu. Do 2026-10 byl to rzut IOError.
TEST_F(GroupFileTest, failed_rotation_segment_is_fatal) {
  rdb::groupFile<> gfa(filename, makeDesc(recsize), rdb::retention_t{2, 1}, -1);
  BYTE record = 1;
  // Pierwszy zapis miesci sie w segmencie 0; dopiero drugi otwiera segment 1.
  ASSERT_EQ(gfa.write(&record), EXIT_SUCCESS);
  std::filesystem::create_directory(filename + "_segment_1");
  LogCapture log;
  EXPECT_EQ(gfa.write(&record), EIO);
  EXPECT_THAT(log.text(), ::testing::HasSubstr("groupFile::write: cannot open output file '" + filename + "_segment_1'"));
}

// Verify no-retention mode writes all records into a single file
TEST_F(GroupFileTest, test_fagrp_no_retention) {
  // covers: fagrp.group-file.3~1
  BYTE record;

  auto retention = rdb::retention_t{0, 0};
  auto gfa       = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  record = 11;
  gfa->write(&record);
  record = 12;
  gfa->write(&record);

  auto mapOfFiles = collectFiles();

  GTEST_ASSERT_EQ(mapOfFiles.size(), 1);
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file")].sizeFromSystem, 2);
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file")].fileContents, std::vector<BYTE>({11, 12}));
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 2);
}

// Verify retention mode splits records across segment files with correct contents
TEST_F(GroupFileTest, test_fagrp_segmented_write_and_read) {
  // covers: fagrp.group-file.1~1, fagrp.group-file.4~1
  BYTE record;

  rdb::segments_t silos_count = 2;
  rdb::capacity_t silos_size  = 3;
  auto retention              = rdb::retention_t{silos_count, silos_size};
  auto gfa                    = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  // Write 6 records across 2 segments of capacity 3
  for (BYTE i = 1; i <= 6; i++) {
    record = i;
    gfa->write(&record);
  }

  auto mapOfFiles = collectFiles();

  // Verify segment file structure
  GTEST_ASSERT_EQ(mapOfFiles.size(), 2);
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_0")].sizeFromSystem, 3);
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_1")].sizeFromSystem, 3);
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_0")].fileContents, std::vector<BYTE>({1, 2, 3}));
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_1")].fileContents, std::vector<BYTE>({4, 5, 6}));
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 6);

  // Verify all records can be read back by global index
  for (BYTE i = 0; i < 6; i++) {
    gfa->read(&record, i);
    GTEST_ASSERT_EQ(record, i + 1);
  }
}

// Verify segment rotation evicts oldest segment when segment count exceeds limit.
// Rotation triggers when the current segment reaches capacity. The next record
// is written to the new segment.
TEST_F(GroupFileTest, test_fagrp_segment_rotation) {
  // covers: fagrp.group-file.2~1
  BYTE record;

  rdb::segments_t silos_count = 2;
  rdb::capacity_t silos_size  = 2;
  auto retention              = rdb::retention_t{silos_count, silos_size};
  auto gfa                    = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  // Write 6 records with capacity=2:
  // segment_0: [1,2]
  // segment_1: [3,4]
  // segment_2: [5,6] and segment_0 is evicted (silos_count=2)
  for (BYTE i = 1; i <= 6; i++) {
    record = i;
    gfa->write(&record);
  }

  auto mapOfFiles = collectFiles();

  // segment_0 should be evicted (vec_.size() exceeded silos_count)
  GTEST_ASSERT_EQ(mapOfFiles.count(sandboxPath("test_file_segment_0")), 0);

  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_1")].fileContents, std::vector<BYTE>({3, 4}));
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_2")].fileContents, std::vector<BYTE>({5, 6}));
}

TEST_F(GroupFileTest, first_retained_follows_the_oldest_segment) {
  // covers: fagrp.group-file.14~1
  const auto retention = rdb::retention_t{2, 3};
  {
    rdb::groupFile<rdb::posixBinaryFile> group(filename, makeDesc(recsize), retention, -1);
    for (size_t written = 0; written < 20; ++written) {
      const size_t oldest = group.firstRetained();
      EXPECT_EQ(oldest, written <= 6 ? 0 : (((written - 1) / 3) - 1) * 3) << written;
      BYTE record = 0;
      if (written > 0) {
        EXPECT_EQ(group.read(&record, oldest), EXIT_SUCCESS);
        EXPECT_EQ(record, oldest);
      }
      if (oldest > 0) {
        EXPECT_EQ(group.read(&record, oldest - 1), ERANGE);
      }
      record = static_cast<BYTE>(written);
      ASSERT_EQ(group.write(&record), EXIT_SUCCESS);
    }
  }
  EXPECT_EQ(rdb::groupFile<rdb::posixBinaryFile>(filename, makeDesc(recsize), retention, -1).firstRetained(), 15U);

  rdb::groupFile<rdb::posixBinaryFile> unlimited("no_retention", makeDesc(recsize), {}, -1);
  const BYTE record = 1;
  ASSERT_EQ(unlimited.write(&record), EXIT_SUCCESS);
  EXPECT_EQ(unlimited.firstRetained(), 0U);
}

// Verify rotation removes shadow file for evicted segment as well.
TEST_F(GroupFileTest, test_fagrp_segment_rotation_removes_shadow) {
  // covers: faccposixshd.posix-binary-file-with-shadow.11~2
  BYTE record;

  rdb::segments_t silos_count = 2;
  rdb::capacity_t silos_size  = 2;
  auto retention              = rdb::retention_t{silos_count, silos_size};
  auto gfa                    = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  // Keep writing so segment_0 gets evicted when segment_2 is created.
  for (BYTE i = 1; i <= 2; i++) {
    record = i;
    gfa->write(&record);
  }

  GTEST_ASSERT_TRUE(std::filesystem::exists(sandboxPath("test_file_segment_0.shadow")));

  for (BYTE i = 3; i <= 6; i++) {
    record = i;
    gfa->write(&record);
  }

  GTEST_ASSERT_FALSE(std::filesystem::exists(sandboxPath("test_file_segment_0")));
  GTEST_ASSERT_FALSE(std::filesystem::exists(sandboxPath("test_file_segment_0.shadow")));
}

// Verify purge clears all segments and resets state
TEST_F(GroupFileTest, test_fagrp_purge) {
  // covers: fagrp.group-file.11~1
  BYTE record;

  rdb::segments_t silos_count = 2;
  rdb::capacity_t silos_size  = 3;
  auto retention              = rdb::retention_t{silos_count, silos_size};
  auto gfa                    = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  for (BYTE i = 1; i <= 6; i++) {
    record = i;
    gfa->write(&record);
  }

  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 6);

  // Purge all segments using explicit API
  gfa->purge();
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 0);

  // Should be able to write new records after purge
  record = 42;
  gfa->write(&record);
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 1);

  gfa->read(&record, 0);
  GTEST_ASSERT_EQ(record, 42);
}

// Verify purge API works in no-retention mode as well.
TEST_F(GroupFileTest, test_fagrp_purge_no_retention) {
  // covers: fagrp.group-file.11~1
  BYTE record;

  auto retention = rdb::retention_t{0, 0};
  auto gfa       = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  record = 11;
  gfa->write(&record);
  record = 12;
  gfa->write(&record);
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 2);

  gfa->purge();
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 0);

  auto mapOfFiles = collectFiles();
  GTEST_ASSERT_EQ(mapOfFiles.size(), 1);
  GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file")].sizeFromSystem, 0);
}

// Segment usuniety przez retencje nie jest archiwum: jego akcesor nie moze przy zniszczeniu
// probowac rotacji skasowanego pliku (falszywy "Failed to rotate" w logu). Segmenty, ktore
// retencje przetrwaly, dostaja przy koncu sesji zwykla rotacje do .old<N>.
TEST_F(GroupFileTest, test_fagrp_retention_drop_is_not_a_rotation_failure) {
  // covers: faccposix.posix-binary-file.7~2
  LogCapture log;
  {
    auto gfa = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), rdb::retention_t{2, 2}, 3);
    for (BYTE record = 1; record <= 6; record++)
      gfa->write(&record);
  }
  EXPECT_EQ(log.text().find("Failed to rotate"), std::string::npos) << log.text();
  EXPECT_FALSE(std::filesystem::exists(sandboxPath("test_file_segment_0.old3")));
  EXPECT_EQ(readFile(sandboxPath("test_file_segment_1.old3")), std::vector<BYTE>({3, 4}));
  EXPECT_EQ(readFile(sandboxPath("test_file_segment_2.old3")), std::vector<BYTE>({5, 6}));
}

// To samo dla purge: pliki usuniete celowo nie sa archiwum. Tu segmenty typu posixBinaryFile
// (STORAGE DIRECT), a wyzej posixBinaryFileWithShadow - kazdy typ ma test tej sciezki. Plik
// zapisany PO purge jest zwyklym magazynem i przy koncu sesji trafia do .old<N>.
TEST_F(GroupFileTest, test_fagrp_purge_is_not_a_rotation_failure) {
  LogCapture log;
  {
    auto gfa    = std::make_unique<rdb::groupFile<rdb::posixBinaryFile>>(filename, makeDesc(recsize), rdb::retention_t{0, 0}, 3);
    BYTE record = 11;
    gfa->write(&record);
    gfa->purge();
    record = 42;
    gfa->write(&record);
  }
  EXPECT_EQ(log.text().find("Failed to rotate"), std::string::npos) << log.text();
  // Purge przez zapis zostawilby do rotacji pusty plik, ktory zajalby .old3 przed plikiem z {42}.
  EXPECT_EQ(readFile(sandboxPath("test_file.old3")), std::vector<BYTE>({42}));
}

// Awaria miedzy zalozeniem nowego segmentu a usunieciem najstarszego zostawia na dysku segment ponad limit. Grupa
// pomija go przy otwarciu, wiec purge i discard() go nie usuwaly: nowa grupa brala go za najnowszy, oddawala stare
// rekordy, a zapisanych po purge nie widziala wcale (#707).
template <typename Segment>
void expectSkippedSegmentsRemoved(const std::string &name, const std::vector<std::string> &suffixes) {
  const auto left = [] {
    std::set<std::string> names;
    for (const auto &entry : std::filesystem::directory_iterator("."))
      names.insert(entry.path().filename().string());
    return names;
  };
  const auto open = [&name](const int percounter) {
    return std::make_unique<rdb::groupFile<Segment>>(name, makeDesc(sizeof(BYTE)), rdb::retention_t{2, 2}, percounter);
  };
  std::set<std::string> crashed, purged;
  for (const auto &suffix : suffixes) {
    for (const int index : {1, 3, 4, 5})  // 1 stoi za luka, 3 jest ponad limitem
      crashed.insert(name + "_segment_" + std::to_string(index) + suffix);
    purged.insert(name + "_segment_0" + suffix);
  }

  for (const bool purge : {false, true}) {
    SCOPED_TRACE(purge ? "purge" : "discard");
    for (const auto &file : left())
      std::filesystem::remove(file);
    for (const auto &file : crashed)
      std::ofstream(file) << (file.ends_with(".shadow") ? "" : "ab");
    auto gfa = open(purge ? -1 : 3);
    EXPECT_EQ(rdbtest::ok(gfa->count()), 12);
    EXPECT_EQ(left(), crashed) << "samo otwarcie nie rusza pominietych segmentow";
    if (!purge) {
      gfa->discard();
      gfa.reset();
      EXPECT_EQ(left(), std::set<std::string>{});
      continue;
    }
    ASSERT_EQ(gfa->purge(), EXIT_SUCCESS);
    BYTE record = 42;
    ASSERT_EQ(gfa->write(&record), EXIT_SUCCESS);
    EXPECT_EQ(left(), purged);
    gfa.reset();
    gfa = open(-1);
    EXPECT_EQ(rdbtest::ok(gfa->count()), 1);
    record = 0;
    EXPECT_EQ(gfa->read(&record, 0), EXIT_SUCCESS);
    EXPECT_EQ(record, 42);
  }
}

TEST_F(GroupFileTest, discard_and_purge_remove_segments_skipped_at_restore) {
  // covers: fagrp.group-file.16~1, fagrp.group-file.13~1
  {
    SCOPED_TRACE("posixBinaryFile");
    expectSkippedSegmentsRemoved<rdb::posixBinaryFile>(filename, {""});
  }
  {
    SCOPED_TRACE("posixBinaryFileWithShadow");
    expectSkippedSegmentsRemoved<rdb::posixBinaryFileWithShadow>(filename, {"", ".shadow"});
  }
}

// Segment skasowany przez retencje albo purge nie jest utrwalany: jego danych nikt juz nie przeczyta.
// Segmenty, ktore zostaly, utrwala jak dotad zwykle zamkniecie - po jednym fsync() na plik.
template <typename Segment>
void expectNoFsyncForRemovedSegments(const std::string &name, const int filesPerSegment) {
  g_fsync_calls = 0;
  {
    rdb::groupFile<Segment> gfa(name, makeDesc(sizeof(BYTE)), rdb::retention_t{2, 2}, -1);
    for (BYTE record = 1; record <= 10; record++)
      ASSERT_EQ(gfa.write(&record), EXIT_SUCCESS);
    ASSERT_FALSE(std::filesystem::exists(name + "_segment_2"));
    ASSERT_TRUE(std::filesystem::exists(name + "_segment_3"));
    EXPECT_EQ(g_fsync_calls, 0) << "zmiana segmentu";

    ASSERT_EQ(gfa.purge(), EXIT_SUCCESS);
    EXPECT_EQ(g_fsync_calls, 0) << "purge";

    for (BYTE record = 1; record <= 4; record++)
      ASSERT_EQ(gfa.write(&record), EXIT_SUCCESS);
  }
  EXPECT_EQ(g_fsync_calls, 2 * filesPerSegment) << "zwykle zamkniecie dwoch segmentow";
}

TEST_F(GroupFileTest, removed_segments_are_not_synced) {
  // covers: faccposix.posix-binary-file.7~2, faccposixshd.posix-binary-file-with-shadow.11~2
  {
    SCOPED_TRACE("posixBinaryFile");
    expectNoFsyncForRemovedSegments<rdb::posixBinaryFile>(filename + "_direct", 1);
  }
  {
    SCOPED_TRACE("posixBinaryFileWithShadow");
    expectNoFsyncForRemovedSegments<rdb::posixBinaryFileWithShadow>(filename + "_default", 2);
  }
}

// Verify name() returns base filename in no-retention mode
TEST_F(GroupFileTest, test_fagrp_name_no_retention) {
  // covers: fagrp.group-file.9~1
  auto retention = rdb::retention_t{0, 0};
  auto gfa       = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  EXPECT_EQ(gfa->name(), "test_file");
}

// Verify name() returns segment filename in retention mode
TEST_F(GroupFileTest, test_fagrp_name_retention) {
  // covers: fagrp.group-file.9~1
  auto retention = rdb::retention_t{2, 3};
  auto gfa       = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  EXPECT_EQ(gfa->name(), "test_file_segment_0");
}

// Verify count is 0 for freshly created group accessor
TEST_F(GroupFileTest, test_fagrp_empty_count) {
  auto retention = rdb::retention_t{0, 0};
  auto gfa       = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 0);
}

// Verify update-in-place within a segment overwrites the correct record
TEST_F(GroupFileTest, test_fagrp_update_in_place) {
  // covers: fagrp.group-file.7~1
  BYTE record;

  auto retention = rdb::retention_t{0, 0};
  auto gfa       = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  record = 10;
  gfa->write(&record);
  record = 20;
  gfa->write(&record);
  record = 30;
  gfa->write(&record);

  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 3);

  // Update record 1 (position is a byte offset: index * recsize, here recsize = 1)
  record = 99;
  gfa->write(&record, 1);

  // Count should remain unchanged
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 3);

  // Verify updated record
  gfa->read(&record, 1);
  GTEST_ASSERT_EQ(record, 99);

  // Verify other records are untouched
  gfa->read(&record, 0);
  GTEST_ASSERT_EQ(record, 10);

  gfa->read(&record, 2);
  GTEST_ASSERT_EQ(record, 30);
}

// Verify count compensates for removed segments after rotation.
TEST_F(GroupFileTest, test_fagrp_count_after_rotation) {
  // covers: fagrp.group-file.8~1
  BYTE record;

  rdb::segments_t silos_count = 2;
  rdb::capacity_t silos_size  = 3;
  auto retention              = rdb::retention_t{silos_count, silos_size};
  auto gfa                    = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  // Write 8 records with capacity=3:
  // segment_0: [1,2,3]
  // segment_1: [4,5,6]
  // segment_2: [7,8] and segment_0 evicted (silos_count=2)
  for (BYTE i = 1; i <= 8; i++) {
    record = i;
    gfa->write(&record);
  }

  // count() = remaining segment counts + removedSegments * capacity
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 8);
}

// Verify reads and updates into already removed global positions fail safely with ERANGE:
// a record removed by retention is a record that is not there (contract at FileInterface::write).
TEST_F(GroupFileTest, test_fagrp_access_removed_segment_fails) {
  BYTE record;

  rdb::segments_t silos_count = 2;
  rdb::capacity_t silos_size  = 2;
  auto retention              = rdb::retention_t{silos_count, silos_size};
  auto gfa                    = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);

  for (BYTE i = 1; i <= 6; i++) {
    record = i;
    gfa->write(&record);
  }

  record = 99;
  GTEST_ASSERT_EQ(gfa->read(&record, 0), ERANGE);
  GTEST_ASSERT_EQ(gfa->write(&record, 0), ERANGE);
}

// Verify segment mapping for multi-byte records: position is a byte offset, capacity is in records.
TEST_F(GroupFileTest, test_fagrp_multibyte_record_segment_mapping) {
  // covers: fagrp.group-file.5~1, fainterface.file-interface.2~1, fainterface.file-interface.5~1
  const size_t size = sizeof(uint32_t);
  uint32_t record;

  auto retention = rdb::retention_t{3, 3};
  auto gfa       = std::make_unique<rdb::groupFile<>>(filename, makeDesc(size), retention, -1);

  // segment_0: [1,2,3], segment_1: [4,5]
  for (uint32_t i = 1; i <= 5; i++) {
    record = i;
    GTEST_ASSERT_EQ(gfa->write(reinterpret_cast<uint8_t *>(&record)), 0);
  }
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 5);

  for (uint32_t i = 0; i < 5; i++) {
    record = 0;
    GTEST_ASSERT_EQ(gfa->read(reinterpret_cast<uint8_t *>(&record), i * size), 0);
    GTEST_ASSERT_EQ(record, i + 1);
  }

  // Update record 4 (segment_1, second record)
  record = 99;
  GTEST_ASSERT_EQ(gfa->write(reinterpret_cast<uint8_t *>(&record), 4 * size), 0);
  GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 5);

  for (uint32_t i = 0; i < 5; i++) {
    record = 0;
    GTEST_ASSERT_EQ(gfa->read(reinterpret_cast<uint8_t *>(&record), i * size), 0);
    GTEST_ASSERT_EQ(record, i == 4 ? 99U : i + 1);
  }
}

// Verify object state is restored after restart and append continues from restored state.
TEST_F(GroupFileTest, test_fagrp_restore_state_after_restart) {
  // covers: fagrp.group-file.12~1, fagrp.group-file.13~1
  BYTE record;

  rdb::segments_t silos_count = 2;
  rdb::capacity_t silos_size  = 3;
  auto retention              = rdb::retention_t{silos_count, silos_size};

  {
    auto gfa = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);
    for (BYTE i = 1; i <= 5; i++) {
      record = i;
      GTEST_ASSERT_EQ(gfa->write(&record), 0);
    }
    GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 5);
  }

  {
    auto gfa = std::make_unique<rdb::groupFile<>>(filename, makeDesc(recsize), retention, -1);
    GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 5);

    // Verify data persisted and is readable by global position after restart.
    for (BYTE i = 0; i < 5; i++) {
      GTEST_ASSERT_EQ(gfa->read(&record, i), 0);
      GTEST_ASSERT_EQ(record, i + 1);
    }

    // Continue appending after restart and verify rotation is based on restored writeCount_.
    record = 6;
    GTEST_ASSERT_EQ(gfa->write(&record), 0);
    record = 7;
    GTEST_ASSERT_EQ(gfa->write(&record), 0);

    auto mapOfFiles = collectFiles();
    GTEST_ASSERT_EQ(mapOfFiles.count(sandboxPath("test_file_segment_0")), 0);
    GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_1")].fileContents, std::vector<BYTE>({4, 5, 6}));
    GTEST_ASSERT_EQ(mapOfFiles[sandboxPath("test_file_segment_2")].fileContents, std::vector<BYTE>({7}));
    GTEST_ASSERT_EQ(rdbtest::ok(gfa->count()), 7);
  }
}

// To samo, gdy plik grupy lezy w podkatalogu - tak jak pod :STORAGE ("temp/strumien"). Segmenty
// szukano dawniej w katalogu roboczym i porownywano z pelna sciezka, wiec po restarcie grupa
// zaczynala od pustego `_segment_0`, a pozniejsze segmenty zostawaly na dysku do nadpisania.
TEST_F(GroupFileTest, test_fagrp_restore_state_after_restart_in_subdirectory) {
  // covers: fagrp.group-file.12~1
  BYTE record;
  const std::string stored = "store/" + filename;
  std::filesystem::create_directory("store");
  const auto retention = rdb::retention_t{2, 3};

  {
    auto gfa = std::make_unique<rdb::groupFile<>>(stored, makeDesc(recsize), retention, -1);
    for (BYTE i = 1; i <= 5; i++) {
      record = i;
      GTEST_ASSERT_EQ(gfa->write(&record), 0);
    }
  }

  auto gfa = std::make_unique<rdb::groupFile<>>(stored, makeDesc(recsize), retention, -1);
  GTEST_ASSERT_EQ(gfa->count(), 5);
  for (BYTE i = 0; i < 5; i++) {
    GTEST_ASSERT_EQ(gfa->read(&record, i), 0);
    GTEST_ASSERT_EQ(record, i + 1);
  }

  record = 6;
  GTEST_ASSERT_EQ(gfa->write(&record), 0);
  record = 7;
  GTEST_ASSERT_EQ(gfa->write(&record), 0);
  EXPECT_FALSE(std::filesystem::exists(stored + "_segment_0"));
  EXPECT_EQ(readFile(stored + "_segment_1"), std::vector<BYTE>({4, 5, 6}));
  EXPECT_EQ(readFile(stored + "_segment_2"), std::vector<BYTE>({7}));
  GTEST_ASSERT_EQ(gfa->count(), 7);
}

// ============================================================
// retention_t tests
// ============================================================

// Verify retention_t::noRetention() returns true when both segments and capacity are 0
TEST(RetentionTest, test_no_retention) {
  rdb::retention_t ret{0, 0};
  EXPECT_TRUE(ret.noRetention());
}

// Verify retention_t::noRetention() returns false when segments or capacity are non-zero
TEST(RetentionTest, test_has_retention) {
  rdb::retention_t ret{2, 3};
  EXPECT_FALSE(ret.noRetention());
}

// Verify retention_t assignment from std::pair
TEST(RetentionTest, test_pair_assignment) {
  rdb::retention_t ret{0, 0};
  ret = std::pair<rdb::segments_t, rdb::capacity_t>(5, 10);
  EXPECT_EQ(ret.segments, 5);
  EXPECT_EQ(ret.capacity, 10);
  EXPECT_FALSE(ret.noRetention());
}

// Zmiana numeru archiwum obejmuje kazdy otwarty segment z cieniem i segmenty zalozone po niej; segmentu usunietego
// przez retencje nie ma na liscie (#740).
TEST_F(GroupFileTest, rotation_number_covers_open_and_later_segments) {
  // covers: fagrp.group-file.17~1, fainterface.file-interface.10~1
  const auto segment = [this](const int number) { return filename + "_segment_" + std::to_string(number); };
  {
    rdb::groupFile<> group(filename, makeDesc(recsize), rdb::retention_t{2, 2}, 3);
    for (BYTE record = 1; record <= 5; ++record)
      ASSERT_EQ(group.write(&record), EXIT_SUCCESS);
    EXPECT_EQ(group.rotatedFiles(),
              (std::vector<std::string>{segment(1), segment(1) + ".shadow", segment(2), segment(2) + ".shadow"}));
    group.setRotationNumber(9);
    for (BYTE record = 6; record <= 7; ++record)
      ASSERT_EQ(group.write(&record), EXIT_SUCCESS);
  }
  EXPECT_EQ(readFile(segment(2) + ".old9"), std::vector<BYTE>({5, 6}));
  EXPECT_EQ(readFile(segment(3) + ".old9"), std::vector<BYTE>({7}));
  EXPECT_TRUE(std::filesystem::exists(segment(3) + ".shadow.old9"));
  for (const auto &[name, info] : collectFiles())
    EXPECT_TRUE(name.ends_with(".old9")) << name;
}

// Archiwum strumienia z retencja to segmenty `<nazwa>_segment_<n>.old<N>`. Obok leza segmenty innej sesji i zywe; kazda
// grupa widzi tylko swoje (#707).
TEST_F(GroupFileTest, archived_segments_form_a_read_only_group) {
  // covers: fagrp.group-file.15~1
  const auto retention = rdb::retention_t{2, 3};
  const auto fill      = [&](const int percounter, const BYTE first, const BYTE count) {
    rdb::groupFile<> group(filename, makeDesc(recsize), retention, percounter);
    for (BYTE i = 0; i < count; ++i) {
      const BYTE value = first + i;
      ASSERT_EQ(group.write(&value), EXIT_SUCCESS);
    }
  };
  fill(4, 1, 8);     // segmenty 1 i 2; segment 0 usunela retencja
  fill(5, 101, 2);   // segment 0
  fill(-1, 201, 1);  // zywy segment 0
  const auto before = collectFiles();

  BYTE record = 0;
  {
    rdb::groupFile<> group(filename, makeDesc(recsize), retention, 9, false, 4);
    ASSERT_EQ(group.initializationError(), "");
    EXPECT_EQ(group.name(), filename + "_segment_2.old4");
    EXPECT_EQ(rdbtest::ok(group.count()), 8U);
    EXPECT_EQ(group.firstRetained(), 3U);
    EXPECT_EQ(group.read(&record, 2), ERANGE);
    for (BYTE i = 3; i < 8; ++i) {
      ASSERT_EQ(group.read(&record, i), EXIT_SUCCESS);
      EXPECT_EQ(record, i + 1);
    }
    EXPECT_EQ(group.write(&record), EROFS);
    EXPECT_EQ(group.write(&record, 3), EROFS);
    EXPECT_EQ(group.write(nullptr, 0), EROFS);
  }
  {
    rdb::groupFile<rdb::posixBinaryFile> group(filename, makeDesc(recsize), retention, -1, false, 5);
    EXPECT_EQ(rdbtest::ok(group.count()), 2U);
    ASSERT_EQ(group.read(&record, 1), EXIT_SUCCESS);
    EXPECT_EQ(record, 102);
  }
  const rdb::groupFile<> missing(filename, makeDesc(recsize), retention, -1, false, 6);
  EXPECT_EQ(missing.initializationErrno(), ENOENT);
  EXPECT_THAT(missing.initializationError(), testing::HasSubstr(filename + ".old6"));

  const auto after = collectFiles();
  ASSERT_EQ(after.size(), before.size());
  for (const auto &[name, info] : before) {
    ASSERT_TRUE(after.contains(name)) << name;
    EXPECT_EQ(after.at(name).fileContents, info.fileContents) << name;
  }
}
