// Kolejka rekordow podawanych przez proces gospodarza (rdb::hostQueueRO, #718).
//
// Klasa kompiluje sie w kazdym buildzie; RDB_HOST_INPUT wybiera tylko, czy silnik jej uzywa.
// Ten plik nie zalezy wiec od opcji.

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "rdb/descriptor.hpp"
#include "rdb/facchost.hpp"
#include "rdbResult.hpp"

// ctest -R '^ut_facchost' -V

namespace {

rdb::Descriptor integerRecord() { return {rdb::Descriptor("a", sizeof(int), 1, rdb::INTEGER)}; }

/// Uklad z deklaracji planu: pola danych, a za nimi REF i TYPE, ktore bajtow w rekordzie nie maja.
rdb::Descriptor mixedRecord() {
  return rdb::Descriptor{{"b", 1, 1, rdb::BYTE},   {"v", 4, 3, rdb::INTEGER}, {"s", 1, 5, rdb::STRING},
                         {"d", 8, 1, rdb::DOUBLE}, {"path", 0, 0, rdb::REF},  {"HOST", 0, 0, rdb::TYPE}};
}
constexpr std::size_t kMixedBytes  = 1 + 12 + 5 + 8;
constexpr std::size_t kMixedFields = 4;

std::vector<std::uint8_t> bytesOf(const std::vector<int> &values) {
  std::vector<std::uint8_t> bytes(values.size() * sizeof(int));
  if (!values.empty()) std::memcpy(bytes.data(), values.data(), bytes.size());
  return bytes;
}

struct Record {
  std::vector<std::uint8_t> bytes;
  std::vector<bool> nulls;
  ssize_t status;
};

/// Bufor wypelniony smieciami: read() ma nadpisac caly rekord.
Record readRecord(rdb::hostQueueRO &queue, const std::size_t size, const std::size_t position = 0) {
  Record record{.bytes = std::vector<std::uint8_t>(size, 0xA5), .nulls = {}, .status = -1};
  record.status = queue.read(record.bytes.data(), record.nulls, position);
  return record;
}

int readInteger(rdb::hostQueueRO &queue) {
  const auto record = readRecord(queue, sizeof(int));
  EXPECT_EQ(record.status, 0);
  EXPECT_EQ(record.nulls, std::vector<bool>{false});
  int value = 0;
  std::memcpy(&value, record.bytes.data(), sizeof(value));
  return value;
}

}  // namespace

TEST(hostQueue, records_come_back_in_order_and_the_end_needs_close) {
  // covers: facchost.host-queue-ro.1~1, facchost.host-queue-ro.7~1, facchost.host-queue-ro.8~1
  rdb::hostQueueRO queue("plan_path", integerRecord());
  EXPECT_EQ(queue.name(), "plan_path");
  ASSERT_RDB_OK(queue.append(bytesOf({1, 2, 3})));
  EXPECT_EQ(readInteger(queue), 1);
  ASSERT_RDB_OK(queue.append(bytesOf({4})));
  ASSERT_RDB_OK(queue.append({}));
  EXPECT_EQ(queue.pendingRecords(), 3U);
  EXPECT_EQ(readInteger(queue), 2);
  EXPECT_EQ(readInteger(queue), 3);
  queue.close();
  EXPECT_FALSE(queue.exhausted()) << "rekord w kolejce zamknietej nadal czeka na odczyt";
  EXPECT_EQ(readInteger(queue), 4);
  EXPECT_TRUE(queue.exhausted());
  EXPECT_EQ(rdbtest::ok(queue.count()), 4U);
}

