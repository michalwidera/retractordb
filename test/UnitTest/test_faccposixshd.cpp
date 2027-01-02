#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <sys/stat.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <type_traits>
#include <vector>

#include "logCapture.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/faccposixshd.hpp"
#include "rdbResult.hpp"
#include "syscallWrap.hpp"

// Tests intentionally use raw byte arrays for low-level shared-file behavior checks.
// NOLINTBEGIN(modernize-avoid-c-arrays)

using BYTE = unsigned char;

// Akcesor trzyma dwa deskryptory, wiec nie wolno go ani kopiowac, ani przenosic - R-01, #274.
static_assert(!std::is_copy_constructible_v<rdb::posixBinaryFileWithShadow>);
static_assert(!std::is_copy_assignable_v<rdb::posixBinaryFileWithShadow>);
static_assert(!std::is_move_constructible_v<rdb::posixBinaryFileWithShadow>);
static_assert(!std::is_move_assignable_v<rdb::posixBinaryFileWithShadow>);

// Helper: create a single-field Descriptor of given byte size
static rdb::Descriptor makeDesc(size_t size) { return {"f", static_cast<int>(size), 1, rdb::BYTE}; }

static rdb::Descriptor makeDescInt(size_t size) { return {"f", static_cast<int>(size), 1, rdb::INTEGER}; }

// ctest -R '^ut-test_faccposixshd' -V

// Source under test:
// src/rdb/lib/faccposixshd.cc

// --- Linker-level interposition via --wrap ---
// g_pread_eintr_count / g_write_eintr_count control how many
// consecutive EINTR errors the wrapped syscall will produce
// before delegating to the real implementation.
// g_write_zero_on_call / g_write_error_on_call = N: N-te wywolanie write() od ustawienia
// zwraca 0 bajtow albo -1 z errno = g_write_error_errno; pozostale ida do jadra.
// g_write_short_on_call = N: N-te wywolanie write() zapisuje tylko g_write_short_bytes bajtow. Razem z
// g_write_error_on_call = N + 1 i ENOSPC daje dysk, ktory zapelnil sie w polowie rekordu (#707).

static thread_local int g_pread_eintr_count    = 0;
static thread_local int g_write_eintr_count    = 0;
static thread_local int g_write_error_on_call  = 0;
static thread_local int g_write_error_errno    = 0;
static thread_local int g_write_zero_on_call   = 0;
static thread_local int g_write_short_on_call  = 0;
static thread_local size_t g_write_short_bytes = 0;

extern "C" {
ssize_t __real_pread(int fd, void *buf, size_t count, off_t offset);
ssize_t __real_write(int fd, const void *buf, size_t count);

ssize_t __wrap_pread(int fd, void *buf, size_t count, off_t offset) {
  if (g_pread_eintr_count > 0) {
    --g_pread_eintr_count;
    errno = EINTR;
    return -1;
  }
  return __real_pread(fd, buf, count, offset);
}

ssize_t __wrap_write(int fd, const void *buf, size_t count) {
  if (g_write_zero_on_call > 0 && --g_write_zero_on_call == 0) return 0;
  if (g_write_error_on_call > 0 && --g_write_error_on_call == 0) {
    errno = g_write_error_errno;
    return -1;
  }
  if (g_write_short_on_call > 0 && --g_write_short_on_call == 0) return __real_write(fd, buf, g_write_short_bytes);
  if (g_write_eintr_count > 0) {
    --g_write_eintr_count;
    errno = EINTR;
    return -1;
  }
  return __real_write(fd, buf, count);
}
}

// Spiecie __wrap_/__real_ z prawdziwym wywolaniem systemowym. Na konsolidatorze
// z --wrap nie generuje niczego; bez niego dostarcza definicje __real_* i symbol
// o nazwie systemowej - patrz syscallWrap.hpp.
RDB_WRAP_SYSCALL(ssize_t, pread, (int fd, void *buf, size_t count, off_t offset), (fd, buf, count, offset));
RDB_WRAP_SYSCALL(ssize_t, write, (int fd, const void *buf, size_t count), (fd, buf, count));

// Wstrzykniecie awarii stat() - uzywane przez test kontraktu count(). Licznik jest
// jednorazowy i uzbrajany tuz przed badanym wywolaniem: --wrap dziala na CALY plik
// wykonywalny, wiec uzbrojony na dluzej przechwycilby takze cudze stat().

static thread_local int g_stat_fail_count = 0;
static thread_local int g_stat_fail_errno = 0;

extern "C" {
int __real_stat(const char *path, struct stat *buf);

int __wrap_stat(const char *path, struct stat *buf) {
  if (g_stat_fail_count > 0) {
    --g_stat_fail_count;
    errno = g_stat_fail_errno;
    return -1;
  }
  return __real_stat(path, buf);
}
}

RDB_WRAP_SYSCALL(int, stat, (const char *path, struct stat *buf), (path, buf));

// Skrocenie pliku i utrwalanie (#707): g_ftruncate_fail_count najblizszych ftruncate() zwraca EIO,
// a liczniki wywolan pokazuja, co robi udana sciezka zapisu i porzucenie pliku.

static thread_local int g_ftruncate_fail_count = 0;
static thread_local int g_ftruncate_calls      = 0;
static thread_local int g_fsync_calls          = 0;

extern "C" {
int __real_ftruncate(int fd, off_t length);
int __real_fsync(int fd);

int __wrap_ftruncate(int fd, off_t length) {
  ++g_ftruncate_calls;
  if (g_ftruncate_fail_count > 0) {
    --g_ftruncate_fail_count;
    errno = EIO;
    return -1;
  }
  return __real_ftruncate(fd, length);
}

int __wrap_fsync(int fd) {
  ++g_fsync_calls;
  return __real_fsync(fd);
}
}

RDB_WRAP_SYSCALL(int, ftruncate, (int fd, off_t length), (fd, length));
RDB_WRAP_SYSCALL(int, fsync, (int fd), (fd));

