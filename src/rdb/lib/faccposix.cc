#include "rdb/faccposix.hpp"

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

posixBinaryFile::posixBinaryFile(const std::string_view fileName,  //
                                 const Descriptor &descriptor,     //
                                 int percounter,                   //
                                 const bool followFinalLink,       //
                                 const int archive)                //
    : filename_(storedName(std::string(fileName), archive)),
      recordSize_(static_cast<ssize_t>(descriptor.getSizeInBytes())),
      percounter_(archive >= 0 ? -1 : percounter),
      archive_(archive) {
  // Deskryptor zerowej szerokosci odrzuca storage::attachDescriptor (Errc::Config) - akcesor
  // zbudowany wprost dostaje ten sam status co przy nieudanym otwarciu, zamiast asercji.
  if (recordSize_ == 0) {
    initializationError_ = "posixBinaryFile: record size must be > 0 for '" + filename_ + "'";
    percounter_          = -1;
    return;
  }

  std::error_code fs_ec;
  const bool fileExisted = std::filesystem::exists(filename_, fs_ec);
  if (fs_ec) {
    SPDLOG_WARN("Failed to check if {} exists: {}", filename_, fs_ec.message());
  }

  fd = openStorageFile(filename_, archive_ >= 0 ? O_RDONLY : O_RDWR | O_CREAT, kDefaultFileMode, followFinalLink);
  if (fd < 0) {
    const int openErrno  = errno;  // przed skladaniem napisu - alokacja moze ruszyc errno
    initializationError_ = "cannot open output file '" + filename_ + "': " + strerror(openErrno);
    initializationErrno_ = openErrno;
    percounter_          = -1;
    return;
  }

  if (fileExisted && archive_ < 0) {
    const off_t fileSize = ::lseek(fd, 0, SEEK_END);
    if (fileSize < 0) {
      SPDLOG_ERROR("::lseek {} failed during state restore: {}", filename_, strerror(errno));
    } else {
      const off_t alignedSize = (fileSize / recordSize_) * recordSize_;
      if (alignedSize != fileSize) {
        SPDLOG_WARN("{} has {} trailing bytes; truncating to {} to restore consistent records", filename_,
                    fileSize - alignedSize, alignedSize);
        if (::ftruncate(fd, alignedSize) != 0) {
          SPDLOG_ERROR("::ftruncate {} to {} failed during state restore: {}", filename_, alignedSize, strerror(errno));
          writeBlocked_ = true;  // dopisane rekordy lezalyby przesuniete o te reszte
        }
      }
    }
  }
}

posixBinaryFile::~posixBinaryFile() {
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
    std::string rotated_filename = filename_ + ".old" + std::to_string(percounter_);
    (void)rotateStorageFile(filename_, rotated_filename);
  }
}

// Plik usuniety celowo nie jest archiwum. Bez wylaczenia rotacji destruktor probowal
// przemianowac nieistniejacy plik i logowal falszywe "Failed to rotate" - przy kazdym
// segmencie groupFile usunietym przez retencje albo purge.
// Deskryptor zamyka sie tu, bez fsync(): danych skasowanego pliku nikt nie przeczyta, a jedno
// wywolanie to 4-5 ms w watku liczacym slot przy kazdej zmianie segmentu (#707).
void posixBinaryFile::discard() {
  if (fd >= 0 && ::close(fd) != 0) SPDLOG_ERROR("::close {} failed: {}", filename_, strerror(errno));
  fd = -1;
  std::error_code ec;  // brak pliku nie jest bledem porzucenia - stad przeciazenie bez rzutu
  std::filesystem::remove(filename_, ec);
  percounter_ = -1;
}

std::vector<std::string> posixBinaryFile::rotatedFiles() const {
  if (percounter_ < 0) return {};
  return {filename_};
}

void posixBinaryFile::setRotationNumber(const int number) {
  if (percounter_ >= 0) percounter_ = number;
}

auto posixBinaryFile::name() -> std::string & { return filename_; }

