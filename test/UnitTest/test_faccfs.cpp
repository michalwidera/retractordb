#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <tuple>
#include <vector>

#include "logCapture.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/faccfs.hpp"
#include "rdb/storage.hpp"
#include "rdbResult.hpp"
#include "syscallWrap.hpp"

// Tests intentionally use raw byte buffers for low-level I/O API verification.
// NOLINTBEGIN(modernize-avoid-c-arrays)

// ctest -R '^ut-test_faccfs' -V

using BYTE = unsigned char;

static rdb::Descriptor makeDesc(size_t size) { return {"f", static_cast<int>(size), 1, rdb::BYTE}; }

// Dysk zapelnia sie w polowie rekordu (#707): najblizsze write() zapisuje g_write_short_bytes bajtow,
// nastepne zwraca ENOSPC. g_ftruncate_fail_count najblizszych ftruncate() zwraca EIO.

static thread_local size_t g_write_short_bytes = 0;
static thread_local bool g_write_enospc_next   = false;
static thread_local int g_ftruncate_fail_count = 0;
static thread_local int g_ftruncate_calls      = 0;

extern "C" {
ssize_t __real_write(int fd, const void *buf, size_t count);
int __real_ftruncate(int fd, off_t length);

ssize_t __wrap_write(int fd, const void *buf, size_t count) {
  if (g_write_enospc_next) {
    g_write_enospc_next = false;
    errno               = ENOSPC;
    return -1;
  }
  if (g_write_short_bytes > 0) {
    const size_t bytes  = g_write_short_bytes;
    g_write_short_bytes = 0;
    g_write_enospc_next = true;
    return __real_write(fd, buf, bytes);
  }
  return __real_write(fd, buf, count);
}

int __wrap_ftruncate(int fd, off_t length) {
  ++g_ftruncate_calls;
  if (g_ftruncate_fail_count > 0) {
    --g_ftruncate_fail_count;
    errno = EIO;
    return -1;
  }
  return __real_ftruncate(fd, length);
}
}

RDB_WRAP_SYSCALL(ssize_t, write, (int fd, const void *buf, size_t count), (fd, buf, count));
RDB_WRAP_SYSCALL(int, ftruncate, (int fd, off_t length), (fd, length));

