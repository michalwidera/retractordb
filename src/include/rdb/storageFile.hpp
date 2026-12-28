#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>

#include <spdlog/spdlog.h>

namespace rdb {

/// @brief Otwarcie pliku magazynu bez podazania za dowiazaniem symbolicznym (#374).
///
/// Pliki magazynu - dane, cien danych, `.meta`, `.meta.shadow`, `.desc` - otwiera sie z O_NOFOLLOW:
/// dowiazanie lezace pod ich nazwa jest odmowa (ELOOP), wiec kto ma prawo zapisu do katalogu
/// magazynu, nie skieruje przez nie zapisu ani obciecia w inne miejsce dostepne dla konta uslugi.
/// O_NOFOLLOW dotyczy tylko ostatniego komponentu: katalog magazynu i jego przodkowie moga byc
/// dowiazaniami jak dotad. Wyjatkiem jest plik danych spod REF podanego przez wolajacego (plan,
/// schemat w xtrdb) - to decyzja operatora (#278), wiec akcesor dostaje wtedy followFinalLink.
///
/// Zostaje wyscig na katalogu posrednim (podmiana katalogu po sprawdzeniu w relocateFromRef());
/// wymaga zapisu do katalogu nadrzednego magazynu, wiec wykracza poza ten model zagrozenia.
///
/// Domyslne uprawnienia to 0666 & ~umask - tak tworzyly pliki zastapione tu std::fstream.
inline constexpr mode_t kStreamFileMode = 0666;

/// Funkcja openStorageFile powinna:
/// - [storagefile.open-storage-file.1~1] otwierać plik magazynu z podanymi flagami i trybem, zawsze z O_CLOEXEC, a bez followFinalLink także z O_NOFOLLOW, i zwracać deskryptor albo -1 z errno.
/// - [storagefile.open-storage-file.2~1] przy odmowie otwarcia dowiązania (ELOOP) logować błąd, zachowując errno dla wołającego.
[[nodiscard]] inline int openStorageFile(const std::string &path, const int flags, const mode_t mode = kStreamFileMode,
                                         const bool followFinalLink = false) {
  const int fd = ::open(path.c_str(), flags | O_CLOEXEC | (followFinalLink ? 0 : O_NOFOLLOW), mode);
  if (fd < 0 && errno == ELOOP) {
    const int openErrno = errno;  // log moze ruszyc errno, a wolajacy go czyta
    SPDLOG_ERROR("storage: '{}' is a symbolic link - storage files are not opened through links", path);
    errno = openErrno;
  }
  return fd;
}

/// @brief Usuniecie poczatku rekordu, ktory zostal w pliku po zapisie urwanym w polowie, np. przy pelnym
///        dysku (#707). Bez tego kazdy nastepny rekord lezalby przesuniety wzgledem granic rekordow.
/// Funkcja restoreStorageLength powinna:
/// - [storagefile.restore-storage-length.1~1] skracać plik pod deskryptorem do podanej długości, ponawiając po EINTR najwyżej pięć razy, i zwracać fałsz z wpisem w logu, gdy skrócenie się nie uda.
[[nodiscard]] inline bool restoreStorageLength(const int fd, const off_t length, const std::string &path) {
  constexpr int maxRetries = 5;
  int result               = ::ftruncate(fd, length);
  for (int retries = 0; result != 0 && errno == EINTR && retries < maxRetries; ++retries)
    result = ::ftruncate(fd, length);
  if (result == 0) return true;
  SPDLOG_ERROR("storage: cannot cut '{}' back to {} bytes after a torn write: {} - further writes are refused", path, length,
               strerror(errno));
  return false;
}

/// @brief Deskryptor pliku magazynu zamykany w destruktorze; zastepuje std::fstream, ktory nie
///        przyjmuje deskryptora (a __gnu_cxx::stdio_filebuf nie istnieje w libc++ na macOS).
/// Obiekt klasy StorageFd powinien:
/// - [storagefile.storage-fd.1~1] otwierać plik przez openStorageFile z podanymi flagami i trybem, zawsze z O_CLOEXEC i bez podążania za dowiązaniem symbolicznym w ostatnim komponencie ścieżki, chyba że wołający jawnie przekaże followFinalLink.
/// - [storagefile.storage-fd.2~1] przy odmowie otwarcia dowiązania (ELOOP) zostawiać obiekt nieotwarty, a errno równe ELOOP po zapisie diagnostyki.
/// - [storagefile.storage-fd.3~1] raportować przez isOpen, czy deskryptor został otwarty.
/// - [storagefile.storage-fd.4~1] przez size zwracać rozmiar pliku z fstat albo -1 przy błędzie.
/// - [storagefile.storage-fd.5~1] przez write i writeAt zapisywać całość bufora, ponawiając po EINTR i po zapisie częściowym, i zwracać fałsz przy błędzie lub zapisie zerowym; writeAt zapisuje od wskazanej pozycji bez zmiany pozycji pliku.
/// - [storagefile.storage-fd.6~1] przez readAt czytać od wskazanej pozycji do zapełnienia bufora albo do końca pliku, ponawiając po EINTR, i zwracać liczbę przeczytanych bajtów albo -1 przy błędzie.
/// - [storagefile.storage-fd.7~1] zamykać posiadany deskryptor przy zniszczeniu i uniemożliwiać kopiowanie, tak aby deskryptor miał jednego właściciela.
///   Sprawdzenie kompilacji: test/UnitTest/test_contracts.cpp - static_assert braku kopiowania i przypisania StorageFd.
/// - [storagefile.storage-fd.8~1] przez trimToRecords usuwać niepełny koniec pliku za ostatnim pełnym rekordem, z wpisem WARN w logu (Release wycina go przy kompilacji), a plik złożony z pełnych rekordów zostawiać bez zmian, i zwracać fałsz, gdy rozmiaru nie da się odczytać albo pliku skrócić.
/// - [storagefile.storage-fd.9~1] przez resize ustawiać długość pliku, ponawiając po EINTR, i zwracać fałsz przy błędzie.
class StorageFd {
  int fd_;