// Dysk zapelnia sie w polowie: N-te write() zapisuje `bytes` bajtow, nastepne zwraca ENOSPC.
static void tearWrite(int onCall, size_t bytes) {
  g_write_short_on_call = onCall;
  g_write_short_bytes   = bytes;
  g_write_error_on_call = onCall + 1;
  g_write_error_errno   = ENOSPC;
}

// --- Helpers ---

std::ifstream::pos_type filesize(const std::string &filename) {
  std::ifstream in(filename, std::ifstream::ate | std::ifstream::binary);
  return in.tellg();
}

std::vector<BYTE> readFile(const std::string &filename) {
  std::ifstream file(filename, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// --- Test fixture ---
// Creates a clean sandbox directory before each test and removes it after

class ShadowFileTest : public ::testing::Test {
 protected:
  const std::filesystem::path sandBoxFolder = std::filesystem::temp_directory_path() / "test_faccposixshd";
  const std::string filename                = "test_file";
  const size_t recsize                      = sizeof(BYTE);
  const rdb::Descriptor desc                = makeDesc(sizeof(BYTE));

  void SetUp() override {
    g_pread_eintr_count    = 0;
    g_write_eintr_count    = 0;
    g_write_error_on_call  = 0;
    g_write_error_errno    = 0;
    g_write_zero_on_call   = 0;
    g_stat_fail_count      = 0;
    g_stat_fail_errno      = 0;
    g_write_short_on_call  = 0;
    g_write_short_bytes    = 0;
    g_ftruncate_fail_count = 0;
    g_ftruncate_calls      = 0;
    g_fsync_calls          = 0;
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
    g_pread_eintr_count    = 0;
    g_write_eintr_count    = 0;
    g_write_error_on_call  = 0;
    g_write_error_errno    = 0;
    g_write_zero_on_call   = 0;
    g_stat_fail_count      = 0;
    g_stat_fail_errno      = 0;
    g_write_short_on_call  = 0;
    g_write_short_bytes    = 0;
    g_ftruncate_fail_count = 0;
    g_ftruncate_calls      = 0;
    g_fsync_calls          = 0;
    if (std::filesystem::is_directory(sandBoxFolder)) {
      std::filesystem::remove_all(sandBoxFolder);
    }
  }

  std::string sandboxPath(const std::string &name) { return (sandBoxFolder / name).string(); }
};

// ============================================================
// posixBinaryFileWithShadow tests
// ============================================================

TEST_F(ShadowFileTest, shadow_open_failure_returns_status_and_removes_new_main_file) {
  std::filesystem::create_directory(filename + ".shadow");
  {
    rdb::posixBinaryFileWithShadow file(filename, desc);
    EXPECT_NE(file.initializationError().find(filename + ".shadow"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(filename));
  }
  EXPECT_TRUE(std::filesystem::is_directory(filename + ".shadow"));
}

// Regresja E-03 (#270) - uzasadnienie przy tym samym tescie w test_faccposix.cpp.
TEST_F(ShadowFileTest, write_without_descriptor_returns_ebadf_even_when_errno_is_zero) {
  std::filesystem::create_directory(filename);
  rdb::posixBinaryFileWithShadow file(filename, desc);
  ASSERT_FALSE(file.initializationError().empty());

  BYTE data = 0xAA;
  errno     = 0;
  EXPECT_EQ(file.write(&data), EBADF);
  errno = 0;
  EXPECT_EQ(file.read(&data, 0), EBADF);
}

// Brak samego cienia tez jest akcesorem bez nosnika. Dawniej straz patrzyla tylko na fd, wiec
// dopisanie do glownego pliku przechodzilo mimo niepustego initializationError().
TEST_F(ShadowFileTest, write_without_shadow_descriptor_returns_ebadf) {
  std::filesystem::create_directory(filename + ".shadow");
  rdb::posixBinaryFileWithShadow file(filename, desc);
  ASSERT_FALSE(file.initializationError().empty());

  BYTE data = 0xAA;
  errno     = 0;
  EXPECT_EQ(file.write(&data), EBADF);
  errno = 0;
  EXPECT_EQ(file.read(&data, 0), EBADF);
}

// Verify append writes go to main file, not shadow
TEST_F(ShadowFileTest, test_faccposixshd_append_to_main) {
  // covers: faccposixshd.posix-binary-file-with-shadow.1~1, faccposixshd.posix-binary-file-with-shadow.4~1
  // covers: faccposixshd.posix-binary-file-with-shadow.7~1
  BYTE record;
  auto path = sandboxPath("shd_main");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 0xAA;
  GTEST_ASSERT_EQ(shd->write(&record), EXIT_SUCCESS);
  record = 0xBB;
  GTEST_ASSERT_EQ(shd->write(&record), EXIT_SUCCESS);

  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 2);

  // Shadow file should be empty (no updates, only appends)
  GTEST_ASSERT_EQ(filesize(path + ".shadow"), 0);

  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xAA);

  GTEST_ASSERT_EQ(shd->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xBB);
}

// Verify update writes go to shadow file, main file unchanged
TEST_F(ShadowFileTest, test_faccposixshd_update_to_shadow) {
  // covers: faccposixshd.posix-binary-file-with-shadow.1~1, faccposixshd.posix-binary-file-with-shadow.2~1
  // covers: faccposixshd.posix-binary-file-with-shadow.5~1
  BYTE record;
  auto path = sandboxPath("shd_update");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  // Append 3 records
  record = 10;
  shd->write(&record);
  record = 20;
  shd->write(&record);
  record = 30;
  shd->write(&record);

  // Update record at position 1 → goes to shadow
  record = 99;
  GTEST_ASSERT_EQ(shd->write(&record, 1), EXIT_SUCCESS);

  // Main file should still have original data (10, 20, 30)
  auto mainContents = readFile(path);
  GTEST_ASSERT_EQ(mainContents, std::vector<BYTE>({10, 20, 30}));

  // Shadow file should have one entry: (position=1, data=99)
  EXPECT_GT(filesize(path + ".shadow"), 0);

  // Read should return shadow value
  GTEST_ASSERT_EQ(shd->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 99);

  // Other records should be read from main file
  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 10);

  GTEST_ASSERT_EQ(shd->read(&record, 2), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 30);
}