Result<size_t> posixBinaryFile::count() {
  if (recordSize_ == 0) return fail(Errc::IO, initializationError_);
  // Pojedynczy stat(). ENOENT to zwykly brak pliku przed pierwszym zapisem; stad 0 rekordow.
  // purge oproznia istniejacy plik w miejscu. Kazdy inny blad wraca jako Errc::IO, bo cicha
  // wartosc jest tu grozniejsza od zatrzymania: 0 znaczy "magazyn pusty", wiec
  // storage::write zaczyna dopisywac od indeksu 0 po istniejacych danych.
  struct stat stat_buf;
  if (stat(filename_.c_str(), &stat_buf) != 0) {
    if (errno == ENOENT) return 0;
    const int statErrno = errno;  // przed skladaniem komunikatu - alokacja moze ruszyc errno
    return fail(Errc::IO, fmt::format("posixBinaryFile::count: ::stat '{}' failed: {}", filename_, strerror(statErrno)),
                statErrno);
  }
  return static_cast<size_t>(stat_buf.st_size / recordSize_);
}

// Dopisanie urwane w polowie zostawia w pliku poczatek rekordu. Dlugosc sprzed zapisu zna juz lseek()
// z dopisania, wiec udany zapis nie placi za to zadnym wywolaniem systemowym. Ujemna = nadpisanie w
// miejscu, ktore dlugosci nie zmienia.
ssize_t posixBinaryFile::undoAppend(const off_t length, const ssize_t error) {
  if (length >= 0 && !restoreStorageLength(fd, length, filename_)) writeBlocked_ = true;
  return error;
}

ssize_t posixBinaryFile::write(const uint8_t *ptrData, const std::vector<bool> & /*nullBitset*/, const size_t position) {
  if (fd < 0) return EBADF;
  if (archive_ >= 0) return EROFS;

  if (ptrData == nullptr && position == 0) {
    // Purge oproznia plik W MIEJSCU. Dawniej kasowal go po nazwie, a deskryptor zostawal
    // otwarty: kolejne zapisy szly do skasowanego i-wezla, count() (stat po nazwie) zwracal 0,
    // odczyt oddawal dane sprzed purge, a przy zamknieciu wszystko ginelo. Porzucenie pliku
    // razem z obiektem to discard().
    if (::ftruncate(fd, 0) != 0) return errno;
    writeBlocked_ = false;  // pusty plik nie ma urwanego rekordu
    return EXIT_SUCCESS;
  }
  if (writeBlocked_) {
    SPDLOG_ERROR("write to {} refused: a torn record is left at its end", filename_);
    return EIO;
  }
  off_t appendStart = -1;
  if (position == std::numeric_limits<size_t>::max()) {
    appendStart = ::lseek(fd, 0, SEEK_END);
    if (appendStart == -1) return errno;  // Error status
  } else {
    auto result = ::lseek(fd, static_cast<off_t>(position), SEEK_SET);
    if (result == -1) return errno;  // Error status
  }
  ssize_t sizesh(recordSize_);
  constexpr int maxRetries = 5;
  int retries              = 0;
  while (sizesh > 0) {
    ssize_t write_result = ::write(fd, ptrData, sizesh);
    if (write_result == 0) {
      SPDLOG_ERROR("::write {} made no progress", filename_);
      return undoAppend(appendStart, EIO);
    }
    if (write_result > 0) {
      retries = 0;
      ptrData += write_result;
      sizesh -= write_result;
      continue;
    }
    if (errno != EINTR) {
      const int error = errno;
      SPDLOG_ERROR("::write {} failed: {}", filename_, strerror(error));
      return undoAppend(appendStart, error);
    }
    if (++retries > maxRetries) {
      SPDLOG_ERROR("::write {} failed after {} EINTR retries", filename_, maxRetries);
      return undoAppend(appendStart, EINTR);
    }
  }
  return EXIT_SUCCESS;
}

ssize_t posixBinaryFile::read(uint8_t *ptrData, std::vector<bool> &nullBitset, const size_t position) {
  nullBitset.clear();
  if (fd < 0) return EBADF;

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
    // Zero bajtow = pod ta pozycja nie ma rekordu; mniej niz rekord = rekord urwany w polowie.
    return read_size == 0 ? ERANGE : EIO;
  }
  SPDLOG_ERROR("::pread {} failed after {} EINTR retries", filename_, maxRetries);
  return EINTR;
}

}  // namespace rdb