static std::string fileText(const std::string &path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

static const uint8_t *bytes(const char *text) { return reinterpret_cast<const uint8_t *>(text); }

// --- Test fixture ---

class FaccfsTest : public ::testing::Test {
 protected:
  const std::filesystem::path sandBoxFolder = std::filesystem::temp_directory_path() / "test_faccfs";
  const std::string filename                = "test_file";
  const size_t AREA_SIZE                    = 10;

  void SetUp() override {
    g_write_short_bytes    = 0;
    g_write_enospc_next    = false;
    g_ftruncate_fail_count = 0;
    g_ftruncate_calls      = 0;
    if (std::filesystem::is_directory(sandBoxFolder)) {
      std::filesystem::remove_all(sandBoxFolder);
    }
    std::filesystem::create_directories(sandBoxFolder);
    std::filesystem::current_path(sandBoxFolder);
  }

  void TearDown() override {
    if (std::filesystem::is_directory(sandBoxFolder)) {
      std::filesystem::remove_all(sandBoxFolder);
    }
  }

  std::string sandboxPath(const std::string &name) { return (sandBoxFolder / name).string(); }
};

// ============================================================
// Basic write and read
// ============================================================

TEST_F(FaccfsTest, write_and_read_single_record) {
  // covers: faccfs.generic-binary-file.1~1, faccfs.generic-binary-file.7~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t wData[10];
  std::memcpy(wData, "test data!", AREA_SIZE);
  ASSERT_EQ(gf.write(wData), EXIT_SUCCESS);

  uint8_t rData[10] = {};
  ASSERT_EQ(gf.read(rData, 0), EXIT_SUCCESS);
  EXPECT_EQ(std::memcmp(rData, "test data!", AREA_SIZE), 0);
}

// ============================================================
// count() - previously 0% coverage
// ============================================================

TEST_F(FaccfsTest, count_returns_zero_for_new_file) {
  auto desc = makeDesc(AREA_SIZE);
  // Create an empty file so count() can open it
  std::ofstream(sandboxPath(filename), std::ios::binary).close();

  rdb::genericBinaryFile gf(sandboxPath(filename), desc);
  EXPECT_EQ(rdbtest::ok(gf.count()), 0U);
}

TEST_F(FaccfsTest, count_returns_correct_number_of_records) {
  // covers: faccfs.generic-binary-file.6~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10];
  std::memcpy(data, "record aaa", AREA_SIZE);
  ASSERT_EQ(gf.write(data), EXIT_SUCCESS);

  std::memcpy(data, "record bbb", AREA_SIZE);
  ASSERT_EQ(gf.write(data), EXIT_SUCCESS);

  std::memcpy(data, "record ccc", AREA_SIZE);
  ASSERT_EQ(gf.write(data), EXIT_SUCCESS);

  EXPECT_EQ(rdbtest::ok(gf.count()), 3U);
}

TEST_F(FaccfsTest, count_after_update_does_not_change) {
  // covers: faccfs.generic-binary-file.6~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10];
  std::memcpy(data, "record aaa", AREA_SIZE);
  gf.write(data);
  std::memcpy(data, "record bbb", AREA_SIZE);
  gf.write(data);

  EXPECT_EQ(rdbtest::ok(gf.count()), 2U);

  // Update record 0 (in-place) should not change count
  std::memcpy(data, "record xxx", AREA_SIZE);
  gf.write(data, 0);

  EXPECT_EQ(rdbtest::ok(gf.count()), 2U);
}

// ============================================================
// name()
// ============================================================

TEST_F(FaccfsTest, name_returns_filename) {
  auto desc = makeDesc(AREA_SIZE);
  auto path = sandboxPath(filename);
  rdb::genericBinaryFile gf(path, desc);

  EXPECT_EQ(gf.name(), path);
}

// ============================================================
// Append multiple records and read them back
// ============================================================

TEST_F(FaccfsTest, append_multiple_and_read_back) {
  // covers: faccfs.generic-binary-file.3~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  const char *records[] = {"aaaaaaaaaa", "bbbbbbbbbb", "cccccccccc", "dddddddddd"};
  uint8_t data[10];

  for (auto &rec : records) {
    std::memcpy(data, rec, AREA_SIZE);
    ASSERT_EQ(gf.write(data), EXIT_SUCCESS);
  }

  EXPECT_EQ(rdbtest::ok(gf.count()), 4U);

  for (size_t i = 0; i < 4; ++i) {
    uint8_t rData[10] = {};
    ASSERT_EQ(gf.read(rData, i * AREA_SIZE), EXIT_SUCCESS);
    EXPECT_EQ(std::memcmp(rData, records[i], AREA_SIZE), 0);
  }
}

// Odczyt poza koncem: 0 bajtow to brak rekordu pod pozycja (ERANGE), rekord urwany w polowie
// to EIO - kontrakt przy FileInterface::write, wspolny z wariantami posixowymi.
TEST_F(FaccfsTest, read_beyond_end_returns_erange_and_torn_record_eio) {
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10] = {};
  ASSERT_EQ(gf.write(data), EXIT_SUCCESS);

  uint8_t rData[10] = {};
  EXPECT_EQ(gf.read(rData, AREA_SIZE), ERANGE);
  EXPECT_EQ(gf.read(rData, AREA_SIZE / 2), EIO);
}

// ============================================================
// Update in-place
// ============================================================

TEST_F(FaccfsTest, update_in_place_modifies_correct_record) {
  // covers: faccfs.generic-binary-file.4~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10];
  std::memcpy(data, "record aaa", AREA_SIZE);
  gf.write(data);
  std::memcpy(data, "record bbb", AREA_SIZE);
  gf.write(data);
  std::memcpy(data, "record ccc", AREA_SIZE);
  gf.write(data);

  // Update middle record (position = AREA_SIZE = record 1)
  std::memcpy(data, "record XXX", AREA_SIZE);
  ASSERT_EQ(gf.write(data, AREA_SIZE), EXIT_SUCCESS);

  // Verify record 0 unchanged
  uint8_t rData[10] = {};
  gf.read(rData, 0);
  EXPECT_EQ(std::memcmp(rData, "record aaa", AREA_SIZE), 0);

  // Verify record 1 updated
  gf.read(rData, AREA_SIZE);
  EXPECT_EQ(std::memcmp(rData, "record XXX", AREA_SIZE), 0);

  // Verify record 2 unchanged
  gf.read(rData, 2 * AREA_SIZE);
  EXPECT_EQ(std::memcmp(rData, "record ccc", AREA_SIZE), 0);
}