// Verify multiple updates to same position - last write wins
TEST_F(ShadowFileTest, test_faccposixshd_multiple_updates_same_pos) {
  // covers: faccposixshd.posix-binary-file-with-shadow.6~1
  BYTE record;
  auto path = sandboxPath("shd_multi");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 10;
  shd->write(&record);
  record = 20;
  shd->write(&record);

  // Update position 0 multiple times
  record = 50;
  shd->write(&record, 0);
  record = 60;
  shd->write(&record, 0);
  record = 70;
  shd->write(&record, 0);

  // Last update should win
  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 70);

  // Main file untouched
  auto mainContents = readFile(path);
  GTEST_ASSERT_EQ(mainContents[0], 10);
}

// Verify merge applies shadow changes to main file and clears shadow
TEST_F(ShadowFileTest, test_faccposixshd_merge) {
  // covers: faccposixshd.posix-binary-file-with-shadow.2~1, faccposixshd.posix-binary-file-with-shadow.9~1
  BYTE record;
  auto path = sandboxPath("shd_merge");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 10;
  shd->write(&record);
  record = 20;
  shd->write(&record);
  record = 30;
  shd->write(&record);

  // Update two records
  record = 99;
  shd->write(&record, 0);
  record = 88;
  shd->write(&record, 2);

  // Merge shadow into main
  GTEST_ASSERT_EQ(shd->merge(), EXIT_SUCCESS);

  // Shadow should be empty after merge
  GTEST_ASSERT_EQ(filesize(path + ".shadow"), 0);

  // Main file should now have merged data
  auto mainContents = readFile(path);
  GTEST_ASSERT_EQ(mainContents, std::vector<BYTE>({99, 20, 88}));

  // Read should still work correctly
  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 99);

  GTEST_ASSERT_EQ(shd->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 20);

  GTEST_ASSERT_EQ(shd->read(&record, 2), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 88);
}

// Verify truncate clears both main and shadow files
TEST_F(ShadowFileTest, test_faccposixshd_truncate) {
  BYTE record;
  auto path = sandboxPath("shd_trunc");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 10;
  shd->write(&record);
  record = 99;
  shd->write(&record, 0);  // update to shadow

  // Truncate
  shd->write(nullptr, 0);

  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 0);
}

// Purge oproznia oba pliki W MIEJSCU - uzasadnienie przy tescie purge w test_faccposix.cpp.
// Tu dochodzi cien: wpis sprzed purge nie moze przeslonic nowego rekordu na tej samej pozycji.
TEST_F(ShadowFileTest, test_faccposixshd_purge_keeps_files_usable) {
  // covers: faccposixshd.posix-binary-file-with-shadow.10~1
  rdb::posixBinaryFileWithShadow shd(sandboxPath("shd_purge"), desc);
  BYTE record = 10;
  GTEST_ASSERT_EQ(shd.write(&record), EXIT_SUCCESS);
  record = 99;
  GTEST_ASSERT_EQ(shd.write(&record, 0), EXIT_SUCCESS);  // update -> cien
  GTEST_ASSERT_EQ(shd.write(nullptr, 0), EXIT_SUCCESS);
  record = 42;
  GTEST_ASSERT_EQ(shd.write(&record), EXIT_SUCCESS);
  EXPECT_EQ(rdbtest::ok(shd.count()), 1U);
  record = 0;
  EXPECT_EQ(shd.read(&record, 0), EXIT_SUCCESS);
  EXPECT_EQ(record, 42);
}

// Verify count returns only main file record count (shadow doesn't affect count)
TEST_F(ShadowFileTest, test_faccposixshd_count_ignores_shadow) {
  // covers: faccposixshd.posix-binary-file-with-shadow.12~1
  BYTE record;
  auto path = sandboxPath("shd_count");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 1;
  shd->write(&record);
  record = 2;
  shd->write(&record);

  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 2);

  // Update should not change count
  record = 99;
  shd->write(&record, 0);

  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 2);
}

// Verify reading from an empty file returns failure
TEST_F(ShadowFileTest, test_faccposixshd_read_empty_file) {
  BYTE record = 0xFF;
  auto path   = sandboxPath("shd_empty");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 0);
  GTEST_ASSERT_NE(std::filesystem::exists(path), 0);
}

// Verify reading beyond EOF returns ERANGE: no record at that position (contract at FileInterface::write)
TEST_F(ShadowFileTest, test_faccposixshd_read_beyond_eof) {
  BYTE record;
  auto path = sandboxPath("shd_beyond");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 0xAA;
  shd->write(&record);

  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 1);
  GTEST_ASSERT_EQ(shd->read(&record, 5), ERANGE);
}

// Verify shadow entry binary format: (size_t position, data[recordSize])
TEST_F(ShadowFileTest, test_faccposixshd_shadow_entry_format) {
  // covers: faccposixshd.posix-binary-file-with-shadow.3~1
  BYTE record;
  auto path = sandboxPath("shd_fmt");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 0x10;
  shd->write(&record);
  record = 0x20;
  shd->write(&record);

  // Update position 1
  record = 0xFF;
  shd->write(&record, 1);

  // Shadow file should contain exactly one entry: sizeof(size_t) + recsize bytes
  auto expectedSize = sizeof(size_t) + recsize;
  GTEST_ASSERT_EQ(filesize(path + ".shadow"), expectedSize);

  // Read raw shadow file and verify content
  auto raw = readFile(path + ".shadow");
  size_t storedPos;
  std::memcpy(&storedPos, raw.data(), sizeof(size_t));
  GTEST_ASSERT_EQ(storedPos, 1);
  GTEST_ASSERT_EQ(raw[sizeof(size_t)], 0xFF);
}

