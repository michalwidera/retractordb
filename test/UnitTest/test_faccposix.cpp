#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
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
#include "rdb/faccposix.hpp"
#include "rdb/storage.hpp"
#include "rdbResult.hpp"
#include "syscallWrap.hpp"

using BYTE = unsigned char;

// Akcesor trzyma deskryptor, wiec nie wolno go ani kopiowac, ani przenosic - R-01, #274.
static_assert(!std::is_copy_constructible_v<rdb::posixBinaryFile>);
static_assert(!std::is_copy_assignable_v<rdb::posixBinaryFile>);
static_assert(!std::is_move_constructible_v<rdb::posixBinaryFile>);
static_assert(!std::is_move_assignable_v<rdb::posixBinaryFile>);

// Helper: create a single-field Descriptor of given byte size (BYTE type)
static rdb::Descriptor makeDesc(size_t size) { return {"f", static_cast<int>(size), 1, rdb::BYTE}; }

// ctest -R '^ut-test_faccposix' -V

// Source under test:
// src/rdb/lib/faccposix.cc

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
static thread_local bool g_write_close_fd_once = false;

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
  if (g_write_close_fd_once) {
    g_write_close_fd_once = false;
    ::close(fd);
    return __real_write(fd, buf, count);
  }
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

struct fileInfo {
  int sizeFromSystem;
  std::vector<BYTE> fileContents;
};

// --- Test fixture ---
// Creates a clean sandbox directory before each test and removes it after

class PosixFileTest : public ::testing::Test {
 protected:
  const std::filesystem::path sandBoxFolder = std::filesystem::temp_directory_path() / "test_faccposix";
  const std::string filename                = "test_file";
  const size_t recsize                      = sizeof(BYTE);
  const rdb::Descriptor desc                = makeDesc(sizeof(BYTE));

  void SetUp() override {
    g_pread_eintr_count    = 0;
    g_write_eintr_count    = 0;
    g_write_error_on_call  = 0;
    g_write_error_errno    = 0;
    g_write_zero_on_call   = 0;
    g_write_close_fd_once  = false;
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
    g_write_close_fd_once  = false;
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
// posixBinaryFile tests
// ============================================================

// Verify basic write (append) and read of records
TEST_F(PosixFileTest, test_faccposix_write_and_read) {
  // covers: faccposix.posix-binary-file.2~1, faccposix.posix-binary-file.4~1, faccposix.posix-binary-file.5~1
  BYTE record;

  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_test"), desc);

  record = 0xAA;
  GTEST_ASSERT_EQ(pfa->write(&record), EXIT_SUCCESS);
  record = 0xBB;
  GTEST_ASSERT_EQ(pfa->write(&record), EXIT_SUCCESS);
  record = 0xCC;
  GTEST_ASSERT_EQ(pfa->write(&record), EXIT_SUCCESS);

  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 3);

  GTEST_ASSERT_EQ(pfa->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xAA);

  GTEST_ASSERT_EQ(pfa->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xBB);

  GTEST_ASSERT_EQ(pfa->read(&record, 2), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0xCC);
}

// Verify read beyond EOF returns ERANGE: no record at that position (contract at FileInterface::write)
TEST_F(PosixFileTest, test_faccposix_read_beyond_eof) {
  BYTE record;

  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_eof"), desc);

  record = 0x11;
  GTEST_ASSERT_EQ(pfa->write(&record), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 1);

  // Reading at position beyond file size should fail
  GTEST_ASSERT_EQ(pfa->read(&record, 99), ERANGE);
}

// Verify read from empty file returns ERANGE
TEST_F(PosixFileTest, test_faccposix_read_empty_file) {
  BYTE record = 0xFF;

  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_empty"), desc);

  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 0);
  GTEST_ASSERT_EQ(pfa->read(&record, 0), ERANGE);
}

// Verify truncate (write nullptr at position 0) clears the file
TEST_F(PosixFileTest, test_faccposix_truncate) {
  // covers: faccposix.posix-binary-file.8~1
  BYTE record;

  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_trunc"), desc);

  record = 0x01;
  pfa->write(&record);
  record = 0x02;
  pfa->write(&record);
  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 2);

  // Truncate
  pfa->write(nullptr, 0);
  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 0);

  // Read after truncate should fail
  GTEST_ASSERT_NE(pfa->read(&record, 0), 0);
}

