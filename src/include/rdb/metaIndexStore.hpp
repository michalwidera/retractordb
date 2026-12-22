#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "error.hpp"
#include "indexRecord.hpp"

namespace rdb {

/// @brief Surowe I/O formatu pliku indeksu `.meta`: 8-bajtowy nagłówek ZAREZERWOWANY,
///        po którym następują wpisy IndexRecord o stałym rozmiarze.
///
/// Nagłówek do 2026-09-02 niósł czas utworzenia pliku. Pole zostało wycofane, bo żadna
/// ścieżka wykonania go nie odczytywała: było wczytywane z pliku wyłącznie po to, żeby
/// zapisać je z powrotem. Same bajty ZOSTAJĄ i są zapisywane jako zero - kHeaderSize
/// wchodzi we wszystkie offsety wpisów, stare pliki `.meta` mają pozostać czytelne,
/// a oracle bramek badawczych adresują wpisy od stałego offsetu 8 (h10 `decode_meta`,
/// h9 `META_OFFSET_GAP`/`META_OFFSET_NULLBITS`). Nie skracać nagłówka i nie
/// reinterpretować tych bajtów pod nowe znaczenie.
///
/// Obiekt klasy MetaIndexStore powinien:
/// - [metaindexstore.meta-index-store.1~1] utrzymywać ścieżkę pliku indeksu oraz rozmiar pojedynczego zserializowanego wpisu,
/// - [metaindexstore.meta-index-store.2~1] cache'ować odczytane wpisy (readAll()) i przy udanym I/O utrzymywać cache przyrostowo przy mutacjach;
///   plik odczytywać i deserializować tylko wtedy, gdy cache nie jest ważny,
/// - [metaindexstore.meta-index-store.3~1] zwracać z rewrite() błąd Errc::IO przy nieudanym otwarciu, zapisie lub podmianie pliku;
///   cache aktualizować dopiero po udanej podmianie,
/// - [metaindexstore.meta-index-store.4~1] działać jako wariant inertny (bez żadnego I/O), gdy ścieżka pliku jest pusta - tak samo
///   jak dotychczasowy wariant metaData dla źródeł deklarowanych,
/// - [metaindexstore.meta-index-store.5~1] udostępniać abandon() odłączające magazyn od pliku - dalsze operacje stają się no-opem;
///   używane przez metaData przed usunięciem pliku dysponowalnego magazynu, żeby destruktor
///   nie odtworzył go ponownie,
/// - [metaindexstore.meta-index-store.6~1] przy niepełnym nagłówku lub ostatnim wpisie (ślad przerwanego zapisu) odczytać pełne wpisy
///   bez zmiany pliku, a przy pierwszym dopisaniu lub nadpisaniu podmienić plik na komplet wpisów z cache bez tej resztki;
///   nieudaną podmianę ponawiać przy następnym zapisie.
/// @note saveHeader(), appendEntry() i overwriteLast() nie zwracają potwierdzenia I/O; błędy zapisu
///       nie są propagowane, więc po awarii I/O cache może odbiegać od pliku.
class MetaIndexStore {
 public:
  MetaIndexStore(std::string metaFilePath, size_t entrySize);

  [[nodiscard]] const std::optional<Error> &initializationError() const { return initializationError_; }

  [[nodiscard]] bool empty() const { return metaFilePath_.empty(); }
  [[nodiscard]] const std::string &path() const { return metaFilePath_; }
  [[nodiscard]] bool fileExists() const;

  /// @brief Truncate the file and write only the reserved header. No-op if empty().
  void saveHeader();

  /// @brief All committed entries, in file order. Empty if empty() or file absent/too short.
  /// Zwraca referencję do wewnętrznego cache (gorąca ścieżka: odczyt nullBitset per rekord)
  /// - ważną do następnej operacji mutującej; kto potrzebuje własnej kopii, przypisuje do
  /// zmiennej przez auto (kopia) zamiast const auto&.
  [[nodiscard]] const std::vector<IndexRecord> &readAll() const;

  /// @brief Append one entry to the end of the file. No-op if empty().
  void appendEntry(const IndexRecord &entry);

  /// @brief Overwrite the last on-disk entry in place. No-op if empty() or file too short.
  void overwriteLast(const IndexRecord &entry);

  /// @brief Rewrite the whole file: reserved header + given entries. No-op if empty().
  /// Blad otwarcia, zapisu albo podmiany pliku wraca jako Errc::IO; plik i cache zostaja wtedy
  /// w stanie sprzed wywolania.
  [[nodiscard]] Result<> rewrite(const std::vector<IndexRecord> &entries);

  /// @brief Detach from the file path - all subsequent operations become no-ops.
  void abandon() { metaFilePath_.clear(); }

 private:
  std::string metaFilePath_;
  size_t entrySize_;
  mutable std::vector<IndexRecord> entriesCache_;
  mutable bool cacheValid_{false};
  mutable bool tornTail_{false};  ///< plik kończy się niepełnym nagłówkiem lub wpisem - zob. appendEntry()
  mutable std::optional<Error> initializationError_;
};

}  // namespace rdb