// ============================================================
// Destructor with percounter >= 0 - file rotation
// ============================================================

TEST_F(FaccfsTest, destructor_rotates_file_when_percounter_set) {
  auto desc = makeDesc(AREA_SIZE);
  auto path = sandboxPath("rotate_file");

  {
    rdb::genericBinaryFile gf(path, desc, 3);

    uint8_t data[10];
    std::memcpy(data, "rotate dat", AREA_SIZE);
    gf.write(data);

    // File should exist at original path before destruction
    EXPECT_TRUE(std::filesystem::exists(path));
  }
  // After destruction, file should be renamed to .old3
  EXPECT_FALSE(std::filesystem::exists(path));
  EXPECT_TRUE(std::filesystem::exists(path + ".old3"));

  // Verify rotated file contents are intact
  std::ifstream in(path + ".old3", std::ios::binary);
  uint8_t rData[10] = {};
  in.read(reinterpret_cast<char *>(rData), static_cast<std::streamsize>(AREA_SIZE));
  EXPECT_EQ(std::memcmp(rData, "rotate dat", AREA_SIZE), 0);
}

TEST_F(FaccfsTest, destructor_rotates_file_percounter_zero) {
  auto desc = makeDesc(AREA_SIZE);
  auto path = sandboxPath("rotate_zero");

  {
    rdb::genericBinaryFile gf(path, desc, 0);

    uint8_t data[10];
    std::memcpy(data, "rotatezero", AREA_SIZE);
    gf.write(data);
  }
  EXPECT_FALSE(std::filesystem::exists(path));
  EXPECT_TRUE(std::filesystem::exists(path + ".old0"));
}

