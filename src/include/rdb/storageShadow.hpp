#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "descriptor.hpp"
#include "metaData.hpp"
#include "metaShadow.hpp"

namespace rdb {

/// @brief Wariant indeksu metadanych null dla magazynów posiadających plik cienia danych (.shadow).
///
/// Obiekt klasy storageShadow powinien:
/// - [storageshadow.storage-shadow.1~1] być wstrzykiwany do storage zamiast bazowego metaData, gdy accessor magazynu utrzymuje plik cienia
///   danych (FileInterface::hasShadow(), np. posixBinaryFileWithShadow), tak aby write/read w storage nie
///   zawierały żadnych rozgałęzień zależnych od obecności cienia; posiadanie pliku cienia jest niezależne od
///   posiadania metaindeksu - cień danych zachowuje oryginalną zarejestrowaną zawartość, metaindeks rejestruje
///   wartości null i przerwy w transmisji,
/// - [storageshadow.storage-shadow.2~1] kierować aktualizacje rekordów (onRecordModified()) do cienia indeksu (.meta.shadow, obiekt metaShadow),
///   nie modyfikując głównego pliku indeksu - główny indeks pozostaje spójny z głównym plikiem danych,
/// - [storageshadow.storage-shadow.3~1] przy odczycie (getNullBitset()) zwracać nadpisanie z cienia, jeśli istnieje; pozostałe rekordy prezentować
///   z głównego indeksu,
/// - [storageshadow.storage-shadow.4~1] przy tworzeniu obiektu wczytywać istniejące nadpisania z pliku cienia indeksu (persystencja po restarcie),
/// - [storageshadow.storage-shadow.5~1] udostępniać mergeShadow() scalające nadpisania (w kolejności zapisu - ostatnie nadpisanie pozycji wygrywa)
///   do głównego indeksu metadanych i usuwające .meta.shadow; scalenie danych pozostawiać wywołującemu,
/// - [storageshadow.storage-shadow.6~1] udostępniać discardShadow() odrzucające cień metadanych bez scalania; usunięcie cienia danych
///   pozostawiać wywołującemu,
/// - [storageshadow.storage-shadow.7~1] przy reset() (purge) czyscic glowny indeks i odrzucac cien,
/// - [storageshadow.storage-shadow.8~1] przy rotacji archiwizowac glowny indeks i jego cien pod tym samym numerem co dane,
/// - [storageshadow.storage-shadow.9~1] udostępniać ścieżkę pliku cienia indeksu (metaShadowFilePath()) na potrzeby porządkowania zasobów przez storage,
/// - [storageshadow.storage-shadow.10~1] przy zamknięciu ponawiać nieudany zapis cienia indeksu, chyba że abandonFile() odłączyło go od pliku,
/// - [storageshadow.storage-shadow.11~1] w trybie tylko do odczytu wczytywać główny indeks i jego cień bez tworzenia ani zmiany plików.
/// @note mergeShadow() i discardShadow() działają wyłącznie na metadanych; wywołujący odpowiada za
///       skoordynowanie ich z operacjami na cieniu danych; klasa nie wywołuje merge()/discard() akcesora.
/// @note Walidacja zakresu recordIndex w onRecordModified() odbywa się względem totalRecords() głównego indeksu.
/// @note Pozostałe wymagania (RLE, gap, persystencja głównego indeksu) dziedziczone z metaData.
class storageShadow : public metaData {
 public:
  /// @param descriptor   descriptor of the indexed data stream
  /// @param metaFilePath path of the main meta index file; the shadow index file is `<metaFilePath>.shadow`
  ///
  /// Loads any existing shadow overrides from disk.
  storageShadow(const Descriptor &descriptor, const std::string &metaFilePath, bool readOnly = false);
  ~storageShadow() override;

  /// @brief Record the modification as a shadow override instead of rewriting the main index.
  /// @return Errc::Logic if recordIndex >= totalRecords()
  [[nodiscard]] Result<> onRecordModified(size_t recordIndex, const std::vector<bool> &nullBitset) override;

  /// @brief Shadow override wins; otherwise the main index is consulted.
  std::vector<bool> getNullBitset(size_t recordIndex) const override;

  /// @brief Clear the main index and discard the shadow index.
  void reset() override;
  [[nodiscard]] const std::optional<Error> &initializationError() const override {
    return metaData::initializationError() ? metaData::initializationError() : shadow_.initializationError();
  }

  [[nodiscard]] Result<> rotate(int percounter, bool reopen = true) override;

  /// @brief Odlacza od plikow glowny indeks i jego cien.
  void abandonFile() override;

  /// @brief Merge all shadow overrides into the main index and clear the shadow.
  ///
  /// Applies each recorded override to the main index (in arrival order, so
  /// the last override for a record wins) and then discards the shadow index,
  /// mirroring the data store's merge() of .shadow into the main file.
  [[nodiscard]] Result<> mergeShadow();

  /// @brief Discard all shadow overrides and remove the shadow index file.
  ///
  /// Mirrors deletion of the data .shadow file (purge / reset / rotation).
  void discardShadow();

  /// @brief Ścieżka pliku cienia indeksu metadanych odpowiadającego danemu plikowi indeksu.
  /// @param metaIndexFile ścieżka głównego pliku indeksu metadanych (<storageFile>.meta albo jego archiwum)
  [[nodiscard]] static std::string metaShadowFilePath(std::string_view metaIndexFile);

 private:
  metaShadow shadow_;  ///< cień indeksu (.meta.shadow); zob. metaShadow.hpp
};  // class storageShadow

}  // namespace rdb
