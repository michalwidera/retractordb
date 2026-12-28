// Scenariusze użycia klasy metaShadow
//
// metaShadow przechowuje nadpisania wzorca null (.meta.shadow) dla magazynów
// posiadających plik cienia danych (.shadow). Testy weryfikują bezpośrednio jej API:
// append/lookup, persystencję po przeładowaniu, kolejność nadpisań oraz discard().

#include <gtest/gtest.h>

#include "rdb/descriptor.hpp"
#include "rdb/metaShadow.hpp"
#include "rdbResult.hpp"
#include "syscallWrap.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

// Dysk, na ktorym zostalo g_disk_room bajtow, jak w test_metaData.cpp (#700). Wartosc ujemna wylacza ograniczenie.
static thread_local ssize_t g_disk_room = -1;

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

// ---------------------------------------------------------------------------
// Konfiguracja: każdy test dostaje świeży plik meta i descriptor 3-polowy,
// analogicznie do test_metaData_usage.cpp.
// ---------------------------------------------------------------------------

struct ShadowUsageFixture : public ::testing::Test {
  const std::string file       = "usage_shadow.meta";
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

TEST_F(ShadowUsageFixture, reload_replaces_memory_and_last_override_survives_restart) {
  // covers: metashadow.meta-shadow.1~1, metashadow.meta-shadow.2~1, metashadow.meta-shadow.3~1, metashadow.meta-shadow.4~1
  // covers: metashadow.shadow-override.1~1
  const auto readBytes = [&](const std::string &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  std::ofstream(file, std::ios::binary) << "main index sentinel";
  rdb::metaShadow shadow(descriptor, file);
  shadow.appendOverride(2, allNull);
  shadow.appendOverride(2, allPresent);
  EXPECT_EQ(readBytes(file), "main index sentinel");
  std::string expected;
  for (char bits : {char{7}, char{0}}) {
    expected.push_back(0);
    const size_t index  = 2;
    const size_t fields = 3;
    expected.append(reinterpret_cast<const char *>(&index), sizeof(index));
    expected.append(reinterpret_cast<const char *>(&fields), sizeof(fields));
    expected.push_back(bits);
  }
  EXPECT_EQ(readBytes(shadowFile), expected);
  rdb::metaShadow reopened(descriptor, file);
  reopened.load();
  EXPECT_EQ(reopened.lookup(2), allPresent);
  ASSERT_EQ(reopened.overrides().size(), 2U);
  EXPECT_EQ(reopened.overrides()[0].nullBitset, allNull);
  EXPECT_EQ(reopened.overrides()[1].nullBitset, allPresent);
  std::filesystem::remove(shadowFile);
  reopened.load();
  EXPECT_TRUE(reopened.overrides().empty());
  EXPECT_FALSE(reopened.lookup(2));
}

TEST_F(ShadowUsageFixture, failed_shadow_open_keeps_main_bytes_but_only_updates_memory) {
  // covers: metashadow.meta-shadow.2~1
  const std::string original = "original shadow target";
  std::ofstream(file) << original;
  std::filesystem::create_symlink(file, shadowFile);
  rdb::metaShadow shadow(descriptor, file);
  shadow.appendOverride(1, allNull);
  EXPECT_EQ(shadow.lookup(1), allNull);
  std::ifstream input(file);
  EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()), original);
  rdb::metaShadow reopened(descriptor, file);
  reopened.load();
  EXPECT_FALSE(reopened.lookup(1));
}

// ---------------------------------------------------------------------------
// Scenariusz 1: Brak nadpisania → lookup() zwraca std::nullopt.
// ---------------------------------------------------------------------------
TEST_F(ShadowUsageFixture, scenariusz_brak_nadpisania) {
  rdb::metaShadow shadow(descriptor, file);
  EXPECT_FALSE(shadow.lookup(0).has_value());
  EXPECT_TRUE(shadow.overrides().empty());
}

// ---------------------------------------------------------------------------
// Scenariusz 2: Nadpisanie rekordu jest widoczne przez lookup() i tworzy plik cienia.
// ---------------------------------------------------------------------------
TEST_F(ShadowUsageFixture, scenariusz_nadpisanie_widoczne) {
  rdb::metaShadow shadow(descriptor, file);

  shadow.appendOverride(2, allPresent);

  auto ov = shadow.lookup(2);
  ASSERT_TRUE(ov.has_value());
  EXPECT_EQ(*ov, allPresent);
  EXPECT_FALSE(shadow.lookup(1).has_value());
  EXPECT_TRUE(std::filesystem::exists(shadowFile));
}