// Numer, ktory ma juz archiwum: archiwum zostaje, a nowe dane pod nazwa robocza (#740) - jak w faccposix.
// Pierwsza rotacja pod tym numerem jest kontrola: niczego nie zastaje i komunikatu nie ma.
TEST_F(FaccfsTest, destructor_keeps_an_existing_archive) {
  // covers: faccfs.generic-binary-file.11~1
  auto desc                 = makeDesc(AREA_SIZE);
  auto path                 = sandboxPath("rotate_twice");
  const std::string archive = path + ".old3";
  const auto contentOf      = [](const std::string &file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  for (const std::string record : {"session 01", "session 02"}) {
    LogCapture log;
    {
      rdb::genericBinaryFile gf(path, desc, 3);
      EXPECT_EQ(gf.write(reinterpret_cast<const uint8_t *>(record.data())), EXIT_SUCCESS);
    }
    const bool second = record == "session 02";
    EXPECT_EQ(contentOf(archive), "session 01");
    EXPECT_EQ(contentOf(path), second ? record : "");
    const bool logged = log.text().find("'" + archive + "' already exists") != std::string::npos;
    EXPECT_EQ(logged, second) << log.text();
  }
}

// Numer archiwum mozna zmienic do konca zycia akcesora, a ujemny zostawia plik na miejscu. Akcesor otwarty
// bez rotacji numeru nie przyjmuje.
TEST_F(FaccfsTest, rotation_number_can_be_changed_before_closing) {
  // covers: fainterface.file-interface.10~1
  auto desc = makeDesc(AREA_SIZE);
  auto path = sandboxPath("renumber");
  for (const auto &[opened, changed, expected] :
       std::vector<std::tuple<int, int, std::string>>{{3, 5, ".old5"}, {3, -1, ""}, {-1, 5, ""}}) {
    SCOPED_TRACE(std::to_string(opened) + " -> " + std::to_string(changed));
    {
      rdb::genericBinaryFile gf(path, desc, opened);
      EXPECT_EQ(gf.write(reinterpret_cast<const uint8_t *>("rotate dat")), EXIT_SUCCESS);
      EXPECT_EQ(gf.rotatedFiles(), opened < 0 ? std::vector<std::string>{} : std::vector<std::string>{path});
      gf.setRotationNumber(changed);
      EXPECT_EQ(gf.rotatedFiles().empty(), opened < 0 || changed < 0);
    }
    for (const std::string suffix : {"", ".old3", ".old5"})
      EXPECT_EQ(std::filesystem::exists(path + suffix), suffix == expected) << suffix;
    std::filesystem::remove(path + expected);
  }
}

// Purge przez write(nullptr, 0) oproznia plik. Warunek galezi purge wymagal dawniej takze
// recordSize_ == 0 - nieosiagalne, bo write() konczy sie przy zerze FatalError - wiec purge
// wpadal w zwykly zapis spod nullptr (UB).
TEST_F(FaccfsTest, purge_empties_file) {
  auto desc = makeDesc(AREA_SIZE);
  auto path = sandboxPath("purge_file");
  rdb::genericBinaryFile gf(path, desc);
  uint8_t data[10];
  std::memcpy(data, "purge data", AREA_SIZE);
  gf.write(data);
  gf.write(data);
  ASSERT_EQ(rdbtest::ok(gf.count()), 2U);

  EXPECT_EQ(gf.write(nullptr, 0), EXIT_SUCCESS);
  EXPECT_EQ(rdbtest::ok(gf.count()), 0U);
  EXPECT_TRUE(std::filesystem::exists(path));
}

TEST_F(FaccfsTest, destructor_no_rotation_when_percounter_negative) {
  auto desc = makeDesc(AREA_SIZE);
  auto path = sandboxPath("no_rotate");

  {
    rdb::genericBinaryFile gf(path, desc, -1);

    uint8_t data[10];
    std::memcpy(data, "no rotate!", AREA_SIZE);
    gf.write(data);
  }
  // File should still exist at original path - no rotation
  EXPECT_TRUE(std::filesystem::exists(path));
  EXPECT_FALSE(std::filesystem::exists(path + ".old-1"));
}

// ============================================================
// Null-aware interface: nullBitset is cleared on read
// ============================================================

TEST_F(FaccfsTest, read_clears_null_bitset) {
  // covers: faccfs.generic-binary-file.5~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10];
  std::memcpy(data, "nullbitset", AREA_SIZE);
  std::vector<bool> nullBitset = {true, false, true};
  gf.write(data, nullBitset, std::numeric_limits<size_t>::max());

  // Pre-fill nullBitset with values
  std::vector<bool> readNulls = {true, true, true};
  uint8_t rData[10]           = {};
  ASSERT_EQ(gf.read(rData, readNulls, 0), EXIT_SUCCESS);

  // genericBinaryFile clears nullBitset on read (no null tracking)
  EXPECT_TRUE(readNulls.empty());
  EXPECT_EQ(std::memcmp(rData, "nullbitset", AREA_SIZE), 0);
}

// ============================================================
// Write with null-aware interface (explicit nullBitset)
// ============================================================

TEST_F(FaccfsTest, write_with_null_bitset_append) {
  // covers: faccfs.generic-binary-file.5~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10];
  std::memcpy(data, "null write", AREA_SIZE);
  std::vector<bool> nullBitset = {false, true};

  ASSERT_EQ(gf.write(data, nullBitset, std::numeric_limits<size_t>::max()), EXIT_SUCCESS);

  uint8_t rData[10] = {};
  gf.read(rData, 0);
  EXPECT_EQ(std::memcmp(rData, "null write", AREA_SIZE), 0);
}

TEST_F(FaccfsTest, write_with_null_bitset_update) {
  // covers: faccfs.generic-binary-file.5~1
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10];
  std::memcpy(data, "first rec!", AREA_SIZE);
  gf.write(data);

  std::memcpy(data, "updated!ab", AREA_SIZE);
  std::vector<bool> nullBitset = {false};
  ASSERT_EQ(gf.write(data, nullBitset, 0), EXIT_SUCCESS);

  uint8_t rData[10] = {};
  gf.read(rData, 0);
  EXPECT_EQ(std::memcmp(rData, "updated!ab", AREA_SIZE), 0);
}

// ============================================================
// Single byte record size
// ============================================================

TEST_F(FaccfsTest, single_byte_record_size) {
  // covers: faccfs.generic-binary-file.1~1
  auto desc = makeDesc(1);
  rdb::genericBinaryFile gf(sandboxPath("single_byte"), desc);

  uint8_t w = 0xAB;
  ASSERT_EQ(gf.write(&w), EXIT_SUCCESS);
  w = 0xCD;
  ASSERT_EQ(gf.write(&w), EXIT_SUCCESS);

  EXPECT_EQ(rdbtest::ok(gf.count()), 2U);

  uint8_t r = 0;
  gf.read(&r, 0);
  EXPECT_EQ(r, 0xAB);
  gf.read(&r, 1);
  EXPECT_EQ(r, 0xCD);
}