// Verify multi-byte record shadow operations
TEST_F(ShadowFileTest, test_faccposixshd_multibyte_record) {
  // covers: faccposixshd.posix-binary-file-with-shadow.4~1
  const size_t multiRecSize = 4;
  auto path                 = sandboxPath("shd_multi_rec");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, makeDescInt(multiRecSize));

  uint8_t rec1[4] = {0x01, 0x02, 0x03, 0x04};
  uint8_t rec2[4] = {0x0A, 0x0B, 0x0C, 0x0D};
  shd->write(rec1);
  shd->write(rec2);

  // Update position 0 (byte offset) with new data
  uint8_t upd[4] = {0xF1, 0xF2, 0xF3, 0xF4};
  shd->write(upd, 0);

  uint8_t buf[4] = {};
  GTEST_ASSERT_EQ(shd->read(buf, 0), EXIT_SUCCESS);
  EXPECT_EQ(buf[0], 0xF1);
  EXPECT_EQ(buf[1], 0xF2);
  EXPECT_EQ(buf[2], 0xF3);
  EXPECT_EQ(buf[3], 0xF4);

  // Position 1*multiRecSize (byte offset for second record) - unchanged
  GTEST_ASSERT_EQ(shd->read(buf, 1 * multiRecSize), EXIT_SUCCESS);
  EXPECT_EQ(buf[0], 0x0A);
  EXPECT_EQ(buf[1], 0x0B);
  EXPECT_EQ(buf[2], 0x0C);
  EXPECT_EQ(buf[3], 0x0D);

  // Main file still has original data
  auto mainContents = readFile(path);
  EXPECT_EQ(mainContents, std::vector<BYTE>({0x01, 0x02, 0x03, 0x04, 0x0A, 0x0B, 0x0C, 0x0D}));
}

// Verify data persists after close and reopen
TEST_F(ShadowFileTest, test_faccposixshd_persistence) {
  // covers: faccposixshd.posix-binary-file-with-shadow.15~1
  BYTE record;
  auto path = sandboxPath("shd_persist");

  {
    auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);
    record   = 0x10;
    shd->write(&record);
    record = 0x20;
    shd->write(&record);
    // Update position 0
    record = 0x99;
    shd->write(&record, 0);
  }  // close files

  // Reopen and verify shadow state persists
  auto shd2 = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  GTEST_ASSERT_EQ(shd2->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x99);  // from shadow

  GTEST_ASSERT_EQ(shd2->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x20);  // from main
}

// Verify merge with multiple updates to the same position applies all (last wins in main)
TEST_F(ShadowFileTest, test_faccposixshd_merge_multiple_updates_same_pos) {
  BYTE record;
  auto path = sandboxPath("shd_merge_multi");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 0xAA;
  shd->write(&record);

  // Multiple updates to position 0
  record = 0x11;
  shd->write(&record, 0);
  record = 0x22;
  shd->write(&record, 0);
  record = 0x33;
  shd->write(&record, 0);

  GTEST_ASSERT_EQ(shd->merge(), EXIT_SUCCESS);

  // After merge, main file should have last value
  auto mainContents = readFile(path);
  GTEST_ASSERT_EQ(mainContents[0], 0x33);

  // Shadow should be empty
  GTEST_ASSERT_EQ(filesize(path + ".shadow"), 0);

  // Read still works
  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x33);
}

// Verify write/read works correctly after merge
TEST_F(ShadowFileTest, test_faccposixshd_write_after_merge) {
  BYTE record;
  auto path = sandboxPath("shd_postmerge");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 0x10;
  shd->write(&record);
  record = 0x20;
  shd->write(&record);

  record = 0xFF;
  shd->write(&record, 0);

  GTEST_ASSERT_EQ(shd->merge(), EXIT_SUCCESS);

  // Continue using the accessor after merge
  record = 0x30;
  shd->write(&record);  // append
  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 3);

  record = 0xEE;
  shd->write(&record, 1);  // new shadow update

  GTEST_ASSERT_EQ(shd->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xEE);

  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xFF);  // from merged main

  GTEST_ASSERT_EQ(shd->read(&record, 2), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x30);  // appended after merge
}

// Verify name() returns the correct filename
TEST_F(ShadowFileTest, test_faccposixshd_name) {
  auto path = sandboxPath("shd_name");
  auto shd  = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  GTEST_ASSERT_EQ(shd->name(), path);
}

// Verify shadow file stays empty when only appends are performed
TEST_F(ShadowFileTest, test_faccposixshd_shadow_not_created_on_append_only) {
  BYTE record;
  auto path = sandboxPath("shd_appendonly");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  for (BYTE i = 0; i < 10; ++i) {
    record = i;
    shd->write(&record);
  }

  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 10);
  GTEST_ASSERT_EQ(filesize(path + ".shadow"), 0);
}

// Verify merge on empty shadow is a no-op and succeeds
TEST_F(ShadowFileTest, test_faccposixshd_merge_empty_shadow) {
  BYTE record;
  auto path = sandboxPath("shd_merge_empty");

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  record = 0xAA;
  shd->write(&record);
  record = 0xBB;
  shd->write(&record);

  // Merge with no shadow entries should succeed
  GTEST_ASSERT_EQ(shd->merge(), EXIT_SUCCESS);

  // Data unchanged
  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xAA);
  GTEST_ASSERT_EQ(shd->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xBB);
}