// ---------------------------------------------------------------------------
// Scenariusz 3: Wielokrotne nadpisania tej samej pozycji - ostatnie wygrywa.
// ---------------------------------------------------------------------------
TEST_F(ShadowUsageFixture, scenariusz_ostatnie_nadpisanie_wygrywa) {
  // covers: metashadow.meta-shadow.3~1
  rdb::metaShadow shadow(descriptor, file);

  shadow.appendOverride(2, allNull);
  shadow.appendOverride(2, allPresent);

  auto ov = shadow.lookup(2);
  ASSERT_TRUE(ov.has_value());
  EXPECT_EQ(*ov, allPresent);
  EXPECT_EQ(shadow.overrides().size(), 2U);  // obie wersje zachowane w kolejności zapisu
}

// ---------------------------------------------------------------------------
// Scenariusz 4: Persystencja - nowa instancja odczytuje nadpisania z pliku cienia po load().
// ---------------------------------------------------------------------------
TEST_F(ShadowUsageFixture, scenariusz_persystencja_po_restarcie) {
  // covers: metashadow.meta-shadow.4~1
  {
    rdb::metaShadow shadow(descriptor, file);
    shadow.appendOverride(0, allNull);
    shadow.appendOverride(2, allPresent);
  }

  rdb::metaShadow reopened(descriptor, file);
  EXPECT_FALSE(reopened.lookup(0).has_value());  // przed load() nic nie jest wczytane

  reopened.load();
  EXPECT_EQ(reopened.overrides().size(), 2U);
  ASSERT_TRUE(reopened.lookup(0).has_value());
  EXPECT_EQ(*reopened.lookup(0), allNull);
  ASSERT_TRUE(reopened.lookup(2).has_value());
  EXPECT_EQ(*reopened.lookup(2), allPresent);
}

// ---------------------------------------------------------------------------
// Scenariusz 5: discard() czyści pamięć i usuwa plik cienia.
// ---------------------------------------------------------------------------
TEST_F(ShadowUsageFixture, scenariusz_discard) {
  rdb::metaShadow shadow(descriptor, file);
  shadow.appendOverride(2, allPresent);
  ASSERT_TRUE(std::filesystem::exists(shadowFile));

  shadow.discard();

  EXPECT_FALSE(shadow.lookup(2).has_value());
  EXPECT_TRUE(shadow.overrides().empty());
  EXPECT_FALSE(std::filesystem::exists(shadowFile));
}

// ---------------------------------------------------------------------------
// Uszkodzony bitsetSize w .meta.shadow (#421): długość z pliku porównywana z ramką
// wpisu przed zaokrągleniem w packedByteCount.
// ---------------------------------------------------------------------------
namespace {

// Offset pola bitsetSize we wpisie: flaga (1 B) + recordIndex (8 B).
constexpr size_t kBitsetSizeOffset = sizeof(uint8_t) + sizeof(size_t);

}  // namespace

TEST(MetaShadowOverrideTest, deserialize_odrzuca_bitsetSize_spoza_ramki) {
  const rdb::metaShadow::ShadowOverride original{.recordIndex = 4, .nullBitset = {true, false, true}};
  const auto serialized = original.serialize();  // 1 bajt bitsetu = miejsce na 8 bitow

  const auto same = rdb::metaShadow::ShadowOverride::deserialize(serialized);  // kontrola dodatnia
  ASSERT_TRUE(same.has_value());
  EXPECT_EQ(same->recordIndex, 4U);
  EXPECT_EQ(same->nullBitset, original.nullBitset);

  for (const size_t bitsetSize : {SIZE_MAX, SIZE_MAX - 6, size_t{1} << 40, size_t{9}}) {
    SCOPED_TRACE(bitsetSize);
    auto raw = serialized;
    std::memcpy(raw.data() + kBitsetSizeOffset, &bitsetSize, sizeof(bitsetSize));
    EXPECT_FALSE(rdb::metaShadow::ShadowOverride::deserialize(raw).has_value());
  }
}