// ============================================================
// Large record size
// ============================================================

TEST_F(FaccfsTest, large_record_size) {
  // covers: faccfs.generic-binary-file.1~1
  const size_t LARGE = 4096;
  auto desc          = makeDesc(LARGE);
  rdb::genericBinaryFile gf(sandboxPath("large_record"), desc);

  std::vector<uint8_t> wData(LARGE, 0);
  std::memset(wData.data(), 0xAA, LARGE);
  ASSERT_EQ(gf.write(wData.data()), EXIT_SUCCESS);

  std::memset(wData.data(), 0xBB, LARGE);
  ASSERT_EQ(gf.write(wData.data()), EXIT_SUCCESS);

  EXPECT_EQ(rdbtest::ok(gf.count()), 2U);

  std::vector<uint8_t> rData(LARGE, 0);
  gf.read(rData.data(), 0);
  EXPECT_EQ(rData[0], 0xAA);
  EXPECT_EQ(rData[LARGE - 1], 0xAA);

  gf.read(rData.data(), LARGE);
  EXPECT_EQ(rData[0], 0xBB);
  EXPECT_EQ(rData[LARGE - 1], 0xBB);
}

// ============================================================
// Destructor rotation does not crash if file does not exist
// ============================================================

TEST_F(FaccfsTest, destructor_rotation_nonexistent_file_no_crash) {
  auto desc = makeDesc(AREA_SIZE);
  auto path = sandboxPath("nonexistent");

  {
    // percounter=5 but no file written - destructor should not crash
    rdb::genericBinaryFile gf(path, desc, 5);
  }
  EXPECT_FALSE(std::filesystem::exists(path));
  EXPECT_FALSE(std::filesystem::exists(path + ".old5"));
}

// ============================================================
// Write append then update first record, verify with count
// ============================================================

TEST_F(FaccfsTest, append_and_update_first_record) {
  auto desc = makeDesc(AREA_SIZE);
  rdb::genericBinaryFile gf(sandboxPath(filename), desc);

  uint8_t data[10];
  std::memcpy(data, "original!a", AREA_SIZE);
  gf.write(data);
  std::memcpy(data, "second rec", AREA_SIZE);
  gf.write(data);

  EXPECT_EQ(rdbtest::ok(gf.count()), 2U);

  // Update first record at position 0
  std::memcpy(data, "MODIFIED!a", AREA_SIZE);
  gf.write(data, 0);

  // Count should remain the same
  EXPECT_EQ(rdbtest::ok(gf.count()), 2U);

  uint8_t rData[10] = {};
  gf.read(rData, 0);
  EXPECT_EQ(std::memcmp(rData, "MODIFIED!a", AREA_SIZE), 0);

  gf.read(rData, AREA_SIZE);
  EXPECT_EQ(std::memcmp(rData, "second rec", AREA_SIZE), 0);
}

// ============================================================
// storage::purge() over an accessor that cannot empty its medium
// ============================================================

// Nieudany purge zwraca blad Errc::IO, zamiast wyzerowac recordsCount_ nad danymi, ktore zostaly na
// nosniku - dawniej storage::purge() pomijal status akcesora. Plik danych podmieniony na katalog:
// faccfs otwiera plik przy kazdej operacji, wiec otwarcie z obcieciem zawodzi dopiero w purge.
TEST_F(FaccfsTest, storage_purge_failure_is_fatal) {
  auto sOwner           = rdbtest::ok(rdb::storage::create("purge_fail", "purge_fail_data", ".", "GENERIC"));
  rdb::storage &s       = *sOwner;
  const auto descriptor = makeDesc(sizeof(BYTE));
  ASSERT_RDB_OK(s.attachDescriptor(&descriptor));
  s.getPayload()->setItem(0, static_cast<BYTE>(0xAA));
  ASSERT_EQ(rdbtest::ok(s.write()), rdb::WriteStatus::Ok);
  ASSERT_TRUE(std::filesystem::remove("purge_fail_data"));
  std::filesystem::create_directory("purge_fail_data");
  const auto purged = s.purge();
  ASSERT_RDB_ERROR(purged, rdb::Errc::IO);
  EXPECT_THAT(purged.error().message(), ::testing::ContainsRegex("storage::purge: purge of .*purge_fail_data.* failed"));
  EXPECT_EQ(s.getRecordsCount(), 1U) << "nieudany purge nie moze wyzerowac licznika nad danymi";
}

