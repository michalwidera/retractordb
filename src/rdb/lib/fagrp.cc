#include "rdb/fagrp.hpp"

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <ranges>
#include <string_view>
#include <system_error>
#include <utility>

namespace rdb {

namespace {

constexpr int kDecimalBase              = 10;
constexpr size_t kDefaultSegmentReserve = 8;

auto parseSegmentIndex(const std::string &candidate, const std::string &baseName) -> std::optional<size_t> {
  const std::string prefix = baseName + "_segment_";
  if (!candidate.starts_with(prefix)) return std::nullopt;

  const std::string suffix = candidate.substr(prefix.size());
  if (suffix.empty()) return std::nullopt;
  if (!std::ranges::all_of(suffix, ::isdigit)) return std::nullopt;

  return static_cast<size_t>(std::strtoull(suffix.c_str(), nullptr, kDecimalBase));
}

}  // namespace

std::ifstream::pos_type filesize(const std::string &filename) {
  std::ifstream in(filename, std::ifstream::ate | std::ifstream::binary);
  return in.tellg();
}

// fagrp.hpp -> typedef std::pair<segments_t, capacity_t> retention_t;
template <typename T>
groupFile<T>::groupFile(const std::string_view fileName,  //
                        const Descriptor &descriptor,     //
                        const retention_t &retention,     //
                        int percounter,                   //
                        const bool followFinalLink,       //
                        const int archive)                //
    : filename_(std::string(fileName)),
      descriptor_(descriptor),
      recordSize_(static_cast<ssize_t>(descriptor.getSizeInBytes())),
      retention_(retention),
      percounter_(percounter),
      archive_(archive),
      followFinalLink_(followFinalLink && retention.noRetention()) {
  writeCount_      = 0;
  currentFilename_ = filename_ + "_segment_" + std::to_string(currentSegment_);

  if (retention.noRetention()) {
    vec_.push_back(std::make_unique<T>(filename_, descriptor_, percounter_, followFinalLink_, archive_));
    initializationError_ = vec_.back()->initializationError();
    initializationErrno_ = vec_.back()->initializationErrno();
  } else {
    std::vector<size_t> existingSegments;
    existingSegments.reserve(retention_.segments == 0 ? kDefaultSegmentReserve : retention_.segments);

    const std::filesystem::path groupPath(filename_);
    const auto directory = groupPath.has_parent_path() ? groupPath.parent_path() : std::filesystem::path(".");
    const auto groupName = groupPath.filename().string();
    std::error_code listError;
    if (!listError) {
      for (std::filesystem::directory_iterator it(directory, listError), end; !listError && it != end; it.increment(listError)) {
        auto filenameEx = it->path().filename().string();
        if (archive_ >= 0) {
          auto archived = parseArchiveName(filenameEx);
          if (!archived || archived->number != archive_) continue;
          filenameEx = std::move(archived->file);
        }
        if (const auto segIdx = parseSegmentIndex(filenameEx, groupName); segIdx.has_value()) {
          existingSegments.push_back(*segIdx);
        }
      }
    }
    if (listError) {
      initializationErrno_ = listError.value();
      initializationError_ =
          fmt::format("groupFile: cannot list segments of '{}' in '{}': {}", filename_, directory.string(), listError.message());
      return;
    }

    if (existingSegments.empty() && archive_ >= 0) {
      initializationErrno_ = ENOENT;
      initializationError_ = fmt::format("groupFile: no retention segments of archive '{}'", archiveName(filename_, archive_));
      return;
    }

    if (existingSegments.empty()) {
      // No existing segments found, start from 0 - only desc file may be found
      existingSegments.push_back(0);
    }

    std::ranges::sort(existingSegments);
    existingSegments.erase(std::ranges::unique(existingSegments).begin(), existingSegments.end());

    // Restore only a contiguous suffix ending at the latest segment. This guarantees
    // global-position mapping remains valid after restart even if older files are missing.
    auto firstContiguousIdx = existingSegments.size() - 1;
    while (firstContiguousIdx > 0) {
      if (existingSegments[firstContiguousIdx - 1] + 1 != existingSegments[firstContiguousIdx]) {
        break;
      }
      --firstContiguousIdx;
    }

    std::vector<size_t> restoredSegments(existingSegments.begin() + static_cast<std::ptrdiff_t>(firstContiguousIdx),
                                         existingSegments.end());

    if (retention_.segments != 0 && restoredSegments.size() > retention_.segments) {
      restoredSegments.erase(restoredSegments.begin(),
                             restoredSegments.begin() + (restoredSegments.size() - retention_.segments));
    }
    skippedSegments_.assign(existingSegments.begin(),
                            existingSegments.end() - static_cast<std::ptrdiff_t>(restoredSegments.size()));

    removedSegments_ = restoredSegments.front();
    for (const auto i : restoredSegments) {
      currentSegment_  = i;
      currentFilename_ = filename_ + "_segment_" + std::to_string(currentSegment_);
      vec_.push_back(std::make_unique<T>(currentFilename_, descriptor_, percounter_, followFinalLink_, archive_));
      if (!vec_.back()->initializationError().empty()) {
        initializationError_ = vec_.back()->initializationError();
        initializationErrno_ = vec_.back()->initializationErrno();
        for (auto &segment : vec_)
          segment->setRotationNumber(kLiveFile);
        break;
      }
      const auto segmentCount = vec_.back()->count();
      if (!segmentCount) {
        // Segment otwarty, ale jego rozmiaru nie da sie odczytac - ten sam status co nieudane
        // otwarcie: import planu odmawia, zamiast dopisywac od zgadywanej pozycji.
        initializationError_ = segmentCount.error().message();
        initializationErrno_ = segmentCount.error().err();
        for (auto &segment : vec_)
          segment->setRotationNumber(kLiveFile);
        break;
      }
      writeCount_ = *segmentCount;
    }
  }
}
template <typename T>
groupFile<T>::~groupFile() = default;

template <typename T>
auto groupFile<T>::name() -> std::string & {
  if (archive_ >= 0 && !vec_.empty()) return vec_.back()->name();
  if (retention_.noRetention()) {
    // pottenially consider change filename storage file here.
    return filename_;
  }
  return currentFilename_;
}

template <typename T>
void groupFile<T>::discard() {
  for (auto &v : vec_) {
    v->discard();
  }
  // Pominiety segment jest otwierany tylko po to, zeby usunac go razem z cieniem. Zostawiony bylby po tej grupie
  // najnowszym segmentem nastepnej: wracalyby z nim stare rekordy, a nowe bylyby niewidoczne (#707).
  for (const auto i : skippedSegments_) {
    T(filename_ + "_segment_" + std::to_string(i), descriptor_, percounter_, followFinalLink_, archive_).discard();
  }
  skippedSegments_.clear();
}

template <typename T>
std::vector<std::string> groupFile<T>::rotatedFiles() const {
  std::vector<std::string> files;
  for (const auto &segment : vec_)
    std::ranges::move(segment->rotatedFiles(), std::back_inserter(files));
  return files;
}

template <typename T>
void groupFile<T>::setRotationNumber(const int number) {
  if (percounter_ >= 0) percounter_ = number;
  for (auto &segment : vec_)
    segment->setRotationNumber(number);
}

template <typename T>
ssize_t groupFile<T>::purge() {
  // discard(), a nie purge segmentu: pliki grupy znikaja razem z segmentami i nie sa archiwum
  // do rotacji. Purge segmentu tylko oproznia plik, wiec destruktor zrobilby z niego .old<N>.
  discard();
  vec_.clear();

  // Reset state
  writeCount_      = 0;
  currentSegment_  = 0;
  removedSegments_ = 0;
  currentFilename_ = filename_ + "_segment_" + std::to_string(currentSegment_);
  vec_.push_back(std::make_unique<T>(name(), descriptor_, percounter_, followFinalLink_));
  // Status z konstruktora obsluguje tylko import planu. Tu, w pracy ciaglej, segment bez pliku
  // zapisywalby w ciemno, wiec purge konczy sie bledem nosnika (EIO, a powod z nazwa pliku idzie
  // do logu) - storage::purge zamienia go na Errc::IO, a demon zatrzymuje sie na nim w executorsm::run.
  if (const auto &err = vec_.back()->initializationError(); !err.empty()) {
    SPDLOG_ERROR("groupFile::purge: {}", err);
    return EIO;
  }

  SPDLOG_DEBUG("Purged all segments and reset group state.");
  RDB_ASSERT(vec_.size() == 1, "fagrp::purge: expected exactly one segment after purge");
  const auto remaining = vec_[0]->count();
  if (!remaining) {
    SPDLOG_ERROR("groupFile::purge: {}", remaining.error().message());
    return EIO;
  }
  RDB_ASSERT(*remaining == 0, "fagrp::purge: segment is not empty after purge");

  return EXIT_SUCCESS;
}

template <typename T>
ssize_t groupFile<T>::write(const uint8_t *ptrData, const std::vector<bool> &nullBitset, const size_t position) {
  if (recordSize_ == 0) return EINVAL;  // akcesor na deskryptorze zerowej szerokosci - poza kontraktem
  if (archive_ >= 0) return EROFS;      // przed purge(), ktory usuwa pliki segmentow

  if (ptrData == nullptr && position == 0) {
    return purge();
  }

  if (retention_.noRetention()) return static_cast<FileInterface *>(vec_[0].get())->write(ptrData, nullBitset, position);

  // Pojemnosc zero odrzuca juz parser deskryptora (RETENTION n 0); tu - jak wyzej - poza kontraktem.
  if (retention_.capacity == 0) return EINVAL;

  if (position == std::numeric_limits<size_t>::max()) {
    if (writeCount_ >= retention_.capacity) {
      currentSegment_++;
      currentFilename_ = filename_ + "_segment_" + std::to_string(currentSegment_);
      SPDLOG_DEBUG("Rotating segments: currentSegment={}", currentSegment_);
      vec_.push_back(std::make_unique<T>(name(), descriptor_, percounter_, followFinalLink_));
      // Uzasadnienie przy purge().
      if (const auto &err = vec_.back()->initializationError(); !err.empty()) {
        SPDLOG_ERROR("groupFile::write: {}", err);
        return EIO;
      }
      writeCount_ = 0;
      if (retention_.segments != 0 && vec_.size() > retention_.segments) {
        SPDLOG_DEBUG("Removing oldest segment: {}", vec_.front()->name());
        vec_.front()->discard();  // usuwa takze cien; bez rotacji - uzasadnienie przy discard()
        vec_.erase(vec_.begin());
        removedSegments_++;
        RDB_ASSERT(!vec_.empty(), "groupFile::write: no segments remain after removing oldest");
      }
    }
    const auto rc =
        static_cast<FileInterface *>(vec_[currentSegment_ - removedSegments_].get())->write(ptrData, nullBitset, position);
    if (rc == EXIT_SUCCESS) {
      writeCount_++;
    }
    return rc;
  }

  // position to przesunięcie w bajtach, capacity liczy rekordy
  const auto recordIndex = position / recordSize_;
  auto segmentIndex      = recordIndex / retention_.capacity;
  auto positionInSegment = (recordIndex % retention_.capacity) * recordSize_;

  if (segmentIndex < removedSegments_) return ERANGE;

  const auto localSegmentIndex = segmentIndex - removedSegments_;
  if (localSegmentIndex >= vec_.size()) return ERANGE;

  return static_cast<FileInterface *>(vec_[localSegmentIndex].get())->write(ptrData, nullBitset, positionInSegment);
}

template <typename T>
ssize_t groupFile<T>::read(uint8_t *ptrData, std::vector<bool> &nullBitset, const size_t position) {
  if (recordSize_ == 0) return EINVAL;  // uzasadnienie w write()
  if (retention_.noRetention()) return static_cast<FileInterface *>(vec_[0].get())->read(ptrData, nullBitset, position);

  if (retention_.capacity == 0) return EINVAL;  // uzasadnienie w write()

  // position to przesunięcie w bajtach, capacity liczy rekordy
  const auto recordIndex = position / recordSize_;
  auto segmentIndex      = recordIndex / retention_.capacity;
  auto positionInSegment = (recordIndex % retention_.capacity) * recordSize_;

  if (segmentIndex < removedSegments_) return ERANGE;

  const auto localSegmentIndex = segmentIndex - removedSegments_;
  if (localSegmentIndex >= vec_.size()) return ERANGE;

  return static_cast<FileInterface *>(vec_[localSegmentIndex].get())->read(ptrData, nullBitset, positionInSegment);
}

template <typename T>
Result<size_t> groupFile<T>::count() {
  size_t sumCount = 0;
  for (auto &v : vec_) {
    RDB_TRY_ASSIGN(const size_t segmentCount, v->count());
    sumCount += segmentCount;
  }
  return sumCount + (removedSegments_ * retention_.capacity);  // compensate for removed segments
}

// DEFINICJA instancjacji - na koncu pliku, bo tu i tylko tu widac CIALA wszystkich
// skladowych. To jest jedyne miejsce, w ktorym powstaja symbole groupFile<...>;
// naglowek niesie odpowiadajace `extern template` (patrz komentarz przy nim).
template class groupFile<posixBinaryFileWithShadow>;
template class groupFile<posixBinaryFile>;

}  // namespace rdb