TEST(hostQueue, an_open_empty_queue_is_not_exhausted_and_reads_as_all_null) {
  // covers: facchost.host-queue-ro.6~1, facchost.host-queue-ro.7~1, facchost.host-queue-ro.8~1
  rdb::hostQueueRO queue("q", mixedRecord());
  const std::vector<std::uint8_t> zeros(kMixedBytes, 0);
  const std::vector<bool> allNull(mixedRecord().size(), true);
  EXPECT_FALSE(queue.exhausted());

  const auto missing = readRecord(queue, kMixedBytes);
  EXPECT_EQ(missing.status, 0);
  EXPECT_EQ(missing.bytes, zeros);
  EXPECT_EQ(missing.nulls, allNull);

  // Pozycja spoza kontraktu zrodla sekwencyjnego nie zjada rekordu.
  ASSERT_RDB_OK(queue.append(std::vector<std::uint8_t>(kMixedBytes, 7)));
  const auto misplaced = readRecord(queue, kMixedBytes, 1);
  EXPECT_EQ(misplaced.status, EINVAL);
  EXPECT_EQ(misplaced.bytes, zeros);
  EXPECT_EQ(misplaced.nulls, allNull);
  EXPECT_EQ(queue.pendingRecords(), 1U);
  EXPECT_EQ(readRecord(queue, kMixedBytes).bytes, std::vector<std::uint8_t>(kMixedBytes, 7));
  EXPECT_EQ(rdbtest::ok(queue.count()), 3U);
}

TEST(hostQueue, null_mask_covers_whole_fields_and_clears_their_bytes) {
  // covers: facchost.host-queue-ro.2~1
  rdb::hostQueueRO queue("q", mixedRecord());
  const std::vector<std::uint8_t> records(2 * kMixedBytes, 0xFF);
  // Rekord 0: tablica v i napis s; rekord 1: b i d. Kazda wartosc rozna od zera znaczy NULL.
  ASSERT_RDB_OK(queue.append(records, std::vector<std::uint8_t>{0, 1, 255, 0, 1, 0, 0, 2}));

  const auto first = readRecord(queue, kMixedBytes);
  EXPECT_EQ(first.nulls, (std::vector<bool>{false, true, true, false, false, false}));
  std::vector<std::uint8_t> expected(kMixedBytes, 0xFF);
  std::fill_n(expected.begin() + 1, 12 + 5, std::uint8_t{0});
  EXPECT_EQ(first.bytes, expected);

  const auto second = readRecord(queue, kMixedBytes);
  EXPECT_EQ(second.nulls, (std::vector<bool>{true, false, false, true, false, false}));
  expected.assign(kMixedBytes, 0xFF);
  expected.front() = 0;
  std::fill_n(expected.end() - 8, 8, std::uint8_t{0});
  EXPECT_EQ(second.bytes, expected);

  // Slot po rekordzie z maska jest uzywany ponownie: stare bity nie moga przejsc na nowy rekord.
  for (int i = 0; i < 4; ++i) {
    ASSERT_RDB_OK(queue.append(std::vector<std::uint8_t>(kMixedBytes, 9)));
    EXPECT_EQ(readRecord(queue, kMixedBytes).nulls, std::vector<bool>(mixedRecord().size(), false));
  }
}

// Maska ma wiecej niz osiem pol, wiec bity zajmuja wiecej niz jeden bajt.
TEST(hostQueue, null_mask_of_a_wide_record) {
  // covers: facchost.host-queue-ro.2~1
  constexpr std::size_t kFields = 19;
  rdb::Descriptor wide;
  for (std::size_t i = 0; i < kFields; ++i)
    wide += rdb::Descriptor("f" + std::to_string(i), 1, 1, rdb::BYTE);
  rdb::hostQueueRO queue("q", wide);
  std::vector<std::uint8_t> mask(kFields, 0);
  std::vector<bool> expected(kFields, false);
  for (const std::size_t field : {0, 7, 8, 15, 18}) {
    mask[field]     = 1;
    expected[field] = true;
  }
  ASSERT_RDB_OK(queue.append(std::vector<std::uint8_t>(kFields, 1), mask));
  EXPECT_EQ(readRecord(queue, kFields).nulls, expected);
}