// ============================================================
// Urwane dopisanie (#707) - uzasadnienie przy tych samych testach w test_faccposix.cpp
// ============================================================

TEST_F(FaccfsTest, failed_append_restores_length_and_next_append_is_aligned) {
  // covers: faccfs.generic-binary-file.9~1
  const std::string path = sandboxPath("fs_enospc");
  rdb::genericBinaryFile gf(path, makeDesc(4));
  ASSERT_EQ(gf.write(bytes("aaaa")), EXIT_SUCCESS);
  EXPECT_EQ(g_ftruncate_calls, 0);

  g_write_short_bytes = 3;
  EXPECT_EQ(gf.write(bytes("bbbb")), EIO);
  EXPECT_EQ(fileText(path), "aaaa");

  ASSERT_EQ(gf.write(bytes("cccc")), EXIT_SUCCESS);
  EXPECT_EQ(rdbtest::ok(gf.count()), 2U);
  EXPECT_EQ(fileText(path), "aaaacccc");
}

TEST_F(FaccfsTest, failed_length_restore_blocks_writes_until_purge) {
  // covers: faccfs.generic-binary-file.10~1
  const std::string path = sandboxPath("fs_blocked");
  rdb::genericBinaryFile gf(path, makeDesc(4));
  ASSERT_EQ(gf.write(bytes("aaaa")), EXIT_SUCCESS);

  g_write_short_bytes    = 3;
  g_ftruncate_fail_count = 1;
  EXPECT_EQ(gf.write(bytes("bbbb")), EIO);
  ASSERT_EQ(fileText(path), "aaaabbb");

  EXPECT_EQ(gf.write(bytes("cccc")), EIO);
  EXPECT_EQ(gf.write(bytes("cccc"), 0), EIO);
  EXPECT_EQ(fileText(path), "aaaabbb") << "odrzucony zapis nie moze ruszyc pliku";
  std::vector<BYTE> got(4);
  EXPECT_EQ(gf.read(got.data(), 0), EXIT_SUCCESS);
  EXPECT_EQ(got, std::vector<BYTE>(4, 'a'));

  ASSERT_EQ(gf.write(nullptr, 0), EXIT_SUCCESS);
  EXPECT_EQ(gf.write(bytes("cccc")), EXIT_SUCCESS);
  EXPECT_EQ(fileText(path), "cccc");
}

// Urwany koniec po sesji zabitej w polowie zapisu: akcesor przycina go przy otwarciu, tak jak warianty
// posixowe, a gdy przyciecie sie nie uda, nie dopisuje przesunietych rekordow.
TEST_F(FaccfsTest, unaligned_tail_is_trimmed_on_open) {
  // covers: faccfs.generic-binary-file.8~1, storagefile.storage-fd.8~1
  const std::string path = sandboxPath("fs_open_torn");
  std::ofstream(path, std::ios::binary) << "aaaab";
  LogCapture log;
  rdb::genericBinaryFile gf(path, makeDesc(4));
  EXPECT_EQ(fileText(path), "aaaa");
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_WARN
  // Build Release wycina SPDLOG_WARN przy kompilacji.
  EXPECT_THAT(log.text(), ::testing::HasSubstr("has 1 trailing bytes"));
#endif
  ASSERT_EQ(gf.write(bytes("cccc")), EXIT_SUCCESS);
  EXPECT_EQ(fileText(path), "aaaacccc");
}

TEST_F(FaccfsTest, unaligned_tail_that_cannot_be_trimmed_blocks_writes) {
  // covers: faccfs.generic-binary-file.10~1
  const std::string path = sandboxPath("fs_open_blocked");
  std::ofstream(path, std::ios::binary) << "aaaab";
  g_ftruncate_fail_count = 1;
  rdb::genericBinaryFile gf(path, makeDesc(4));
  EXPECT_EQ(gf.write(bytes("cccc")), EIO);
  EXPECT_EQ(fileText(path), "aaaab");
}

// NOLINTEND(modernize-avoid-c-arrays)
