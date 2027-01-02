#include "rdb/facchost.hpp"

#include <algorithm>
#include <cstdlib>  // EXIT_SUCCESS
#include <cstring>  // memcpy, memset
#include <format>
#include <utility>

#include "rdb/bitsetCodec.hpp"
#include "rdb/storage.hpp"

namespace rdb {

hostQueueRO::hostQueueRO(const std::string_view fileName, const Descriptor &descriptor)
    : filename_(fileName),
      descriptorSize_(descriptor.size()),
      recordSize_(descriptor.getSizeInBytes()) {
  for (int flat = 0; flat < descriptor.flatElementCount(); ++flat) {
    const auto position = descriptor.flatIndexToDescriptorPosition(flat);
    if (!position || position->second != 0) continue;  // NULL dotyczy calego pola, takze tablicy
    const auto index = static_cast<std::size_t>(position->first);
    fields_.push_back({.index  = index,
                       .offset = static_cast<std::size_t>(descriptor.byteOffsetAtFlatIndex(flat)),
                       .size   = static_cast<std::size_t>(descriptor.fieldSize(descriptor[index]))});
  }
  slotSize_ = recordSize_ + packedByteCount(fields_.size());
}

void hostQueueRO::reserve(const std::size_t records) {
  if (records <= slots_) return;
  // Podwajanie do limitu: dopisywanie po jednym rekordzie nie kopiuje kolejki za kazdym razem.
  const std::size_t slots = std::max(records, std::min(slots_ * 2, recordLimit()));
  std::vector<uint8_t> grown(slots * slotSize_);
  for (std::size_t i = 0; i < pending_; ++i)
    std::memcpy(grown.data() + (i * slotSize_), slot(i), slotSize_);
  ring_  = std::move(grown);
  slots_ = slots;
  head_  = 0;
}

Result<> hostQueueRO::append(const std::span<const uint8_t> records, const std::span<const uint8_t> nulls) {
  if (closed_) return fail(Errc::Config, "the input is closed");
  if (recordSize_ == 0 || records.size() % recordSize_ != 0)
    return fail(Errc::Config, std::format("{} bytes are not a whole number of {}-byte records", records.size(), recordSize_));
  const std::size_t count = records.size() / recordSize_;
  if (!nulls.empty() && nulls.size() != count * fields_.size())
    return fail(Errc::Config, std::format("the NULL mask has {} entries, {} records of {} fields need {}", nulls.size(), count,
                                          fields_.size(), count * fields_.size()));
  // Bez sumy pending_ + count: setLimit() moze ustawic limit ponizej tego, co juz czeka.
  if (pending_ > recordLimit() || count > recordLimit() - pending_)
    return fail(Errc::Config,
                std::format("{} records do not fit: {} are waiting and the queue holds at most {} ({} bytes)", count, pending_,
                            recordLimit(), limitBytes_),
                ENOBUFS);

  reserve(pending_ + count);
  for (std::size_t i = 0; i < count; ++i) {
    uint8_t *const target = slot(pending_ + i);
    uint8_t *const bits   = target + recordSize_;
    std::memcpy(target, records.data() + (i * recordSize_), recordSize_);
    std::memset(bits, 0, slotSize_ - recordSize_);
    if (nulls.empty()) continue;
    for (std::size_t field = 0; field < fields_.size(); ++field) {
      if (nulls[(i * fields_.size()) + field] == 0) continue;
      bits[field / kBitsPerByte] |= static_cast<uint8_t>(1U << (field % kBitsPerByte));
      std::memset(target + fields_[field].offset, 0, fields_[field].size);
    }
  }
  pending_ += count;
  return {};
}

ssize_t hostQueueRO::read(uint8_t *ptrData, std::vector<bool> &nullBitset, const size_t position) {
  cnt_++;
  if (position != 0 || pending_ == 0) {
    std::memset(ptrData, 0, recordSize_);
    nullBitset.assign(descriptorSize_, true);
    return position != 0 ? EINVAL : EXIT_SUCCESS;
  }

  const uint8_t *const source = slot(0);
  const uint8_t *const bits   = source + recordSize_;
  std::memcpy(ptrData, source, recordSize_);
  nullBitset.assign(descriptorSize_, false);
  for (std::size_t field = 0; field < fields_.size(); ++field)
    if ((bits[field / kBitsPerByte] >> (field % kBitsPerByte) & 1U) != 0) nullBitset[fields_[field].index] = true;
  head_ = (head_ + 1) % slots_;
  --pending_;
  return EXIT_SUCCESS;
}

// Tutaj, nie w storage.cc: druga klasa FileInterface widoczna w tamtej jednostce zmienia dewirtualizacje
// accessor_->write() i read(), czyli kod zapisu w kazdym slocie.
hostQueueRO *storage::hostSource() const {
  return storageType_ == "HOST" ? dynamic_cast<hostQueueRO *>(accessor_.get()) : nullptr;
}

}  // namespace rdb
