#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "rdb/error.hpp"

namespace rdb {

/// Funkcja rotateStorageFile powinna:
/// - [storagerotation.rotate-storage-file.1~1] przemianowywać plik source na archive i utrwalać wpisy katalogu źródła i katalogu archiwum (jednego, gdy jest wspólny), próbując utrwalić drugi katalog także po błędzie pierwszego.
/// - [storagerotation.rotate-storage-file.2~2] gdy nazwa archive jest zajęta, także przez dowiązanie, zostawiać oba pliki bez zmian i zwracać false z diagnostyką ERROR.
/// - [storagerotation.rotate-storage-file.3~1] zwracać false z diagnostyką ERROR przy błędzie sprawdzenia archiwum, przemianowania albo utrwalenia katalogu, także gdy rename się udał.
///
/// @note Nie jest to transakcja rodziny plikow ani utrwalenie zawartosci samego pliku. Do 0.1.18 zajeta nazwa
///       archiwum byla nadpisywana, a slad zostawal tylko w logu (#740). Wolny numer dla calej sesji wybiera
///       wczesniej wolajacy (PersistentCounter::freeArchiveNumber); ta kontrola lapie plik, ktory powstal potem.
[[nodiscard]] bool rotateStorageFile(const std::string &source, const std::string &archive);

/// Funkcja archiveName powinna:
/// - [storagerotation.archive-name.1~1] zwracać `<file>.old<number>`, czyli nazwę, pod którą plik archiwizuje także koniec sesji.
[[nodiscard]] std::string archiveName(const std::string &file, int number);

/// Funkcja archiveTaken powinna:
/// - [storagerotation.archive-taken.1~1] zwracać true, gdy pod nazwą archiveName(file, number) istnieje jakikolwiek wpis katalogu, także dowiązanie donikąd, a przy błędzie sprawdzenia false.
///
/// @note Blad stat() nie zajmuje numeru: szukanie wolnego nie mialoby konca, a przyczyne zglosi rename().
[[nodiscard]] bool archiveTaken(const std::string &file, int number);

/// Numer oznaczajacy zywy plik zamiast archiwum, jak -1 w percounter.
inline constexpr int kLiveFile = -1;

/// Funkcja storedName powinna:
/// - [storagerotation.stored-name.1~1] zwracać archiveName(file, number), a dla kLiveFile samą nazwę file.
[[nodiscard]] std::string storedName(const std::string &file, int number);

/// @requirements-exempt ArchivedFile: Nazwa pliku sprzed rotacji i numer sesji odczytane z nazwy archiwum.
struct ArchivedFile {
  std::string file;
  int number{kLiveFile};
};

/// Funkcja parseArchiveName powinna:
/// - [storagerotation.parse-archive-name.1~1] rozkładać nazwę zakończoną `.old<number>` na nazwę sprzed rotacji i numer, a dla każdej innej nazwy, także takiej, której nie zbudowałoby archiveName, zwracać nullopt.
[[nodiscard]] std::optional<ArchivedFile> parseArchiveName(std::string_view name);

/// Funkcja archiveStorageFiles powinna:
/// - [storagerotation.archive-storage-files.1~1] przemianowywać każdy plik z listy na archiveName(plik, number), a po ostatnim przemianowaniu utrwalać każdy katalog jeden raz.
/// - [storagerotation.archive-storage-files.2~1] przy pierwszym nieudanym przemianowaniu przywracać nazwy już zmienione i zwracać Errc::IO ze ścieżką, przyczyną i errno.
///
/// @note Jeden fsync na katalog, a nie na plik: przy zapytaniu ad hoc archiwizacja stoi w slocie dzialajacego
///       planu, a strumien z RETENTION ma dwa pliki na segment. Nieudany fsync katalogu tylko trafia do
///       dziennika - pliki maja juz nowe nazwy. Istniejacego archiwum funkcja nie sprawdza; wolny numer
///       wybiera wolajacy (dropStalePlanArtifacts).
[[nodiscard]] Result<> archiveStorageFiles(const std::vector<std::string> &files, int number);

}  // namespace rdb