TEST(hostQueue, refused_block_leaves_the_queue_unchanged) {
  // covers: facchost.host-queue-ro.3~1, facchost.host-queue-ro.4~1
  rdb::hostQueueRO queue("q", mixedRecord());
  ASSERT_RDB_OK(queue.append(std::vector<std::uint8_t>(kMixedBytes, 1)));

  const std::vector<std::uint8_t> two(2 * kMixedBytes, 2);
  EXPECT_RDB_ERROR(queue.append(std::span(two).first(two.size() - 1)), rdb::Errc::Config, "whole number of 26-byte records");
  EXPECT_RDB_ERROR(queue.append(two, std::vector<std::uint8_t>(kMixedFields, 0)), rdb::Errc::Config, "NULL mask has 4 entries");
  EXPECT_RDB_ERROR(queue.append({}, std::vector<std::uint8_t>(kMixedFields, 0)), rdb::Errc::Config, "NULL mask");
  EXPECT_EQ(queue.pendingRecords(), 1U);

  queue.close();
  EXPECT_RDB_ERROR(queue.append(two), rdb::Errc::Config, "closed");
  EXPECT_RDB_ERROR(queue.append({}), rdb::Errc::Config, "closed");
  EXPECT_EQ(queue.pendingRecords(), 1U);
  EXPECT_EQ(readRecord(queue, kMixedBytes).bytes, std::vector<std::uint8_t>(kMixedBytes, 1));
}

TEST(hostQueue, limit_counts_null_bits_and_refuses_the_whole_block) {
  // covers: facchost.host-queue-ro.3~1, facchost.host-queue-ro.5~1
  rdb::hostQueueRO queue("q", integerRecord());
  // Rekord 4 B i bajt bitow NULL.
  EXPECT_EQ(queue.recordLimit(), rdb::hostQueueRO::kDefaultLimitBytes / 5);
  queue.setLimit(19);
  EXPECT_EQ(queue.recordLimit(), 3U);

  const auto tooMany = queue.append(bytesOf({1, 2, 3, 4}));
  ASSERT_RDB_ERROR(tooMany, rdb::Errc::Config, "4 records do not fit: 0 are waiting and the queue holds at most 3 (19 bytes)");
  EXPECT_EQ(tooMany.error().err(), ENOBUFS);
  EXPECT_EQ(queue.pendingRecords(), 0U);

  ASSERT_RDB_OK(queue.append(bytesOf({1, 2, 3})));
  EXPECT_RDB_ERROR(queue.append(bytesOf({4})), rdb::Errc::Config, "do not fit");
  EXPECT_EQ(readInteger(queue), 1);
  ASSERT_RDB_OK(queue.append(bytesOf({4})));

  // Limit ponizej tego, co juz czeka: nic nowego nie wchodzi, a przyjete rekordy zostaja.
  queue.setLimit(5);
  EXPECT_RDB_ERROR(queue.append(bytesOf({5})), rdb::Errc::Config, "do not fit");
  for (const int expected : {2, 3, 4})
    EXPECT_EQ(readInteger(queue), expected);
  ASSERT_RDB_OK(queue.append(bytesOf({5})));
  EXPECT_EQ(readInteger(queue), 5);
}

TEST(hostQueue, it_is_read_only) {
  // covers: facchost.host-queue-ro.9~1
  rdb::hostQueueRO queue("q", integerRecord());
  const auto record = bytesOf({1});
  EXPECT_EQ(queue.write(record.data(), {false}, 0), ENOTSUP);
  EXPECT_EQ(queue.write(nullptr, 0), ENOTSUP);
  EXPECT_EQ(queue.pendingRecords(), 0U);
}

// Pierscien zawija sie i rosnie w dowolnym miejscu; std::deque jest niezaleznym modelem kolejnosci.
TEST(hostQueue, random_interleaving_matches_a_plain_queue) {
  // covers: facchost.host-queue-ro.1~1, facchost.host-queue-ro.3~1
  for (unsigned seed = 1; seed <= 20; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    std::mt19937 random(seed);
    rdb::hostQueueRO queue("q", integerRecord());
    const std::size_t limit = 1 + (random() % 40);
    queue.setLimit(limit * 5);
    std::deque<int> model;
    int next = 0;
    for (int step = 0; step < 400; ++step) {
      if (random() % 3 == 0) {
        std::vector<int> block(random() % 12);
        for (auto &value : block)
          value = next++;
        const auto appended = queue.append(bytesOf(block));
        ASSERT_EQ(appended.has_value(), model.size() + block.size() <= limit);
        if (appended) model.insert(model.end(), block.begin(), block.end());
      } else if (!model.empty()) {
        ASSERT_EQ(readInteger(queue), model.front());
        model.pop_front();
      }
      ASSERT_EQ(queue.pendingRecords(), model.size());
    }
  }
}
