#include "rdb/storageRotation.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <set>
#include <system_error>

#include <spdlog/spdlog.h>

namespace rdb {
namespace {

bool syncDirectory(const std::filesystem::path &directory, const std::string &source, const std::string &archive) {
  const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    const int error = errno;
    SPDLOG_ERROR("Rotation of '{}' to '{}': open directory '{}' failed: {}", source, archive, directory.string(),
                 std::strerror(error));
    return false;
  }
  bool ok = true;
  if (::fsync(fd) != 0) {
    const int error = errno;
    SPDLOG_ERROR("Rotation of '{}' to '{}': fsync directory '{}' failed: {}", source, archive, directory.string(),
                 std::strerror(error));
    ok = false;
  }
  // close nie ponawiamy: po bledzie deskryptor mogl juz zostac zwolniony i uzyty ponownie.
  if (::close(fd) != 0) {
    const int error = errno;
    SPDLOG_ERROR("Rotation of '{}' to '{}': close directory '{}' failed: {}", source, archive, directory.string(),
                 std::strerror(error));
    ok = false;
  }
  return ok;
}

}  // namespace

bool rotateStorageFile(const std::string &source, const std::string &archive) {
  std::error_code ec;
  const auto occupied = std::filesystem::symlink_status(archive, ec);
  if (!std::filesystem::status_known(occupied)) {
    SPDLOG_ERROR("Rotation of '{}' to '{}': checking archive failed: {}", source, archive, ec.message());
    return false;
  }
  if (std::filesystem::exists(occupied)) {
    SPDLOG_ERROR("Rotation of '{}' refused: '{}' already exists and is kept; the data stays in '{}'", source, archive, source);
    return false;
  }
  if (::rename(source.c_str(), archive.c_str()) != 0) {
    const int error = errno;
    SPDLOG_ERROR("Failed to rotate file {} to {}: {}", source, archive, std::strerror(error));
    return false;
  }

  const std::filesystem::path sourcePath(source);
  const std::filesystem::path archivePath(archive);
  const auto sourceDirectory  = sourcePath.has_parent_path() ? sourcePath.parent_path() : std::filesystem::path(".");
  const auto archiveDirectory = archivePath.has_parent_path() ? archivePath.parent_path() : std::filesystem::path(".");
  bool ok                     = syncDirectory(sourceDirectory, source, archive);
  // Nawet po bledzie pierwszego fsync probujemy utrwalic drugi katalog.
  if (archiveDirectory != sourceDirectory) {
    const bool archiveOk = syncDirectory(archiveDirectory, source, archive);
    ok                   = ok && archiveOk;
  }
  return ok;
}

std::string archiveName(const std::string &file, const int number) { return std::format("{}.old{}", file, number); }

bool archiveTaken(const std::string &file, const int number) {
  std::error_code ignored;
  return std::filesystem::exists(std::filesystem::symlink_status(archiveName(file, number), ignored));
}

std::string storedName(const std::string &file, const int number) { return number < 0 ? file : archiveName(file, number); }

std::optional<ArchivedFile> parseArchiveName(const std::string_view name) {
  constexpr std::string_view kMarker = ".old";
  const auto at                      = name.rfind(kMarker);
  if (at == std::string_view::npos || at == 0) return std::nullopt;
  const std::string_view digits = name.substr(at + kMarker.size());
  int number                    = kLiveFile;
  const auto [end, error]       = std::from_chars(digits.data(), digits.data() + digits.size(), number);
  if (error != std::errc{} || end != digits.data() + digits.size() || number < 0) return std::nullopt;
  ArchivedFile archived{.file = std::string(name.substr(0, at)), .number = number};
  if (archiveName(archived.file, number) != name) return std::nullopt;  // np. `.old007` - takiej nazwy rotacja nie nadaje
  return archived;
}

Result<> archiveStorageFiles(const std::vector<std::string> &files, const int number) {
  std::set<std::filesystem::path> directories;
  for (std::size_t i = 0; i < files.size(); ++i) {
    const std::string archive = archiveName(files[i], number);
    if (::rename(files[i].c_str(), archive.c_str()) != 0) {
      const int error = errno;
      // Polowa rodziny pod nowa nazwa bylaby gorsza niz brak archiwum: indeks bez danych albo dane bez indeksu.
      while (i-- > 0)
        if (::rename(archiveName(files[i], number).c_str(), files[i].c_str()) != 0)
          SPDLOG_ERROR("Cannot restore '{}' after a failed rotation: {}", files[i], std::strerror(errno));
      return fail(Errc::IO, std::format("cannot archive '{}': {}", archive, std::strerror(error)), error);
    }
    const std::filesystem::path directory = std::filesystem::path(files[i]).parent_path();
    directories.insert(directory.empty() ? std::filesystem::path(".") : directory);
  }
  for (const auto &directory : directories)
    (void)syncDirectory(directory, directory.string(), archiveName("*", number));
  return {};
}

}  // namespace rdb