// Purge oproznia plik W MIEJSCU: deskryptor zostaje wazny, a zapis po purge trafia do
// widocznego pliku. Dawniej purge kasowal plik po nazwie przy otwartym deskryptorze - zapisy
// szly do skasowanego i-wezla, count() (stat po nazwie) zwracal 0, odczyt oddawal dane sprzed
// purge, a wszystko ginelo przy zamknieciu.
TEST_F(PosixFileTest, test_faccposix_purge_keeps_file_usable) {
  // covers: faccposix.posix-binary-file.6~1
  const std::string path = sandboxPath("posix_purge");
  {
    rdb::posixBinaryFile pfa(path, desc);
    BYTE record = 0x01;
    GTEST_ASSERT_EQ(pfa.write(&record), EXIT_SUCCESS);
    record = 0x02;
    GTEST_ASSERT_EQ(pfa.write(&record), EXIT_SUCCESS);
    GTEST_ASSERT_EQ(pfa.write(nullptr, 0), EXIT_SUCCESS);
    record = 0x42;
    GTEST_ASSERT_EQ(pfa.write(&record), EXIT_SUCCESS);
    EXPECT_EQ(rdbtest::ok(pfa.count()), 1U);
    record = 0;
    EXPECT_EQ(pfa.read(&record, 0), EXIT_SUCCESS);
    EXPECT_EQ(record, 0x42);
  }
  std::ifstream in(path, std::ios::binary);
  EXPECT_EQ(std::vector<char>(std::istreambuf_iterator<char>(in), {}), std::vector<char>({0x42}));
}

// Verify update-in-place overwrites record at given byte position
TEST_F(PosixFileTest, test_faccposix_update_in_place) {
  // covers: faccposix.posix-binary-file.2~1
  BYTE record;

  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_update"), desc);

  record = 10;
  pfa->write(&record);
  record = 20;
  pfa->write(&record);
  record = 30;
  pfa->write(&record);

  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 3);

  // Update record at byte position 1
  record = 99;
  GTEST_ASSERT_EQ(pfa->write(&record, 1), EXIT_SUCCESS);

  // Count should remain unchanged
  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 3);

  // Verify updated record
  GTEST_ASSERT_EQ(pfa->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 99);

  // Verify other records are untouched
  GTEST_ASSERT_EQ(pfa->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 10);

  GTEST_ASSERT_EQ(pfa->read(&record, 2), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 30);
}

// Verify name() returns the path passed at construction
TEST_F(PosixFileTest, test_faccposix_name) {
  auto path = sandboxPath("posix_name");
  auto pfa  = std::make_unique<rdb::posixBinaryFile>(path, desc);

  EXPECT_EQ(pfa->name(), path);
}

// Verify multi-byte record write and read
TEST_F(PosixFileTest, test_faccposix_multibyte_record) {
  // covers: faccposix.posix-binary-file.3~1
  int record;
  auto recsize_int = sizeof(int);

  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_multi"),
                                                    rdb::Descriptor("f", static_cast<int>(recsize_int), 1, rdb::INTEGER));

  record = 1000;
  GTEST_ASSERT_EQ(pfa->write(reinterpret_cast<uint8_t *>(&record)), EXIT_SUCCESS);
  record = 2000;
  GTEST_ASSERT_EQ(pfa->write(reinterpret_cast<uint8_t *>(&record)), EXIT_SUCCESS);

  GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 2);

  GTEST_ASSERT_EQ(pfa->read(reinterpret_cast<uint8_t *>(&record), 0 * recsize_int), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 1000);

  GTEST_ASSERT_EQ(pfa->read(reinterpret_cast<uint8_t *>(&record), 1 * recsize_int), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 2000);

  // Partial read: position aligned to half a record from end
  GTEST_ASSERT_EQ(pfa->read(reinterpret_cast<uint8_t *>(&record), recsize_int + recsize_int / 2), EIO);
}