// Verify reopen restores main file alignment to whole records
TEST_F(ShadowFileTest, test_faccposixshd_restore_truncates_unaligned_main_file) {
  // covers: faccposixshd.posix-binary-file-with-shadow.14~1
  const size_t multiRecSize = 2;
  auto path                 = sandboxPath("shd_restore_main_align");

  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    const BYTE raw[] = {0x01, 0x02, 0x03, 0x04, 0xFF};  // 5 bytes: 2 full records + 1 trailing byte
    out.write(reinterpret_cast<const char *>(raw), sizeof(raw));
  }

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, makeDescInt(multiRecSize));

  // Constructor should truncate the trailing byte and restore consistent record state
  GTEST_ASSERT_EQ(filesize(path), static_cast<std::ifstream::pos_type>(4));
  GTEST_ASSERT_EQ(rdbtest::ok(shd->count()), 2);

  uint8_t rec[2] = {};
  GTEST_ASSERT_EQ(shd->read(rec, 0), EXIT_SUCCESS);
  EXPECT_EQ(rec[0], 0x01);
  EXPECT_EQ(rec[1], 0x02);

  GTEST_ASSERT_EQ(shd->read(rec, 2), EXIT_SUCCESS);
  EXPECT_EQ(rec[0], 0x03);
  EXPECT_EQ(rec[1], 0x04);

  GTEST_ASSERT_NE(shd->read(rec, 4), EXIT_SUCCESS);
}

// Verify reopen restores shadow file alignment to whole (position, data) entries
TEST_F(ShadowFileTest, test_faccposixshd_restore_truncates_unaligned_shadow_file) {
  // covers: faccposixshd.posix-binary-file-with-shadow.14~1
  auto path = sandboxPath("shd_restore_shadow_align");

  // Prepare main file with 2 records
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    const BYTE mainRaw[] = {0x10, 0x20};
    out.write(reinterpret_cast<const char *>(mainRaw), sizeof(mainRaw));
  }

  // Prepare shadow file: one valid entry + one trailing garbage byte
  {
    std::ofstream out(path + ".shadow", std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());

    const size_t position = 0;
    const BYTE updated    = 0x99;
    const BYTE garbage    = 0xAB;

    out.write(reinterpret_cast<const char *>(&position), sizeof(position));
    out.write(reinterpret_cast<const char *>(&updated), sizeof(updated));
    out.write(reinterpret_cast<const char *>(&garbage), sizeof(garbage));
  }

  auto shd = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);

  const auto expectedShadowSize =
      static_cast<std::ifstream::pos_type>(sizeof(size_t) + recsize);  // NOLINT(bugprone-narrowing-conversions)
  GTEST_ASSERT_EQ(filesize(path + ".shadow"), expectedShadowSize);

  BYTE record = 0;
  // Updated value should still be available from the valid shadow entry
  GTEST_ASSERT_EQ(shd->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x99);

  // Position without shadow update should still be read from main file
  GTEST_ASSERT_EQ(shd->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x20);
}

// shadow read(): EINTR within retry limit on fallback pread
TEST_F(ShadowFileTest, test_faccposixshd_read_eintr_within_limit_succeeds) {
  auto pfa = std::make_unique<rdb::posixBinaryFileWithShadow>(sandboxPath("shd_eintr_r_ok"), makeDesc(sizeof(uint8_t)));

  uint8_t data = 0xAA;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);  // append to main

  g_pread_eintr_count = 4;  // 4 failures, 5th succeeds
  uint8_t result      = 0;
  ASSERT_EQ(pfa->read(&result, 0), EXIT_SUCCESS);
  ASSERT_EQ(result, 0xAA);
}

// shadow read(): EINTR exceeding retry limit on fallback pread
TEST_F(ShadowFileTest, test_faccposixshd_read_eintr_exceeds_limit_fails) {
  auto pfa = std::make_unique<rdb::posixBinaryFileWithShadow>(sandboxPath("shd_eintr_r_fail"), makeDesc(sizeof(uint8_t)));

  uint8_t data = 0xAA;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);  // append to main

  g_pread_eintr_count = 10;  // well above maxRetries
  uint8_t result      = 0;
  ASSERT_NE(pfa->read(&result, 0), EXIT_SUCCESS);
}

// shadow append write(): EINTR within retry limit
TEST_F(ShadowFileTest, test_faccposixshd_append_write_eintr_within_limit_succeeds) {
  auto pfa = std::make_unique<rdb::posixBinaryFileWithShadow>(sandboxPath("shd_eintr_aw_ok"), makeDesc(sizeof(uint8_t)));

  g_write_eintr_count = 5;  // retries 1..5, 6th succeeds
  uint8_t data        = 0xBB;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);  // append (position = max)

  uint8_t result = 0;
  ASSERT_EQ(pfa->read(&result, 0), EXIT_SUCCESS);
  ASSERT_EQ(result, 0xBB);
}

// shadow append write(): EINTR exceeding retry limit
TEST_F(ShadowFileTest, test_faccposixshd_append_write_eintr_exceeds_limit_fails) {
  auto pfa = std::make_unique<rdb::posixBinaryFileWithShadow>(sandboxPath("shd_eintr_aw_fail"), makeDesc(sizeof(uint8_t)));

  g_write_eintr_count = 10;
  uint8_t data        = 0xCC;
  ASSERT_NE(pfa->write(&data), EXIT_SUCCESS);  // append should fail
}

// shadow update write(): keeps behavior for update path in shadow file
TEST_F(ShadowFileTest, test_faccposixshd_update_write_eintr_within_limit_succeeds) {
  auto pfa = std::make_unique<rdb::posixBinaryFileWithShadow>(sandboxPath("shd_eintr_uw_ok"), makeDesc(sizeof(uint8_t)));

  uint8_t data = 0xAA;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);

  g_write_eintr_count = 0;
  data                = 0xDD;
  ASSERT_EQ(pfa->write(&data, 0), EXIT_SUCCESS);

  uint8_t result = 0;
  ASSERT_EQ(pfa->read(&result, 0), EXIT_SUCCESS);
  ASSERT_EQ(result, 0xDD);
}

