#include "rdb/entryTail.hpp"

#include <fcntl.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <utility>

#include <spdlog/spdlog.h>

#include "rdb/storageFile.hpp"

namespace rdb {

namespace {
// Porcja jednej proby: tyle wpisow serializuje najwyzej zapis, ktory zaraz odbije sie od pelnego dysku.
constexpr size_t kEntriesPerWrite = 256;
}  // namespace

EntryTail::EntryTail(std::vector<std::byte> header, const size_t entrySize)
    : header_(std::move(header)),
      entrySize_(entrySize) {}

void EntryTail::matches(const size_t entries, const bool torn) {
  intact_ = entries;
  state_  = torn ? State::TornOnOpen : State::InSync;
}

void EntryTail::fellBehind(const size_t intactEntries, const std::string &path) {
  if (state_ != State::Behind)
    SPDLOG_ERROR("'{}' misses its latest entry after a failed write: {} - the next write will complete it", path,
                 strerror(errno));
  changedFrom(intactEntries);
  state_ = State::Behind;
}

void EntryTail::catchUp(const std::string &path, const size_t total, const EntryBytes &entryBytes) {
  const auto endOf = [this](const size_t entries) { return static_cast<off_t>(header_.size() + (entries * entrySize_)); };

  // Bez pelnego wpisu nie ma czego zachowac, wiec plik powstaje od nowa: naglowek mogl zostac niepelny, a purge,
  // ktory nie zdolal otworzyc pliku, zostawil w nim stare wpisy.
  const StorageFd file(path, O_WRONLY | O_CREAT | (intact_ == 0 ? O_TRUNC : 0));
  const off_t size = file.isOpen() ? file.size() : -1;
  if (size < 0) {
    fellBehind(intact_, path);
    return;
  }
  if (size < endOf(intact_) && intact_ > 0) {  // plik usunieto albo obcieto poza silnikiem - zapis w calosci
    intact_ = 0;
    catchUp(path, total, entryBytes);
    return;
  }
  if (intact_ == 0 && !file.writeAt(header_, 0)) {
    fellBehind(0, path);
    return;
  }

  while (intact_ < total) {
    const size_t next = std::min(total, intact_ + kEntriesPerWrite);
    std::vector<std::byte> content;
    content.reserve((next - intact_) * entrySize_);
    for (size_t index = intact_; index < next; ++index)
      std::ranges::copy(entryBytes(index), std::back_inserter(content));
    if (!file.writeAt(content, endOf(intact_))) {
      fellBehind(intact_, path);
      return;
    }
    intact_ = next;
  }
  // Resztka krotsza od wpisu znika pod pierwszym dopisanym; dluzej siega tylko ta za nadpisanym ostatnim wpisem.
  if (size > endOf(total) && !file.resize(endOf(total))) {
    fellBehind(intact_, path);
    return;
  }
  state_ = State::InSync;
}

void EntryTail::settle(const std::string &path, const size_t total, const EntryBytes &entryBytes) {
  if (state_ == State::Behind) catchUp(path, total, entryBytes);
}

}  // namespace rdb