// Verify data persists on disk after destructor (durability via reopen)
TEST_F(PosixFileTest, test_faccposix_persistence) {
  // covers: faccposix.posix-binary-file.9~1
  BYTE record;
  auto path = sandboxPath("posix_persist");

  {
    auto pfa = std::make_unique<rdb::posixBinaryFile>(path, desc);
    record   = 0x42;
    pfa->write(&record);
    record = 0x43;
    pfa->write(&record);
  }  // destructor closes file

  // Reopen and verify data persists
  auto pfa2 = std::make_unique<rdb::posixBinaryFile>(path, desc);
  GTEST_ASSERT_EQ(rdbtest::ok(pfa2->count()), 2);

  GTEST_ASSERT_EQ(pfa2->read(&record, 0), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x42);

  GTEST_ASSERT_EQ(pfa2->read(&record, 1), EXIT_SUCCESS);
  GTEST_ASSERT_EQ(record, 0x43);
}

// read(): EINTR within retry limit (4 failures, 5th attempt succeeds)
TEST_F(PosixFileTest, test_faccposix_read_eintr_within_limit_succeeds) {
  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_eintr_r_ok"), makeDesc(sizeof(uint8_t)));

  uint8_t data = 0xAA;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);

  g_pread_eintr_count = 4;  // maxRetries is 5 -> 4 failures + 1 success
  uint8_t result      = 0;
  ASSERT_EQ(pfa->read(&result, 0), EXIT_SUCCESS);
  ASSERT_EQ(result, 0xAA);
}

// read(): EINTR exceeding retry limit (all 5 attempts are EINTR)
TEST_F(PosixFileTest, test_faccposix_read_eintr_exceeds_limit_fails) {
  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_eintr_r_fail"), makeDesc(sizeof(uint8_t)));

  uint8_t data = 0xAA;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);

  g_pread_eintr_count = 10;  // well above maxRetries
  uint8_t result      = 0;
  ASSERT_NE(pfa->read(&result, 0), EXIT_SUCCESS);
}

// write(): EINTR within retry limit (5 failures, 6th attempt succeeds)
TEST_F(PosixFileTest, test_faccposix_write_eintr_within_limit_succeeds) {
  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_eintr_w_ok"), makeDesc(sizeof(uint8_t)));

  g_write_eintr_count = 5;  // maxRetries is 5 -> retries 1..5 allowed, 6th succeeds
  uint8_t data        = 0xBB;
  ASSERT_EQ(pfa->write(&data), EXIT_SUCCESS);

  uint8_t result = 0;
  ASSERT_EQ(pfa->read(&result, 0), EXIT_SUCCESS);
  ASSERT_EQ(result, 0xBB);
}

// write(): EINTR exceeding retry limit (6+ failures -> gives up)
TEST_F(PosixFileTest, test_faccposix_write_eintr_exceeds_limit_fails) {
  auto pfa = std::make_unique<rdb::posixBinaryFile>(sandboxPath("posix_eintr_w_fail"), makeDesc(sizeof(uint8_t)));

  g_write_eintr_count = 10;  // well above maxRetries
  uint8_t data        = 0xCC;
  ASSERT_NE(pfa->write(&data), EXIT_SUCCESS);
}

// Regresja E-03 (#270): akcesor bez deskryptora zwracal errno po cudzym wywolaniu, a przy errno == 0
// zapis meldowal powodzenie. Status ma opisywac przyczyne niezaleznie od stanu errno.
TEST_F(PosixFileTest, write_without_descriptor_returns_ebadf_even_when_errno_is_zero) {
  std::filesystem::create_directory(filename);
  rdb::posixBinaryFile file(filename, desc);
  ASSERT_FALSE(file.initializationError().empty());

  BYTE data = 0xAA;
  errno     = 0;
  EXPECT_EQ(file.write(&data), EBADF);
  errno = 0;
  EXPECT_EQ(file.read(&data, 0), EBADF);
}

// Awaria write() inna niz EINTR oddaje wlasne errno - ten sam kod co wariant z cieniem (#270, kryterium 3).
TEST_F(PosixFileTest, non_eintr_write_failure_returns_its_errno) {
  rdb::posixBinaryFile file(sandboxPath("posix_write_error"), desc);
  BYTE data             = 0xAA;
  g_write_error_on_call = 1;
  g_write_error_errno   = EACCES;
  EXPECT_EQ(file.write(&data), EACCES);
}