// shadow update write(): EINTR exceeding retry limit
TEST_F(ShadowFileTest, test_faccposixshd_update_write_eintr_exceeds_limit_fails) {
  auto pfa = std::make_unique<rdb::posixBinaryFileWithShadow>(sandboxPath("shd_eintr_uw_fail"), makeDesc(sizeof(uint8_t)));

  uint8_t data = 0xAA;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);

  g_write_eintr_count = 10;
  data                = 0xEE;
  ASSERT_NE(pfa->write(&data, 0), EXIT_SUCCESS);
}

// Awaria write() inna niz EINTR oddaje wlasne errno, jak w posixBinaryFile (#270, kryterium 3).
// Dawniej wariant z cieniem zwracal tu EXIT_FAILURE. Drugi zapis trafia w pozycje wpisu cienia.
TEST_F(ShadowFileTest, non_eintr_write_failure_returns_its_errno) {
  rdb::posixBinaryFileWithShadow file(sandboxPath("shd_write_error"), desc);
  BYTE data = 0xAA;

  g_write_error_on_call = 1;
  g_write_error_errno   = EACCES;
  EXPECT_EQ(file.write(&data), EACCES);

  ASSERT_EQ(file.write(&data), EXIT_SUCCESS);
  g_write_error_on_call = 1;
  g_write_error_errno   = EACCES;
  EXPECT_EQ(file.write(&data, 0), EACCES);
}

// To samo dla petli zapisu danych wpisu cienia: pozycja zapisana, awaria dopiero na danych.
TEST_F(ShadowFileTest, non_eintr_shadow_data_write_failure_returns_its_errno) {
  rdb::posixBinaryFileWithShadow file(sandboxPath("shd_data_write_error"), desc);
  BYTE data = 0xAA;
  ASSERT_EQ(file.write(&data), EXIT_SUCCESS);

  g_write_error_on_call = 2;  // zapis pozycji, potem zapis danych
  g_write_error_errno   = ENOSPC;
  EXPECT_EQ(file.write(&data, 0), ENOSPC);
}

// merge() podlega tej samej rodzinie kodow co read()/write(); dawniej zwracal EXIT_FAILURE,
// czyli takze EPERM. Bez deskryptora cienia fstat() odpowiada EBADF.
TEST_F(ShadowFileTest, merge_without_shadow_descriptor_returns_ebadf) {
  std::filesystem::create_directory(filename + ".shadow");
  rdb::posixBinaryFileWithShadow file(filename, desc);
  ASSERT_FALSE(file.initializationError().empty());

  errno = 0;
  EXPECT_EQ(file.merge(), EBADF);
}

// write() zwracajace 0 bajtow - uzasadnienie przy tym samym tescie w test_faccposix.cpp.
TEST_F(ShadowFileTest, zero_byte_append_returns_eio_without_writing_record) {
  rdb::posixBinaryFileWithShadow file(sandboxPath("shd_zero_append"), desc);
  BYTE data            = 0xAA;
  g_write_zero_on_call = 1;
  EXPECT_EQ(file.write(&data), EIO);
  EXPECT_EQ(rdbtest::ok(file.count()), 0);
}

// To samo dla petli zapisu danych wpisu cienia (aktualizacja rekordu).
TEST_F(ShadowFileTest, zero_byte_shadow_data_write_returns_eio) {
  rdb::posixBinaryFileWithShadow file(sandboxPath("shd_zero_update"), desc);
  BYTE data = 0xAA;
  ASSERT_EQ(file.write(&data), EXIT_SUCCESS);

  data                 = 0xBB;
  g_write_zero_on_call = 2;  // zapis pozycji, potem zapis danych
  EXPECT_EQ(file.write(&data, 0), EIO);
  EXPECT_EQ(rdbtest::ok(file.count()), 1);
}

// count(): awaria stat() inna niz ENOENT zwraca blad Errc::IO, zamiast oddac blad jako liczbe.
// Pilnowana regresja: `return -1` z count() dociera do storage::recordsCount_ jako SIZE_MAX
// (uzasadnienie kontraktu przy FileInterface::count). Dlatego sprawdzamy nie tylko to, ZE
// count() odmawia, ale i to, ze odmawia samo - komunikatem tej wlasnie funkcji.
TEST_F(ShadowFileTest, test_faccposixshd_count_stat_failure_is_fatal) {
  const std::string path = sandboxPath("shd_count_stat_fail");
  {
    auto pfa    = std::make_unique<rdb::posixBinaryFileWithShadow>(path, desc);
    BYTE record = 0xAA;
    GTEST_ASSERT_EQ(pfa->write(&record), EXIT_SUCCESS);
    // Kontrola dodatnia: z rozbrojonym licznikiem stat() dziala i count() liczy normalnie.
    GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 1);
  }

  rdb::posixBinaryFileWithShadow pfa(path, desc);
  g_stat_fail_count = 1;
  g_stat_fail_errno = EACCES;
  // Gdyby count() wrocilo do oddawania bledu jako liczby, test zobaczy wartosc zamiast bledu.
  const auto counted = pfa.count();
  ASSERT_RDB_ERROR(counted, rdb::Errc::IO);
  EXPECT_THAT(counted.error().message(), ::testing::HasSubstr("posixBinaryFileWithShadow::count: ::stat"));
}