TEST_F(ShadowUsageFixture, load_uszkodzonego_cienia_zwraca_blad_io) {
  { rdb::metaShadow(descriptor, file).appendOverride(1, allNull); }
  {
    rdb::metaShadow shadow(descriptor, file);  // kontrola dodatnia
    shadow.load();
    EXPECT_FALSE(shadow.initializationError().has_value());
    EXPECT_EQ(shadow.lookup(1), allNull);
  }
  {
    std::fstream f(shadowFile, std::ios::in | std::ios::out | std::ios::binary);
    const size_t corrupt = SIZE_MAX;
    f.seekp(static_cast<std::streamoff>(kBitsetSizeOffset));
    f.write(reinterpret_cast<const char *>(&corrupt), sizeof(corrupt));
  }
  const auto readBytes = [&] {
    std::ifstream input(shadowFile, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  const std::string before = readBytes();
  {
    rdb::metaShadow shadow(descriptor, file);
    shadow.load();
    ASSERT_TRUE(shadow.initializationError().has_value());
    EXPECT_EQ(shadow.initializationError()->code(), rdb::Errc::IO);
    EXPECT_EQ(shadow.initializationError()->err(), EIO);
    EXPECT_TRUE(shadow.initializationError()->message().contains(shadowFile));
  }
  EXPECT_EQ(readBytes(), before) << "odmowa nie moze przepisac uszkodzonego cienia";
}

// ---------------------------------------------------------------------------
// Nadpisanie urwane w polowie (#700): nastepne maja lezec na granicach wpisow, takze gdy resztke zastano przy
// otwarciu. Wzorcem jest cien po tych samych nadpisaniach na dysku z wolnym miejscem.
// ---------------------------------------------------------------------------
TEST_F(ShadowUsageFixture, urwane_nadpisanie_nie_przesuwa_nastepnych) {
  // covers: metashadow.meta-shadow.8~1
  const size_t entry   = rdb::metaShadow::ShadowOverride{.recordIndex = 1, .nullBitset = allNull}.serialize().size();
  const auto readBytes = [&] {
    std::ifstream input(shadowFile, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  const auto record = [&](const ssize_t room, const bool reopen) {
    std::filesystem::remove(shadowFile);
    {
      rdb::metaShadow shadow(descriptor, file);
      shadow.appendOverride(0, allNull);
      g_disk_room = room;
      shadow.appendOverride(1, allNull);
      g_disk_room = -1;
      if (!reopen) shadow.appendOverride(2, allPresent);
    }
    if (reopen) {
      rdb::metaShadow shadow(descriptor, file);
      shadow.load();
      shadow.appendOverride(2, allPresent);
    }
    return readBytes();
  };
  const std::string complete = record(-1, false);
  ASSERT_EQ(complete.size(), 3 * entry);
  for (size_t room = 0; room < entry; ++room) {
    SCOPED_TRACE(room);
    EXPECT_EQ(record(static_cast<ssize_t>(room), false), complete) << "ta sama sesja uzupelnia brakujacy wpis";
    const std::string withoutLost = complete.substr(0, entry) + complete.substr(2 * entry);
    EXPECT_EQ(record(static_cast<ssize_t>(room), true), withoutLost) << "resztka zastana przy otwarciu znika";
  }
}

/// @brief Ścieżka pliku cienia jest zgodna z konwencją używaną przez storageShadow::metaShadowFilePath().
TEST(MetaShadowStaticTest, shadowFilePathFor_dopisuje_sufiks) {
  EXPECT_EQ(rdb::metaShadow::shadowFilePathFor("foo.meta"), "foo.meta.shadow");
  EXPECT_EQ(rdb::metaShadow::shadowFilePathFor(""), "");
}

TEST(MetaShadowStaticTest, cien_archiwum_nosi_nazwe_nadana_przez_rotacje) {
  // covers: metashadow.meta-shadow.6~2
  EXPECT_EQ(rdb::metaShadow::shadowFilePathFor("foo.meta.old12"), "foo.meta.shadow.old12");
  EXPECT_EQ(rdb::metaShadow::shadowFilePathFor("foo.old1.meta"), "foo.old1.meta.shadow");
}