 public:
  StorageFd(const std::string &path, const int flags, const mode_t mode = kStreamFileMode, const bool followFinalLink = false)
      : fd_(openStorageFile(path, flags, mode, followFinalLink)) {}
  ~StorageFd() {
    if (fd_ >= 0) ::close(fd_);
  }
  StorageFd(const StorageFd &)            = delete;
  StorageFd &operator=(const StorageFd &) = delete;

  [[nodiscard]] bool isOpen() const { return fd_ >= 0; }

  /// @brief Rozmiar pliku; -1 przy bledzie fstat().
  [[nodiscard]] off_t size() const {
    struct stat st{};
    return ::fstat(fd_, &st) == 0 ? st.st_size : -1;
  }

  /// @brief Zapis calosci od biezacej pozycji (albo na koniec przy O_APPEND).
  [[nodiscard]] bool write(std::span<const std::byte> bytes) const {
    while (!bytes.empty()) {
      const ssize_t done = ::write(fd_, bytes.data(), bytes.size());
      if (done < 0 && errno == EINTR) continue;
      if (done <= 0) return false;
      bytes = bytes.subspan(static_cast<size_t>(done));
    }
    return true;
  }

  /// @brief Zapis calosci od pozycji @p offset.
  [[nodiscard]] bool writeAt(std::span<const std::byte> bytes, off_t offset) const {
    while (!bytes.empty()) {
      const ssize_t done = ::pwrite(fd_, bytes.data(), bytes.size(), offset);
      if (done < 0 && errno == EINTR) continue;
      if (done <= 0) return false;
      bytes = bytes.subspan(static_cast<size_t>(done));
      offset += done;
    }
    return true;
  }

  [[nodiscard]] bool resize(const off_t length) const {
    while (::ftruncate(fd_, length) != 0)
      if (errno != EINTR) return false;
    return true;
  }

  /// @brief Usuniecie niepelnego konca pliku zlozonego z rekordow po @p recordSize bajtow.
  [[nodiscard]] bool trimToRecords(const off_t recordSize, const std::string &path) const {
    const off_t current = size();
    if (current < 0) return false;
    const off_t aligned = (current / recordSize) * recordSize;
    if (aligned == current) return true;
    SPDLOG_WARN("{} has {} trailing bytes; truncating to {} to restore consistent records", path, current - aligned, aligned);
    return restoreStorageLength(fd_, aligned, path);
  }

  /// @brief Odczyt od pozycji @p offset do zapelnienia @p bytes albo do konca pliku;
  ///        zwraca liczbe przeczytanych bajtow albo -1 przy bledzie.
  [[nodiscard]] ssize_t readAt(std::span<std::byte> bytes, off_t offset) const {
    size_t total = 0;
    while (total < bytes.size()) {
      const ssize_t done = ::pread(fd_, bytes.data() + total, bytes.size() - total, offset + static_cast<off_t>(total));
      if (done < 0 && errno == EINTR) continue;
      if (done < 0) return -1;
      if (done == 0) break;
      total += static_cast<size_t>(done);
    }
    return static_cast<ssize_t>(total);
  }
};

}  // namespace rdb
