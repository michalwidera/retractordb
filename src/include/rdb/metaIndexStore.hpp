#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "entryTail.hpp"
#include "error.hpp"
#include "indexRecord.hpp"

namespace rdb {

/// Wybiera konstruktor indeksu bez pliku (#711).
struct InMemoryIndex {
  explicit InMemoryIndex() = default;
};
inline constexpr InMemoryIndex kInMemoryIndex{};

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
/// - [metaindexstore.meta-index-store.2~2] odczytać plik raz i odtąd trzymać w pamięci komplet wpisów (readAll()), uzupełniany przy
///   każdej mutacji także wtedy, gdy zapis do pliku się nie uda,
/// - [metaindexstore.meta-index-store.3~1] zwracać z rewrite() błąd Errc::IO przy nieudanym otwarciu, zapisie lub podmianie pliku;
///   cache aktualizować dopiero po udanej podmianie,
/// - [metaindexstore.meta-index-store.4~1] działać jako wariant inertny (bez żadnego I/O), gdy ścieżka pliku jest pusta - tak samo
///   jak dotychczasowy wariant metaData dla źródeł deklarowanych,
/// - [metaindexstore.meta-index-store.5~1] udostępniać abandon() odłączające magazyn od pliku - dalsze operacje stają się no-opem;
///   używane przez metaData przed usunięciem pliku dysponowalnego magazynu, żeby destruktor
///   nie odtworzył go ponownie,
/// - [metaindexstore.meta-index-store.6~2] przy niepełnym nagłówku lub ostatnim wpisie (ślad przerwanego zapisu) odczytać pełne wpisy
///   bez zmiany pliku, a przy pierwszym dopisaniu lub nadpisaniu usunąć resztkę,
/// - [metaindexstore.meta-index-store.7~1] po nieudanym zapisie, także gdy pliku nie dało się otworzyć, uzupełniać plik przy każdym
///   następnym zapisie i w settle(), aż będzie zgodny z pamięcią (mechanizm: EntryTail, entryTail.hpp),
/// - [metaindexstore.meta-index-store.8~1] wskazywać wpis zawierający rekord o podanym indeksie wyszukiwaniem binarnym po sumach
///   narastających liczby rekordów; wpisy przerw nie zawierają rekordów,
/// - [metaindexstore.meta-index-store.9~1] przez foldRecordsBefore() zastępować wpisy rekordów, których magazyn już nie trzyma, jednym
///   wpisem o tej samej łącznej liczbie rekordów i wzorcu samych NULL, bez zmiany numeracji i z zachowaniem przerw tuż przed
///   pierwszym zachowanym rekordem,
/// - [metaindexstore.meta-index-store.10~1] odkładać scalanie, dopóki zbędnych wpisów nie jest co najmniej kMinFoldedEntries i tyle co
///   potrzebnych; liczba wpisów zostaje wtedy poniżej dwukrotności potrzebnych powiększonej o kMinFoldedEntries, a koszt
///   podmiany pliku rozkłada się na zapisane rekordy; nieudaną podmianę ponawiać dopiero po podwojeniu liczby wpisów,
/// - [metaindexstore.meta-index-store.11~1] utworzony z kInMemoryIndex trzymać te same wpisy co magazyn z plikiem, razem ze scalaniem
///   i jego limitem, ale nie otwierać, nie tworzyć ani nie zmieniać żadnego pliku,
/// - [metaindexstore.meta-index-store.12~1] podmieniać plik przez własny plik tymczasowy `<indeks>.tmp.<pid>.<n>` w katalogu indeksu,
///   tworzony wyłącznie jako nowy: zajętą nazwę pomijać bez zmiany tego, co pod nią leży, najwyżej kTemporaryNames razy, a po
///   błędzie usuwać tylko plik utworzony w tej próbie,
/// - [metaindexstore.meta-index-store.13~1] przez removeLeftovers() usuwać pliki tymczasowe tego indeksu, które zostawił przerwany
///   proces: zwykłe pliki o nazwie dokładnie takiej jak w poprzednim punkcie i z zerowym nagłówkiem albo urwane przed jego końcem;
///   wszystko inne, także przy uszkodzonym indeksie, zostawiać bez zmian.
/// @note saveHeader(), appendEntry() i overwriteLast() nie zwracają błędu I/O - indeks jest wtórny wobec danych;
///       nieudany zapis zostawia wpis ERROR w logu.
class MetaIndexStore {
 public:
  MetaIndexStore(std::string metaFilePath, size_t entrySize);
  MetaIndexStore(InMemoryIndex /*inMemory*/, size_t entrySize);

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

  /// @brief Liczba wpisow w pamieci; bez odczytu pliku, wiec do uzycia na goracej sciezce zapisu.
  [[nodiscard]] size_t entryCount() const { return entriesCache_.size(); }

  /// @brief Numer wpisu z rekordem @p recordIndex; entryCount(), gdy zaden wpis go nie obejmuje.
  [[nodiscard]] size_t entryOf(size_t recordIndex) const;

  /// @brief Indeks pierwszego rekordu wpisu @p entry; dla przerwy - rekordu, ktory po niej nastepuje.
  [[nodiscard]] size_t firstRecordOf(size_t entry) const;

  /// Mniejszego indeksu nie warto scalac: podmiana pliku kosztuje wiecej niz kilkadziesiat wpisow.
  static constexpr size_t kMinFoldedEntries = 64;

  /// @brief Scala wpisy rekordow sprzed @p firstRetained, gdy jest ich dosc, by oplacic podmiane pliku.
  void foldRecordsBefore(size_t firstRetained);

  /// @brief Ponawia nieudany zapis przed zamknieciem albo archiwizacja pliku. No-op bez zaleglosci.
  void settle();

  /// Tyle nazw pliku tymczasowego probuje jedna podmiana, zanim zwroci blad.
  static constexpr int kTemporaryNames = 16;

  /// @brief Usuwa pliki tymczasowe po procesie przerwanym miedzy utworzeniem a podmiana. Przeglada katalog indeksu, wiec
  ///        nalezy do otwarcia magazynu, a nie do zapisu rekordu.
  void removeLeftovers() const;

  /// @brief Rewrite the whole file: reserved header + given entries. No-op if empty().
  /// Blad otwarcia, zapisu albo podmiany pliku wraca jako Errc::IO; plik i cache zostaja wtedy
  /// w stanie sprzed wywolania.
  [[nodiscard]] Result<> rewrite(const std::vector<IndexRecord> &entries);

  /// @brief Detach from the file path - all subsequent operations become no-ops.
  void abandon() {
    metaFilePath_.clear();
    inMemory_ = false;
  }

 private:
  std::string metaFilePath_;
  size_t entrySize_;
  bool inMemory_{false};  ///< wpisy tylko w pamieci; metaFilePath_ jest wtedy pusta
  [[nodiscard]] bool inert() const { return metaFilePath_.empty() && !inMemory_; }
  void remember(IndexRecord entry) const;
  void adopt(std::vector<IndexRecord> entries);
  void catchUp();

  mutable std::vector<IndexRecord> entriesCache_;
  mutable std::vector<size_t> recordEnds_;  ///< dla kazdego wpisu: liczba rekordow do jego konca wlacznie
  mutable bool cacheValid_{false};
  mutable EntryTail tail_;     ///< zgodnosc pliku z entriesCache_
  size_t nextFoldEntries_{0};  ///< po nieudanej podmianie w foldRecordsBefore(): liczba wpisow, przy ktorej warto ponowic
  mutable std::optional<Error> initializationError_;
};

}  // namespace rdb