// Numer, ktory ma juz archiwum: archiwum zostaje, a nowe dane i cien pod nazwami roboczymi (#740) - jak w
// faccposix. Pierwsza rotacja pod tym numerem jest kontrola: niczego nie zastaje i komunikatu nie ma.
TEST_F(ShadowFileTest, test_faccposixshd_rotation_keeps_an_existing_archive) {
  // covers: faccposixshd.posix-binary-file-with-shadow.19~1, fainterface.file-interface.10~1
  const std::string path   = sandboxPath("shd_rotate");
  const std::string shadow = path + ".shadow";
  for (const BYTE record : {BYTE{1}, BYTE{2}}) {
    LogCapture log;
    {
      rdb::posixBinaryFileWithShadow shd(path, desc, 7);
      GTEST_ASSERT_EQ(shd.write(&record), EXIT_SUCCESS);
      EXPECT_EQ(shd.rotatedFiles(), (std::vector<std::string>{path, shadow}));
    }
    EXPECT_EQ(readFile(path + ".old7"), std::vector<BYTE>{1});
    for (const auto &file : {path, shadow}) {
      EXPECT_TRUE(std::filesystem::exists(file + ".old7")) << file;
      EXPECT_EQ(std::filesystem::exists(file), record == 2) << file;
      const bool logged = log.text().find("'" + file + ".old7' already exists") != std::string::npos;
      EXPECT_EQ(logged, record == 2) << log.text();
    }
  }
  EXPECT_EQ(readFile(path), std::vector<BYTE>{2});

  {
    rdb::posixBinaryFileWithShadow shd(path, desc, 7);
    shd.setRotationNumber(8);
  }
  EXPECT_EQ(readFile(path + ".old8"), std::vector<BYTE>{2});
  EXPECT_TRUE(std::filesystem::exists(shadow + ".old8"));
  EXPECT_FALSE(std::filesystem::exists(path));
}

// ============================================================
// Urwany zapis i porzucenie plikow (#707) - uzasadnienie przy tych samych testach w test_faccposix.cpp
// ============================================================

TEST_F(ShadowFileTest, failed_append_restores_length_and_next_append_is_aligned) {
  // covers: faccposixshd.posix-binary-file-with-shadow.16~1
  const std::string path = sandboxPath("shd_enospc");
  rdb::posixBinaryFileWithShadow file(path, makeDesc(4));
  const std::vector<BYTE> first{1, 2, 3, 4};
  const std::vector<BYTE> next{9, 10, 11, 12};
  ASSERT_EQ(file.write(first.data()), EXIT_SUCCESS);
  EXPECT_EQ(g_ftruncate_calls, 0);
  EXPECT_EQ(g_fsync_calls, 0);

  tearWrite(1, 3);
  EXPECT_EQ(file.write(next.data()), ENOSPC);
  EXPECT_EQ(readFile(path), first);

  ASSERT_EQ(file.write(next.data()), EXIT_SUCCESS);
  EXPECT_EQ(readFile(path), std::vector<BYTE>({1, 2, 3, 4, 9, 10, 11, 12}));
}

// Wpis cienia to pozycja i dane, zapisywane osobno. Urwanie w ktorejkolwiek czesci przesuneloby
// nastepne wpisy, a merge() wpisalby wtedy smieci pod przypadkowe pozycje pliku glownego.
TEST_F(ShadowFileTest, failed_update_restores_shadow_length_and_next_update_is_aligned) {
  // covers: faccposixshd.posix-binary-file-with-shadow.16~1
  struct Tear {
    const char *part;
    int onCall;
    int error;
  };
  // Krotki zapis pozycji nie niesie errno, stad EIO.
  for (const Tear &tear : {Tear{"pozycja", 1, EIO}, Tear{"dane", 2, ENOSPC}}) {
    SCOPED_TRACE(tear.part);
    const std::string path = sandboxPath(std::string("shd_update_") + tear.part);
    rdb::posixBinaryFileWithShadow file(path, makeDesc(4));
    for (const BYTE v : {BYTE{1}, BYTE{2}})
      ASSERT_EQ(file.write(std::vector<BYTE>(4, v).data()), EXIT_SUCCESS);
    ASSERT_EQ(file.write(std::vector<BYTE>(4, 10).data(), 0), EXIT_SUCCESS);
    const auto shadow = readFile(path + ".shadow");
    EXPECT_EQ(g_ftruncate_calls, 0);

    tearWrite(tear.onCall, 3);
    EXPECT_EQ(file.write(std::vector<BYTE>(4, 99).data(), 4), tear.error);
    g_write_error_on_call = 0;  // przy urwanej pozycji drugiego write() juz nie ma
    EXPECT_EQ(readFile(path + ".shadow"), shadow);

    ASSERT_EQ(file.write(std::vector<BYTE>(4, 20).data(), 4), EXIT_SUCCESS);
    std::vector<BYTE> got(4);
    ASSERT_EQ(file.read(got.data(), 4), EXIT_SUCCESS);
    EXPECT_EQ(got, std::vector<BYTE>(4, 20));
    ASSERT_EQ(file.merge(), EXIT_SUCCESS);
    EXPECT_EQ(readFile(path), std::vector<BYTE>({10, 10, 10, 10, 20, 20, 20, 20}));
    g_ftruncate_calls = 0;
  }
}

TEST_F(ShadowFileTest, failed_length_restore_blocks_writes_until_purge) {
  // covers: faccposixshd.posix-binary-file-with-shadow.17~1
  const std::vector<BYTE> first{1, 2, 3, 4};
  const std::vector<BYTE> next{9, 10, 11, 12};
  for (const bool update : {false, true}) {
    SCOPED_TRACE(update ? "cien" : "plik glowny");
    const std::string path = sandboxPath(update ? "shd_blocked_update" : "shd_blocked_append");
    rdb::posixBinaryFileWithShadow file(path, makeDesc(4));
    ASSERT_EQ(file.write(first.data()), EXIT_SUCCESS);

    g_ftruncate_fail_count = 1;
    tearWrite(update ? 2 : 1, 3);
    EXPECT_EQ(update ? file.write(next.data(), 0) : file.write(next.data()), ENOSPC);
    const auto main   = readFile(path);
    const auto shadow = readFile(path + ".shadow");
    ASSERT_EQ(main.size() + shadow.size(), update ? 4U + sizeof(size_t) + 3U : 7U);

    EXPECT_EQ(file.write(next.data()), EIO);
    EXPECT_EQ(file.write(next.data(), 0), EIO);
    EXPECT_EQ(readFile(path), main);
    EXPECT_EQ(readFile(path + ".shadow"), shadow);
    std::vector<BYTE> got(4);
    EXPECT_EQ(file.read(got.data(), 0), EXIT_SUCCESS);
    EXPECT_EQ(got, first);

    ASSERT_EQ(file.write(nullptr, 0), EXIT_SUCCESS);
    EXPECT_EQ(file.write(next.data()), EXIT_SUCCESS);
    EXPECT_EQ(readFile(path), next);
  }
}