// write() zwracajace 0 bajtow nie posuwa zapisu. Dawniej petla ponawiala je bez limitu (0 zerowalo
// licznik ponowien), wiec trwale 0 dawalo petle bez konca; teraz pierwsze 0 konczy zapis z EIO.
TEST_F(PosixFileTest, zero_byte_write_returns_eio_without_writing_record) {
  rdb::posixBinaryFile file(sandboxPath("posix_zero_write"), desc);
  BYTE data            = 0xAA;
  g_write_zero_on_call = 1;
  EXPECT_EQ(file.write(&data), EIO);
  EXPECT_EQ(rdbtest::ok(file.count()), 0);
}

// storage nie liczy nieudanego dopisania: blad Errc::IO zapada przed recordsCount_++. Wlasnosc storage,
// nie akcesora - test przechodzi takze na kodzie sprzed #270. Galezi `fd < 0` z E-03 nie da sie
// osiagnac przez storage, bo attachStorage() odrzuca akcesor z niepustym initializationError();
// dlatego deskryptor zamyka tu nakladka na write(), a jadro odpowiada EBADF. Sam blad E-03
// pilnuje write_without_descriptor_returns_ebadf_even_when_errno_is_zero.
TEST_F(PosixFileTest, storage_append_failure_is_fatal_without_count_increment) {
  auto sOwner           = rdbtest::ok(rdb::storage::create("closed_fd", "closed_fd_data", ".", "POSIX"));
  rdb::storage &s       = *sOwner;
  const auto descriptor = makeDesc(sizeof(BYTE));
  ASSERT_RDB_OK(s.attachDescriptor(&descriptor));
  s.getPayload()->setItem(0, static_cast<BYTE>(0xAA));
  g_write_close_fd_once = true;
  EXPECT_RDB_ERROR(s.write(), rdb::Errc::IO);
  EXPECT_EQ(s.getRecordsCount(), 0U);
}

// count(): awaria stat() inna niz ENOENT zwraca blad Errc::IO, zamiast oddac blad jako liczbe.
// Pilnowana regresja: `return -1` z count() dociera do storage::recordsCount_ jako SIZE_MAX
// (uzasadnienie kontraktu przy FileInterface::count). Dlatego sprawdzamy nie tylko to, ZE
// count() odmawia, ale i to, ze odmawia samo - komunikatem tej wlasnie funkcji.
TEST_F(PosixFileTest, test_faccposix_count_stat_failure_is_fatal) {
  // covers: faccposix.posix-binary-file.5~1, fainterface.file-interface.6~1
  const std::string path = sandboxPath("posix_count_stat_fail");
  {
    auto pfa    = std::make_unique<rdb::posixBinaryFile>(path, desc);
    BYTE record = 0xAA;
    GTEST_ASSERT_EQ(pfa->write(&record), EXIT_SUCCESS);
    // Kontrola dodatnia: z rozbrojonym licznikiem stat() dziala i count() liczy normalnie.
    GTEST_ASSERT_EQ(rdbtest::ok(pfa->count()), 1);
  }

  rdb::posixBinaryFile pfa(path, desc);
  g_stat_fail_count = 1;
  g_stat_fail_errno = EACCES;
  // Gdyby count() wrocilo do oddawania bledu jako liczby, test zobaczy wartosc zamiast bledu.
  const auto counted = pfa.count();
  ASSERT_RDB_ERROR(counted, rdb::Errc::IO);
  EXPECT_THAT(counted.error().message(), ::testing::HasSubstr("posixBinaryFile::count: ::stat"));
}

