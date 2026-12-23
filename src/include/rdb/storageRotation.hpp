#pragma once

#include <string>
#include <vector>

#include "rdb/error.hpp"

namespace rdb {

/// Funkcja rotateStorageFile powinna:
/// - [storagerotation.rotate-storage-file.1~1] przemianowywać plik source na archive i utrwalać wpisy katalogu źródła i katalogu archiwum (jednego, gdy jest wspólny), próbując utrwalić drugi katalog także po błędzie pierwszego.
/// - [storagerotation.rotate-storage-file.2~1] logować jako ERROR nadpisanie istniejącego archiwum, także w Release.
/// - [storagerotation.rotate-storage-file.3~1] zwracać false z diagnostyką ERROR przy błędzie sprawdzenia archiwum, przemianowania albo utrwalenia katalogu, także gdy rename się udał.
///
/// @note Nie jest to transakcja rodziny plikow ani utrwalenie zawartosci samego pliku. Nadpisanie archiwum
///       widoczne w Release od #281.
[[nodiscard]] bool rotateStorageFile(const std::string &source, const std::string &archive);

/// Funkcja archiveName powinna:
/// - [storagerotation.archive-name.1~1] zwracać `<file>.old<number>`, czyli nazwę, pod którą plik archiwizuje także koniec sesji.
[[nodiscard]] std::string archiveName(const std::string &file, int number);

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
