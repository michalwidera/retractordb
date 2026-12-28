#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "descriptor.hpp"
#include "error.hpp"
#include "storageRotation.hpp"

namespace rdb {

/// @brief Wyliczanie i utrzymywanie w spójności ścieżek plików magazynu: deskryptora (.desc),
///        pliku danych oraz indeksu metadanych (.meta).
///
/// Obiekt klasy StoragePaths powinien:
/// - [storagepaths.storage-paths.1~1] przy konstrukcji walidować niepuste qryID i fileName; ścieżka deskryptora to qryID + ".desc",
/// - [storagepaths.storage-paths.2~1] jeśli podano katalog storageParam - sprawdzić, że istnieje, i osadzić w nim ścieżki deskryptora oraz danych;
///   każda z tych kontroli kończy się błędem Errc::Config zwróconym z make(), a nie końcem procesu,
/// - [storagepaths.storage-paths.3~2] utrzymywać w jednym miejscu, przy każdej zmianie ścieżki danych, parę nazw danych i indeksu: `<nazwa>` i `<nazwa>.meta`,
///   a dla numeru archiwum innego niż kLiveFile `<nazwa>.old<N>` i `<nazwa>.meta.old<N>`; liveFile() zwraca zawsze `<nazwa>`,
/// - [storagepaths.storage-paths.4~1] realizować relokację pliku danych wg pola REF deskryptora (relocateFromRef()) - deskryptor może wskazać
///   inne położenie pliku danych; brak ścieżki danych po relokacji wraca jako Errc::Config,
/// - [storagepaths.storage-paths.5~1] przy relokacji ustalać, czy REF wyprowadza plik danych poza katalogi dozwolone przez operatora
///   (katalog magazynu i allowRefDirs()) - decyzję, co z tym zrobić, podejmuje storage, bo tylko on wie,
///   czy REF pochodzi od wołającego, czy wyłącznie z wczytanego pliku .desc,
/// - [storagepaths.storage-paths.6~1] usuwać pliki magazynu o ścieżkach z tego obiektu (removeAllFiles()) dla magazynów dysponowalnych: plik danych, deskryptor,
///   indeks .meta oraz cień indeksu .meta.shadow; na żądanie z zachowaniem pliku danych i jego indeksów,
/// - [storagepaths.storage-paths.7~1] nie wykonywać żadnego innego I/O poza sprawdzeniem katalogu storageParam, rozwiązaniem ścieżki REF
///   i kasowaniem plików.
///   Nietestowalne: ograniczenie odpowiedzialnosci modulu; kompletnego braku innych operacji I/O nie dowodzi test funkcjonalny, sprawdzane przegladem storagePaths.cc.
class StoragePaths {
 public:
  /// Errc::Config dla pustego identyfikatora albo storageParam, ktory nie istnieje lub nie jest katalogiem.
  /// Odmowa oznacza, ze obiekt nie powstaje, wiec removeAllFiles() nie moze zadzialac na zle
  /// skonfigurowanej sciezce - odrzucona konstrukcja niczego nie kasuje.
  /// @param archive numer archiwum rotacji; fileName podaje wtedy nazwe sprzed rotacji.
  [[nodiscard]] static Result<StoragePaths> make(std::string_view qryID, std::string_view fileName,
                                                 std::string_view storageParam, int archive = kLiveFile);

  [[nodiscard]] const std::string &descriptorFile() const { return descriptorFile_; }
  [[nodiscard]] const std::string &storageFile() const { return storageFile_; }
  /// Nazwa danych sprzed rotacji - z niej akcesor sklada nazwy cienia i segmentow.
  [[nodiscard]] const std::string &liveFile() const { return liveFile_; }
  [[nodiscard]] int archive() const { return archive_; }
  [[nodiscard]] const std::string &metaIndexFile() const { return metaIndexFile_; }

  /// @brief Dodatkowe katalogi, do których REF może przenieść plik danych (`storage.ref_dirs`).
  ///        Wołać przed relocateFromRef().
  void allowRefDirs(std::vector<std::string> dirs) { refDirs_ = std::move(dirs); }

  /// @brief Relocate the data file according to the descriptor's REF field.
  /// @return Errc::Config when no path remains - a REF field with an empty name.
  [[nodiscard]] Result<> relocateFromRef(const Descriptor &descriptor);

  /// @brief Czy REF przeniósł plik danych poza katalog magazynu i poza katalogi z allowRefDirs().
  [[nodiscard]] bool refLeavesAllowedDirs() const { return refLeavesAllowedDirs_; }

  /// @brief Remove data, descriptor, meta index and meta shadow files (for disposable storages).
  /// @param keepDataFiles true - usuwa tylko deskryptor, a plik danych, .meta i .meta.shadow zostają.
  void removeAllFiles(bool keepDataFiles = false) const;

 private:
  StoragePaths() = default;               ///< wylacznie przez make() - obiekt istnieje tylko z poprawna konfiguracja
  void setStorageFile(std::string file);  ///< sklada wszystkie nazwy z nazwy sprzed rotacji

  std::string storageDir_;  ///< katalog z :STORAGE bez końcowego ukośnika; pusty = katalog roboczy procesu
  std::vector<std::string> refDirs_;
  bool refLeavesAllowedDirs_ = false;
  std::string descriptorFile_;
  int archive_ = kLiveFile;
  std::string liveFile_;
  std::string storageFile_;
  std::string metaIndexFile_;
};

/// Funkcja descriptorRef powinna:
/// - [storagepaths.descriptor-ref.1~1] zwracać nazwę pierwszego pola REF deskryptora, a gdy go nie ma - pusty napis.
[[nodiscard]] std::string descriptorRef(const Descriptor &descriptor);

}  // namespace rdb