TEST_F(ShadowFileTest, unaligned_tail_that_cannot_be_trimmed_blocks_writes) {
  // covers: faccposixshd.posix-binary-file-with-shadow.17~1
  const std::vector<BYTE> next{9, 10, 11, 12};
  for (const char *suffix : {"", ".shadow"}) {
    SCOPED_TRACE(suffix);
    const std::string path = sandboxPath(*suffix == '\0' ? "shd_open_main" : "shd_open_shadow");
    std::ofstream(path + suffix, std::ios::binary) << "abcde";
    g_ftruncate_fail_count = 1;
    rdb::posixBinaryFileWithShadow file(path, makeDesc(4));
    EXPECT_EQ(file.write(next.data()), EIO);
    EXPECT_EQ(file.write(next.data(), 0), EIO);
    EXPECT_EQ(filesize(path + suffix), std::ifstream::pos_type(5));
  }
}

TEST_F(ShadowFileTest, discard_closes_without_fsync) {
  // covers: faccposixshd.posix-binary-file-with-shadow.11~2, faccposixshd.posix-binary-file-with-shadow.15~1
  const std::string path = sandboxPath("shd_discard");
  BYTE data              = 0xAA;
  {
    rdb::posixBinaryFileWithShadow file(path, desc);
    ASSERT_EQ(file.write(&data), EXIT_SUCCESS);
    file.discard();
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_FALSE(std::filesystem::exists(path + ".shadow"));
    EXPECT_EQ(file.write(&data), EBADF);
  }
  EXPECT_EQ(g_fsync_calls, 0);
  {
    rdb::posixBinaryFileWithShadow file(path, desc);
    ASSERT_EQ(file.write(&data), EXIT_SUCCESS);
  }
  EXPECT_EQ(g_fsync_calls, 2);  // plik glowny i cien
}

// Archiwum rotacji (#707): aktualizacje z archiwum cienia wygrywaja, brak cienia to brak aktualizacji, a pliki - takze
// urwane - zostaja bez zmian.
TEST_F(ShadowFileTest, archive_is_read_with_its_shadow_and_never_changed) {
  // covers: faccposixshd.posix-binary-file-with-shadow.18~1
  const std::string path = sandboxPath("shd_archive");
  const auto desc4       = makeDesc(4);
  std::array<uint8_t, 4> record{'n', 'e', 'w', '!'};
  {
    rdb::posixBinaryFileWithShadow file(path, desc4, 3);
    for (const char *text : {"aaaa", "bbbb"})
      ASSERT_EQ(file.write(reinterpret_cast<const uint8_t *>(text)), EXIT_SUCCESS);
    ASSERT_EQ(file.write(record.data(), 4), EXIT_SUCCESS);
  }
  const std::string shadow = path + ".shadow.old3";
  ASSERT_TRUE(std::filesystem::exists(shadow));
  std::ofstream(path + ".old3", std::ios::binary | std::ios::app) << "c";
  std::ofstream(shadow, std::ios::binary | std::ios::app) << "c";
  const auto shadowBytes = std::filesystem::file_size(shadow);

  const auto expectRecord = [&](rdb::posixBinaryFileWithShadow &file, const size_t position, const std::string &text) {
    ASSERT_EQ(file.read(record.data(), position), EXIT_SUCCESS);
    EXPECT_EQ(std::string(record.begin(), record.end()), text);
  };
  {
    rdb::posixBinaryFileWithShadow file(path, desc4, 7, false, 3);
    ASSERT_EQ(file.initializationError(), "");
    EXPECT_EQ(rdbtest::ok(file.count()), 2U);
    expectRecord(file, 0, "aaaa");
    expectRecord(file, 4, "new!");
    EXPECT_EQ(file.write(record.data()), EROFS);
    EXPECT_EQ(file.write(record.data(), 0), EROFS);
    EXPECT_EQ(file.write(nullptr, 0), EROFS);
    EXPECT_EQ(file.merge(), EROFS);
  }
  EXPECT_EQ(std::filesystem::file_size(path + ".old3"), 9U);
  EXPECT_EQ(std::filesystem::file_size(shadow), shadowBytes);

  std::filesystem::remove(shadow);
  {
    rdb::posixBinaryFileWithShadow file(path, desc4, -1, false, 3);
    ASSERT_EQ(file.initializationError(), "");
    expectRecord(file, 4, "bbbb");
    EXPECT_EQ(file.write(record.data()), EROFS);
  }
  const rdb::posixBinaryFileWithShadow missing(path, desc4, -1, false, 4);
  EXPECT_EQ(missing.initializationErrno(), ENOENT);

  // Cien jest, ale nie wolno go otworzyc (dowiazanie, #374): to blad, a nie "brak aktualizacji".
  std::filesystem::create_symlink(path + ".old3", shadow);
  EXPECT_EQ(rdb::posixBinaryFileWithShadow(path, desc4, -1, false, 3).initializationErrno(), ELOOP);
  std::filesystem::remove(shadow);

  std::vector<std::string> left;
  for (const auto &entry : std::filesystem::directory_iterator(std::filesystem::path(path).parent_path()))
    left.push_back(entry.path().filename().string());
  EXPECT_EQ(left, std::vector<std::string>{"shd_archive.old3"});
}

// NOLINTEND(modernize-avoid-c-arrays)
