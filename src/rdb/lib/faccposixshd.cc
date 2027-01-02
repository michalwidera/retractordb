#include "rdb/faccposixshd.hpp"

#include <fcntl.h>
#include <spdlog/spdlog.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>

#include <fmt/format.h>

#include "rdb/storageFile.hpp"

namespace rdb {

namespace {
constexpr mode_t kDefaultFileMode = 0644;
}

/// @brief Wyszukuje rekord w pliku cienia na podstawie pozycji.
/// Shadow file przechowuje pary (size_t position, uint8_t data[recordSize_]).
/// Przeszukuje wpisy od końca - ostatni wpis z daną pozycją jest aktualny.
ssize_t posixBinaryFileWithShadow::shadowFind(uint8_t *ptrData, size_t position) const {
  struct stat stat_buf;
  if (fstat(fd_shadow, &stat_buf) != 0) return EXIT_FAILURE;

  const ssize_t entrySize  = static_cast<ssize_t>(sizeof(size_t)) + recordSize_;
  const ssize_t numEntries = stat_buf.st_size / entrySize;
  if (numEntries == 0) return EXIT_FAILURE;

  // Szukaj od końca - ostatni wpis z daną pozycją ma najnowsze dane
  for (ssize_t i = numEntries - 1; i >= 0; --i) {
    size_t storedPos;
    ssize_t rd = ::pread(fd_shadow, &storedPos, sizeof(size_t), static_cast<off_t>(i * entrySize));
    if (rd != sizeof(size_t)) continue;

    if (storedPos == position) {
      rd = ::pread(fd_shadow, ptrData, recordSize_, static_cast<off_t>(i * entrySize) + static_cast<off_t>(sizeof(size_t)));
      if (rd != recordSize_) return EXIT_FAILURE;
      return EXIT_SUCCESS;
    }
  }
  return EXIT_FAILURE;
}

posixBinaryFileWithShadow::posixBinaryFileWithShadow(const std::string_view fileName, const Descriptor &descriptor,
                                                     int percounter, const bool followFinalLink, const int archive)
    : filename_(storedName(std::string(fileName), archive)),
      shadowName_(storedName(std::string(fileName) + ".shadow", archive)),
      recordSize_(static_cast<ssize_t>(descriptor.getSizeInBytes())),
      percounter_(archive >= 0 ? -1 : percounter),
      archive_(archive) {
  // Uzasadnienie jak w posixBinaryFile: status zamiast asercji.
  if (recordSize_ == 0) {
    initializationError_ = "posixBinaryFileWithShadow: record size must be > 0 for '" + filename_ + "'";
    percounter_          = -1;
    return;
  }

  std::error_code fs_ec;
  const bool mainFileExisted = std::filesystem::exists(filename_, fs_ec);
  if (fs_ec) {
    SPDLOG_WARN("Failed to check if {} exists: {}", filename_, fs_ec.message());
  }

  fs_ec.clear();
  const bool shadowFileExisted = std::filesystem::exists(shadowName_, fs_ec);
  if (fs_ec) {
    SPDLOG_WARN("Failed to check if {} exists: {}", shadowName_, fs_ec.message());
  }

  const int flags = archive_ >= 0 ? O_RDONLY : O_RDWR | O_CREAT;
  fd              = openStorageFile(filename_, flags, kDefaultFileMode, followFinalLink);
  if (fd < 0) {
    const int openErrno  = errno;  // przed skladaniem napisu - uzasadnienie w faccposix.cc
    initializationError_ = "cannot open output file '" + filename_ + "': " + strerror(openErrno);
    initializationErrno_ = openErrno;
    percounter_          = -1;
    return;
  }

  fd_shadow = openStorageFile(shadowName_, flags, kDefaultFileMode);
  // Magazyn bez aktualizacji nie zostawia archiwum cienia: strumien DIRECT nie ma go nigdy.
  if (archive_ >= 0 && fd_shadow < 0 && errno == ENOENT) return;
  if (fd_shadow < 0) {
    const int openErrno  = errno;
    initializationError_ = "cannot open output file '" + shadowName_ + "': " + strerror(openErrno);
    initializationErrno_ = openErrno;
    percounter_          = -1;
    if (!mainFileExisted && archive_ < 0) std::filesystem::remove(filename_, fs_ec);
    return;
  }
  if (archive_ >= 0) return;  // archiwum zostaje, jakie jest: czytane sa tylko pelne rekordy i wpisy

  if (mainFileExisted) {
    const off_t mainSize = ::lseek(fd, 0, SEEK_END);
    if (mainSize < 0) {
      SPDLOG_ERROR("::lseek {} failed during state restore: {}", filename_, strerror(errno));
    } else {
      const off_t alignedMainSize = (mainSize / recordSize_) * recordSize_;
      if (alignedMainSize != mainSize) {
        SPDLOG_WARN("{} has {} trailing bytes; truncating to {} to restore consistent records", filename_,
                    mainSize - alignedMainSize, alignedMainSize);
        if (::ftruncate(fd, alignedMainSize) != 0) {
          SPDLOG_ERROR("::ftruncate {} to {} failed during state restore: {}", filename_, alignedMainSize, strerror(errno));
          writeBlocked_ = true;  // uzasadnienie w faccposix.cc
        }
      }
    }
  }

  if (shadowFileExisted) {
    const ssize_t entrySize = static_cast<ssize_t>(sizeof(size_t)) + recordSize_;
    const off_t shadowSize  = ::lseek(fd_shadow, 0, SEEK_END);
    if (shadowSize < 0) {
      SPDLOG_ERROR("::lseek shadow {} failed during state restore: {}", shadowName_, strerror(errno));
    } else {
      const off_t alignedShadowSize = (shadowSize / entrySize) * entrySize;
      if (alignedShadowSize != shadowSize) {
        SPDLOG_WARN("{} has {} trailing bytes; truncating to {} to restore consistent shadow entries", shadowName_,
                    shadowSize - alignedShadowSize, alignedShadowSize);
        if (::ftruncate(fd_shadow, alignedShadowSize) != 0) {
          SPDLOG_ERROR("::ftruncate shadow {} to {} failed during state restore: {}", shadowName_, alignedShadowSize,
                       strerror(errno));
          writeBlocked_ = true;
        }
      }
    }
  }
}

posixBinaryFileWithShadow::~posixBinaryFileWithShadow() {
  if (fd_shadow >= 0) {
    if (archive_ < 0 && ::fsync(fd_shadow) != 0) {
      SPDLOG_ERROR("::fsync shadow {} failed before close: {}", shadowName_, strerror(errno));
    }
    if (::close(fd_shadow) != 0) {
      SPDLOG_ERROR("::close shadow {} failed: {}", shadowName_, strerror(errno));
    }
    fd_shadow = -1;
  }

  if (fd >= 0) {
    if (archive_ < 0 && ::fsync(fd) != 0) {
      SPDLOG_ERROR("::fsync {} failed before close: {}", filename_, strerror(errno));
    }
    if (::close(fd) != 0) {
      SPDLOG_ERROR("::close {} failed: {}", filename_, strerror(errno));
    }
    fd = -1;
  }

  if (percounter_ >= 0) {
    for (const auto &file : {filename_, shadowName_}) {
      const std::string rotated_filename = file + ".old" + std::to_string(percounter_);
      (void)rotateStorageFile(file, rotated_filename);
    }
  }
}

// Plik porzucony celowo nie jest archiwum i nie wymaga fsync() - uzasadnienie przy posixBinaryFile::discard.
void posixBinaryFileWithShadow::discard() {
  if (fd_shadow >= 0 && ::close(fd_shadow) != 0) SPDLOG_ERROR("::close shadow {} failed: {}", shadowName_, strerror(errno));
  if (fd >= 0 && ::close(fd) != 0) SPDLOG_ERROR("::close {} failed: {}", filename_, strerror(errno));
  fd_shadow = -1;
  fd        = -1;
  std::error_code ec;  // uzasadnienie przy posixBinaryFile::discard
  std::filesystem::remove(filename_, ec);
  std::filesystem::remove(shadowName_, ec);
  percounter_ = -1;
}

std::vector<std::string> posixBinaryFileWithShadow::rotatedFiles() const {
  if (percounter_ < 0) return {};
  return {filename_, shadowName_};
}

void posixBinaryFileWithShadow::setRotationNumber(const int number) {
  if (percounter_ >= 0) percounter_ = number;
}

auto posixBinaryFileWithShadow::name() -> std::string & { return filename_; }

// Uzasadnienie przy posixBinaryFile::undoAppend. Tu oba pliki tylko rosna: glowny o rekord, cien o wpis.
ssize_t posixBinaryFileWithShadow::undoAppend(const int file, const off_t length, const ssize_t error) {
  if (!restoreStorageLength(file, length, file == fd ? filename_ : shadowName_)) writeBlocked_ = true;
  return error;
}

ssize_t posixBinaryFileWithShadow::write(const uint8_t *ptrData, const std::vector<bool> & /*nullBitset*/,
                                         const size_t position) {
  if (archive_ >= 0 && fd >= 0) return EROFS;
  if (fd < 0 || fd_shadow < 0) return EBADF;

  if (ptrData == nullptr && position == 0) {
    // Purge oproznia oba pliki W MIEJSCU - uzasadnienie przy posixBinaryFile::write. Tu
    // dodatkowo stary wpis cienia przeslanial po purge nowy rekord na tej samej pozycji.
    if (::ftruncate(fd, 0) != 0) return errno;
    if (::ftruncate(fd_shadow, 0) != 0) return errno;
    writeBlocked_ = false;  // puste pliki nie maja urwanego wpisu
    return EXIT_SUCCESS;
  }
  if (writeBlocked_) {
    SPDLOG_ERROR("write to {} refused: a torn record is left at the end of the file or its shadow", filename_);
    return EIO;
  }

  if (position == std::numeric_limits<size_t>::max()) {
    // Append → zapis do głównego pliku
    auto result = ::lseek(fd, 0, SEEK_END);
    if (result == -1) return errno;

    ssize_t sizesh(recordSize_);
    const uint8_t *ptr       = ptrData;
    constexpr int maxRetries = 5;
    int retries              = 0;
    while (sizesh > 0) {
      ssize_t write_result = ::write(fd, ptr, sizesh);
      if (write_result == 0) {
        SPDLOG_ERROR("::write {} made no progress", filename_);
        return undoAppend(fd, result, EIO);
      }
      if (write_result > 0) {
        retries = 0;
        ptr += write_result;
        sizesh -= write_result;
        continue;
      }
      if (errno != EINTR) {
        const int error = errno;
        SPDLOG_ERROR("::write {} failed: {}", filename_, strerror(error));
        return undoAppend(fd, result, error);
      }
      if (++retries > maxRetries) {
        SPDLOG_ERROR("::write {} failed after {} EINTR retries", filename_, maxRetries);
        return undoAppend(fd, result, EINTR);
      }
    }
    return EXIT_SUCCESS;
  }

  // Update → zapis do pliku cienia jako para (position, data)
  auto result = ::lseek(fd_shadow, 0, SEEK_END);
  if (result == -1) return errno;

  // Zapisz pozycję
  ssize_t wr = ::write(fd_shadow, &position, sizeof(size_t));
  if (wr != sizeof(size_t)) {
    const int error = wr < 0 ? errno : EIO;
    SPDLOG_ERROR("::write shadow position {} failed: {}", shadowName_, strerror(error));
    return undoAppend(fd_shadow, result, error);
  }

  // Zapisz dane
  ssize_t sizesh(recordSize_);
  const uint8_t *ptr       = ptrData;
  constexpr int maxRetries = 5;
  int retries              = 0;
  while (sizesh > 0) {
    ssize_t write_result = ::write(fd_shadow, ptr, sizesh);
    if (write_result == 0) {
      SPDLOG_ERROR("::write shadow {} made no progress", shadowName_);
      return undoAppend(fd_shadow, result, EIO);
    }
    if (write_result > 0) {
      retries = 0;
      ptr += write_result;
      sizesh -= write_result;
      continue;
    }
    if (errno != EINTR) {
      const int error = errno;
      SPDLOG_ERROR("::write shadow {} failed: {}", shadowName_, strerror(error));
      return undoAppend(fd_shadow, result, error);
    }
    if (++retries > maxRetries) {
      SPDLOG_ERROR("::write shadow {} failed after {} EINTR retries", shadowName_, maxRetries);
      return undoAppend(fd_shadow, result, EINTR);
    }
  }
  return EXIT_SUCCESS;
}

ssize_t posixBinaryFileWithShadow::read(uint8_t *ptrData, std::vector<bool> &nullBitset, const size_t position) {
  nullBitset.clear();
  if (fd < 0 || (fd_shadow < 0 && archive_ < 0)) return EBADF;

  // Najpierw szukaj w pliku cienia
  if (fd_shadow >= 0 && shadowFind(ptrData, position) == EXIT_SUCCESS) return EXIT_SUCCESS;

  // Fallback - odczyt z głównego pliku
  constexpr int maxRetries = 5;
  for (int attempt = 0; attempt < maxRetries; ++attempt) {
    ssize_t read_size = ::pread(fd, ptrData, recordSize_, static_cast<off_t>(position));
    if (read_size == recordSize_) return EXIT_SUCCESS;
    if (read_size < 0) {
      if (errno == EINTR) continue;  // Retry
      const int error = errno;
      SPDLOG_ERROR("::pread {} failed: {}", filename_, strerror(error));
      return error;
    }
    SPDLOG_WARN("::pread {} partial read: {} of {} bytes at pos {}", filename_, read_size, recordSize_, position);
    return read_size == 0 ? ERANGE : EIO;  // uzasadnienie w posixBinaryFile::read
  }
  SPDLOG_ERROR("::pread {} failed after {} EINTR retries", filename_, maxRetries);
  return EINTR;
}

Result<size_t> posixBinaryFileWithShadow::count() {
  // Kontrakt identyczny jak w posixBinaryFile::count() - uzasadnienie tam.
  if (recordSize_ == 0) return fail(Errc::IO, initializationError_);
  struct stat stat_buf;
  if (stat(filename_.c_str(), &stat_buf) != 0) {
    if (errno == ENOENT) return 0;
    const int statErrno = errno;  // przed skladaniem komunikatu - alokacja moze ruszyc errno
    return fail(Errc::IO,
                fmt::format("posixBinaryFileWithShadow::count: ::stat '{}' failed: {}", filename_, strerror(statErrno)),
                statErrno);
  }
  return static_cast<size_t>(stat_buf.st_size / recordSize_);
}

ssize_t posixBinaryFileWithShadow::merge() {
  if (archive_ >= 0) return EROFS;
  struct stat shadow_stat;
  if (fstat(fd_shadow, &shadow_stat) != 0) {
    const int error = errno;
    SPDLOG_ERROR("::fstat shadow {} failed: {}", shadowName_, strerror(error));
    return error;
  }

  const ssize_t entrySize  = static_cast<ssize_t>(sizeof(size_t)) + recordSize_;
  const ssize_t numEntries = shadow_stat.st_size / entrySize;
  if (numEntries == 0) return EXIT_SUCCESS;

  std::vector<uint8_t> buffer(static_cast<std::size_t>(recordSize_));

  for (ssize_t i = 0; i < numEntries; ++i) {
    size_t storedPos;
    ssize_t rd = ::pread(fd_shadow, &storedPos, sizeof(size_t), static_cast<off_t>(i * entrySize));
    if (rd != sizeof(size_t)) continue;

    rd = ::pread(fd_shadow, buffer.data(), recordSize_, static_cast<off_t>(i * entrySize) + static_cast<off_t>(sizeof(size_t)));
    if (rd != recordSize_) continue;

    // Nadpisz rekord w głównym pliku
    ssize_t wr = ::pwrite(fd, buffer.data(), recordSize_, static_cast<off_t>(storedPos));
    if (wr != recordSize_) {
      const int error = wr < 0 ? errno : EIO;
      SPDLOG_ERROR("::pwrite {} failed at pos {}: {}", filename_, storedPos, strerror(error));
      return error;
    }
  }

  // Wyczyść plik cienia po udanym scaleniu
  auto result = ::ftruncate(fd_shadow, 0);
  if (result != 0) {
    const int error = errno;
    SPDLOG_ERROR("::ftruncate shadow {} failed: {}", shadowName_, strerror(error));
    return error;
  }
  return EXIT_SUCCESS;
}

}  // namespace rdb