// Numer, ktory ma juz archiwum: rename() nadpisalby je bez pytania i do 0.1.18 tak bylo, a slad zostawal
// tylko w logu (#281, #740). Archiwum zostaje, nowe dane zostaja pod nazwa robocza. Pierwsza rotacja pod tym
// numerem jest kontrola - niczego nie zastaje i komunikatu nie ma.
TEST_F(PosixFileTest, test_faccposix_rotation_keeps_an_existing_archive) {
  // covers: faccposix.posix-binary-file.10~2, fainterface.file-interface.10~1
  const std::string path    = sandboxPath("posix_rotate");
  const std::string archive = path + ".old7";
  for (const BYTE record : {BYTE{1}, BYTE{2}}) {
    LogCapture log;
    {
      rdb::posixBinaryFile pfa(path, desc, 7);
      GTEST_ASSERT_EQ(pfa.write(&record), EXIT_SUCCESS);
      EXPECT_EQ(pfa.rotatedFiles(), std::vector<std::string>{path});
    }
    EXPECT_EQ(readFile(archive), std::vector<BYTE>{1});
    EXPECT_EQ(std::filesystem::exists(path), record == 2);
    const bool logged = log.text().find("'" + archive + "' already exists") != std::string::npos;
    EXPECT_EQ(logged, record == 2) << log.text();
  }
  EXPECT_EQ(readFile(path), std::vector<BYTE>{2});

  // Plik, ktory zostal, trafia do archiwum pod innym numerem.
  {
    rdb::posixBinaryFile pfa(path, desc, 7);
    pfa.setRotationNumber(8);
  }
  EXPECT_EQ(readFile(path + ".old8"), std::vector<BYTE>{2});
  EXPECT_FALSE(std::filesystem::exists(path));
}

// ============================================================
// Urwane dopisanie i porzucenie pliku (#707)
// ============================================================

// Dysk pelny w polowie rekordu: w pliku nie zostaje poczatek rekordu, wiec nastepne dopisanie trafia na
// granice rekordu. Udane dopisanie nie wola ani ftruncate(), ani fsync() - lezy w mierzonym czasie slotu.
TEST_F(PosixFileTest, failed_append_restores_length_and_next_append_is_aligned) {
  // covers: faccposix.posix-binary-file.11~1, storagefile.restore-storage-length.1~1
  const std::string path = sandboxPath("posix_enospc");
  rdb::posixBinaryFile file(path, makeDesc(4));
  const std::vector<BYTE> first{1, 2, 3, 4};
  const std::vector<BYTE> lost{5, 6, 7, 8};
  const std::vector<BYTE> next{9, 10, 11, 12};
  ASSERT_EQ(file.write(first.data()), EXIT_SUCCESS);
  EXPECT_EQ(g_ftruncate_calls, 0);
  EXPECT_EQ(g_fsync_calls, 0);

  tearWrite(1, 3);
  EXPECT_EQ(file.write(lost.data()), ENOSPC);
  EXPECT_EQ(readFile(path), first);

  ASSERT_EQ(file.write(next.data()), EXIT_SUCCESS);
  EXPECT_EQ(rdbtest::ok(file.count()), 2U);
  EXPECT_EQ(readFile(path), std::vector<BYTE>({1, 2, 3, 4, 9, 10, 11, 12}));
}

// Urwanego poczatku nie da sie usunac: kazdy nastepny rekord bylby przesuniety, wiec akcesor odmawia
// zapisu. Odczyt dziala, a purge oproznia plik i przywraca zapis.
TEST_F(PosixFileTest, failed_length_restore_blocks_writes_until_purge) {
  // covers: faccposix.posix-binary-file.12~1, storagefile.restore-storage-length.1~1
  const std::string path = sandboxPath("posix_blocked");
  rdb::posixBinaryFile file(path, makeDesc(4));
  const std::vector<BYTE> first{1, 2, 3, 4};
  const std::vector<BYTE> next{9, 10, 11, 12};
  ASSERT_EQ(file.write(first.data()), EXIT_SUCCESS);

  tearWrite(1, 3);
  g_ftruncate_fail_count = 1;
  EXPECT_EQ(file.write(next.data()), ENOSPC);
  const auto torn = readFile(path);
  ASSERT_EQ(torn.size(), 7U);

  EXPECT_EQ(file.write(next.data()), EIO);
  EXPECT_EQ(file.write(next.data(), 0), EIO);
  EXPECT_EQ(readFile(path), torn) << "odrzucony zapis nie moze ruszyc pliku";
  std::vector<BYTE> got(4);
  EXPECT_EQ(file.read(got.data(), 0), EXIT_SUCCESS);
  EXPECT_EQ(got, first);

  ASSERT_EQ(file.write(nullptr, 0), EXIT_SUCCESS);
  EXPECT_EQ(file.write(next.data()), EXIT_SUCCESS);
  EXPECT_EQ(readFile(path), next);
}

// Ten sam stan zastany przy otwarciu: urwany koniec po poprzedniej sesji, ktorego nie da sie przyciac.
TEST_F(PosixFileTest, unaligned_tail_that_cannot_be_trimmed_blocks_writes) {
  // covers: faccposix.posix-binary-file.12~1
  const std::string path = sandboxPath("posix_open_blocked");
  std::ofstream(path, std::ios::binary) << "abcde";
  g_ftruncate_fail_count = 1;
  rdb::posixBinaryFile file(path, makeDesc(4));
  const std::vector<BYTE> next{9, 10, 11, 12};
  EXPECT_EQ(file.write(next.data()), EIO);
  EXPECT_EQ(filesize(path), std::ifstream::pos_type(5));
}

// Ta sama awaria widziana przez storage, czyli tak, jak trafia na nia sesja xtrdb: licznik rekordow i
// zawartosc pliku zostaja zgodne, a dopisanie po zwolnieniu miejsca jest czytelne.
TEST_F(PosixFileTest, storage_append_after_full_disk_keeps_records_readable) {
  auto sOwner           = rdbtest::ok(rdb::storage::create("enospc", "enospc_data", ".", "POSIX"));
  rdb::storage &s       = *sOwner;
  const auto descriptor = rdb::Descriptor("f", 4, 1, rdb::INTEGER);
  ASSERT_RDB_OK(s.attachDescriptor(&descriptor));
  s.getPayload()->setItem(0, 11);
  ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);

  s.getPayload()->setItem(0, 22);
  tearWrite(1, 2);
  EXPECT_RDB_ERROR(s.write(), rdb::Errc::IO);

  s.getPayload()->setItem(0, 33);
  ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
  EXPECT_EQ(s.getRecordsCount(), 2U);
  int value = 0;
  ASSERT_EQ(rdbtest::ok(s.read(1, reinterpret_cast<uint8_t *>(&value))), rdb::ReadStatus::Ok);
  EXPECT_EQ(value, 33);
}

// Plik porzucony celowo znika od razu, bez utrwalania danych, ktorych nikt nie przeczyta. Zwykle
// zamkniecie nadal wola fsync().
TEST_F(PosixFileTest, discard_closes_without_fsync) {
  // covers: faccposix.posix-binary-file.7~2, faccposix.posix-binary-file.9~1
  const std::string path = sandboxPath("posix_discard");
  BYTE data              = 0xAA;
  {
    rdb::posixBinaryFile file(path, desc);
    ASSERT_EQ(file.write(&data), EXIT_SUCCESS);
    file.discard();
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_EQ(file.write(&data), EBADF);
  }
  EXPECT_EQ(g_fsync_calls, 0);
  {
    rdb::posixBinaryFile file(path, desc);
    ASSERT_EQ(file.write(&data), EXIT_SUCCESS);
  }
  EXPECT_EQ(g_fsync_calls, 1);
}

// Archiwum rotacji (#707): sam odczyt. Urwany rekord na koncu zostaje na dysku, a brak pliku nie tworzy go.
TEST_F(PosixFileTest, archive_is_read_without_touching_the_file) {
  // covers: faccposix.posix-binary-file.13~1
  const std::string path = sandboxPath("posix_archive");
  const auto desc4       = makeDesc(4);
  std::ofstream(path + ".old3", std::ios::binary) << "aaaabbbbcc";
  std::array<uint8_t, 4> record{};
  {
    rdb::posixBinaryFile file(path, desc4, 7, false, 3);
    ASSERT_EQ(file.initializationError(), "");
    EXPECT_EQ(file.name(), path + ".old3");
    EXPECT_EQ(rdbtest::ok(file.count()), 2U);
    EXPECT_EQ(file.read(record.data(), 4), EXIT_SUCCESS);
    EXPECT_EQ(record[0], 'b');
    EXPECT_EQ(file.write(record.data()), EROFS);
    EXPECT_EQ(file.write(record.data(), 0), EROFS);
    EXPECT_EQ(file.write(nullptr, 0), EROFS);
  }
  EXPECT_EQ(std::filesystem::file_size(path + ".old3"), 10U);
  EXPECT_FALSE(std::filesystem::exists(path));
  EXPECT_FALSE(std::filesystem::exists(path + ".old7"));

  const rdb::posixBinaryFile missing(path, desc4, -1, false, 4);
  EXPECT_EQ(missing.initializationErrno(), ENOENT);
  EXPECT_FALSE(std::filesystem::exists(path + ".old4"));
}
