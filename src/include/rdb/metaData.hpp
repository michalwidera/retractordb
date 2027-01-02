#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "descriptor.hpp"
#include "error.hpp"
#include "gapDetector.hpp"
#include "indexRecord.hpp"
#include "metaIndexStore.hpp"

namespace rdb {

/// @brief Klasa utrzymująca trwały indeks informacji o wartościach null dla rekordów przechowywanych w storage.
///
/// Posiadanie metaindeksu pozwala magazynowi uwzględnić wartości null poszczególnych pól oraz przerwy
/// w transmisji danych - informacje, których binarna zawartość rekordów sama nie koduje. Jest to mechanizm
/// niezależny od pliku cienia danych (.shadow), który służy zachowaniu oryginalnej zarejestrowanej zawartości.
///
/// Obiekt klasy metaData powinien:
/// - [metadata.meta-data.1~1] przechowywać dla każdego rekordu wzorzec wartości null w postaci bitsetu zgodnego z Descriptor,
/// - [metadata.meta-data.2~1] umożliwiać dopisywanie informacji o nowym rekordzie oraz aktualizację informacji dla rekordu już istniejącego,
/// - [metadata.meta-data.3~1] kompresować kolejne rekordy o tym samym wzorcu null za pomocą prostego RLE,
/// - [metadata.meta-data.4~1] utrzymywać ostatni segment RLE w pamięci i zapisywać go do pliku przy zmianie wzorca, oznaczeniu gap lub zamknięciu obiektu,
/// - [metadata.meta-data.5~2] wczytywać istniejący indeks bez zmiany pliku, także przy zamknięciu bez zapisu.
///   Ostatni segment danych można dalej wydłużać po otwarciu, o ile nie zamyka go przerwa.
///   Aktualizacja zatwierdzonego segmentu korzysta z readAll/rewrite, a jawny flush utrwala bieżący segment,
/// - [metadata.meta-data.6~1] przy udanym I/O zapisywać i odtwarzać indeks z pliku do użycia po ponownym uruchomieniu programu; surowe
///   I/O pliku .meta (nagłówek, wpisy, cache) deleguje do obiektu MetaIndexStore (metaIndexStore.hpp),
/// - [metadata.meta-data.7~1] umożliwiać odczyt wzorca null dla dowolnego logicznego rekordu zarejestrowanego w indeksie; dla rekordów spoza
///   indeksu (nullBitsetFor()) zwracać domyślny wzorzec all-false, aby wywołujący nie musiał sprawdzać zakresu,
/// - [metadata.meta-data.8~1] przechowywać informację o przerwach w transmisji danych jako osobne wpisy gap z licznikiem długości przerwy i wzorcem wszystkich pól ustawionych na null,
/// - [metadata.meta-data.9~1] realizować maszynę detekcji przerw transmisji przejętą od storage: po skonfigurowaniu (configureGapDetection())
///   pierwsze nullFillCount kolejnych rekordów all-null przepuszczać do fizycznego zapisu (faza nullfill), a dalsze
///   rekordy all-null pochłaniać (absorbAppend() zwraca true) akumulując długość oczekującej przerwy; pierwszy rekord
///   nie-null opróżnia oczekującą przerwę jako wpis gap i zeruje licznik fazy nullfill; sam stan maszyny
///   (liczniki nullfill/absorpcji, oczekująca przerwa) deleguje do obiektu GapDetector (gapDetector.hpp),
///   pozostawiając sobie zapis wpisu gap do indeksu,
/// - [metadata.meta-data.10~1] udostępniać flushPendingGap() zapisujące zaakumulowaną przerwę jako wpis gap (wywoływane przez storage także przy
///   zamykaniu magazynu),
/// - [metadata.meta-data.11~1] nie przechowywać znacznika czasu dla każdego rekordu ani żadnego innego; nagłówek pliku jest 8-bajtowym polem
///   zarezerwowanym, zapisywanym jako zero (do 2026-09-02 niósł czas utworzenia indeksu - pole wycofane),
/// - [metadata.meta-data.12~1] zwalniać własną pamięć przy niszczeniu obiektu.
///   Nietestowalne: brak publicznego pomiaru zwalnianej pamięci; cykle życia metaData sprawdza ut_metaData-valgrind i ut_metaData_usage-valgrind.
/// - [metadata.meta-data.13~1] przyjąć od obiektu storage informację o przerwie w transmisji danych (wraz z jej długością w jednostkach próbkowania) i zapisać ją jako wpis gap w indeksie,
/// - [metadata.meta-data.14~1] przyjąć od obiektu storage informację o rotacji pliku danych i wykonać rotację indeksu: przemianować obecny plik indeksu z rozszerzeniem .old/percounter, następnie stworzyć nowy, czysty plik indeksu (bez wpisu gap), a przy zamknięciu magazynu tylko odłączyć się od pliku,
/// - [metadata.meta-data.15~1] jeśli plik danych nie zrotował, przyjąć od obiektu storage informację o brakujących danych i dopisać odpowiedni wpis gap przed pierwszym nowym rekordem.
/// - [metadata.meta-data.16~1] przy udanym I/O zastępować przestarzały ostatni wpis przed dopisaniem kolejnych wpisów, jeśli segment
///   RLE został wciągnięty do pamięci w celu rozszerzenia (lazy overwrite),
/// - [metadata.meta-data.17~1] udostępniać flushCurrentEntry(), które przy poprawnej inicjalizacji przekazuje oczekujący segment RLE
///   do MetaIndexStore przez dopisanie albo nadpisanie ostatniego wpisu; metoda nie wykonuje fsync
///   ani nie potwierdza trwałości zapisu na nośniku,
///   Kontrola strukturalna: flushPendingEntry w metaData.cc i appendEntry/overwriteLast w metaIndexStore.cc nie wywołują fsync.
/// - [metadata.meta-data.18~1] umożliwiać wyczyszczenie całej zawartości indeksu (reset()) odpowiadające wywołaniu purge() w storage - usunięcie wszystkich wpisów (wraz z licznikami maszyny gap, lecz bez wyłączania skonfigurowanej detekcji) przy zachowaniu 8-bajtowego zarezerwowanego nagłówka pliku.
/// - [metadata.meta-data.19~1] udostępniać abandonFile() odłączające indeks od pliku (dalsze operacje I/O stają się no-opem) - wywoływane
///   przez storage dla magazynów dysponowalnych PRZED skasowaniem pliku .meta, aby destruktor (niejawny
///   flushCurrentEntry()) nie odtworzył właśnie usuniętego pliku.
/// - [metadata.meta-data.20~1] stanowić polimorficzną bazę dla wariantów zachowania wstrzykiwanych do storage: metody onRecordModified(),
///   getNullBitset() i reset() są wirtualne, aby wariant magazynu z plikiem cienia danych (storageShadow,
///   storageShadow.hpp) mógł kierować aktualizacje do cienia indeksu bez rozgałęzień w kodzie storage.
/// - [metadata.meta-data.21~1] po nieudanym zapisie pliku utrzymywać w pamięci komplet wzorców i ponawiać zapis przy następnych zmianach,
///   przy zamknięciu i przed rotacją, tak aby po zwolnieniu miejsca plik zawierał wszystkie rekordy,
/// - [metadata.meta-data.22~1] przez foldRecordsBefore() ograniczać indeks do rekordów zachowanych w magazynie; numeracja rekordów, łączna
///   ich liczba i wzorce rekordów zachowanych pozostają bez zmian,
/// - [metadata.meta-data.23~1] w trybie tylko do odczytu wczytywać indeks i odłączać się od pliku: nie tworzyć go, nie zmieniać ani nie uzupełniać,
/// - [metadata.meta-data.24~1] utworzony z kInMemoryIndex zwracać te same wzorce, przerwy i segmenty co indeks z plikiem po tych samych
///   operacjach, bez żadnego I/O; stan znika razem z obiektem.
/// @note appendEntry(), overwriteLast() i saveHeader() nie propagują błędów I/O; flushCurrentEntry()
///       aktualizuje stan w pamięci bez potwierdzenia zapisu, więc nie gwarantuje odtworzenia po awarii.
/// @note Indeks przechowuje metadane o wartościach null niezależnie od binarnej zawartości rekordów w storage.
/// @note Wpisy gap są markerami przerw transmisji danych między rekordami i nie są wliczane do numeracji logicznych rekordów zwracanej przez totalRecords().
/// @note Interfejs klasy jest ograniczony do operacji potrzebnych do dopisywania, modyfikacji, odczytu i trwałego utrzymania indeksu null.
/// @note Instancja z pustą ścieżką pliku jest wariantem inertnym (bez persystencji) - storage wstrzykuje ją dla
///       źródeł deklarowanych (BINFILE/DEVICE/TEXTSOURCE), które nie utrzymują indeksu null.
/// @note Klasa pełni rolę koordynatora spinającego wydzielone jednostki: format wpisu definiuje IndexRecord
///       (indexRecord.hpp), persystencję pliku .meta realizuje MetaIndexStore (metaIndexStore.hpp), stan detekcji
///       przerw GapDetector (gapDetector.hpp), a operacje na segmentach RLE - splitSegment()/sumNonGapRecords()
///       (rleSegment.hpp); przy metaData pozostaje polityka RLE (lazy overwrite, DiskTailState) i numeracja rekordów.

class metaData {
 public:
  // ── Nested types ───────────────────────────────────────────────────

  /// @brief Alias kept for source compatibility - the type now lives standalone (indexRecord.hpp).
  using IndexRecord = rdb::IndexRecord;

  // ── Construction / destruction ──────────────────────────────────────

  /// @brief Construct meta index for the given descriptor.
  ///
  /// If the meta file already exists, its contents are deserialized
  /// into the in-memory index (loadIndex).
  /// @param descriptor  descriptor of the indexed data stream
  /// @param metaFilePath path of the file to save/load the meta index
  /// @param readOnly     indeks archiwum rotacji: tylko odczyt, brak pliku to indeks bez rekordow
  explicit metaData(const Descriptor &descriptor, std::string metaFilePath, bool readOnly = false);

  /// @brief Indeks bez pliku, dla strumieni, ktorych dane tez nie trafiaja na dysk (#711).
  metaData(const Descriptor &descriptor, InMemoryIndex /*inMemory*/);

  /// @brief Destructor – flushes the pending entry to file.
  virtual ~metaData();

  // ── Core update interface ──────────────────────────────────────────

  /// @brief Notify the meta index that the record at @p recordIndex has been modified.
  ///
  /// If the new null bit-set differs from the original, the RLE segment
  /// containing the record is split accordingly.
  /// @param recordIndex position of the modified record in the stream
  /// @param nullBitset  new null bit-set pattern of the modified record
  /// @return Errc::Logic if recordIndex >= totalRecords() - the data file holds a record the index
  ///         does not know (e.g. a .meta removed or truncated behind the engine's back)
  /// @note Virtual: the shadow-aware variant (storageShadow) records the change
  ///       as a shadow override instead of rewriting the main index.
  [[nodiscard]] virtual Result<> onRecordModified(size_t recordIndex, const std::vector<bool> &nullBitset);

  /// @brief Notify the meta index that a record has been appended.
  ///
  /// If the null bit-set of the new record matches the pattern of the
  /// last entry the counter is incremented; otherwise the current entry
  /// is committed and a new entry is started with count = 1.
  /// @param nullBitset bit pattern indicating which fields are null
  void onRecordAppended(const std::vector<bool> &nullBitset);

  /// @brief Liczba wpisow, od ktorej foldRecordsBefore() moze cokolwiek scalic - tani warunek na goracej sciezce zapisu.
  [[nodiscard]] bool foldable() const { return store_.entryCount() >= MetaIndexStore::kMinFoldedEntries; }

  /// @brief Scala wpisy rekordow sprzed @p firstRetained, ktorych magazyn juz nie trzyma (RETENTION, pierscien MEMORY).
  void foldRecordsBefore(size_t firstRetained);

  // ── Query interface ────────────────────────────────────────────────

  /// @brief Retrieve the null bit-set for the record at @p recordIndex.
  /// @param recordIndex global position of the record in the stream
  /// @return null bit-set (one bit per descriptor field, true = null)
  /// @pre recordIndex < totalRecords(); a violation is a broken invariant (RDB_ASSERT, rdb::fatal)
  /// @note Virtual: the shadow-aware variant (storageShadow) returns the shadow override when one exists.
  virtual std::vector<bool> getNullBitset(size_t recordIndex) const;

  /// @brief Null bit-set for @p recordIndex with a safe default for untracked records.
  ///
  /// Returns getNullBitset(recordIndex) when the record is tracked by the index,
  /// otherwise an all-false bit-set of descriptor size. Lets storage::read() apply
  /// null metadata without range checks.
  std::vector<bool> nullBitsetFor(size_t recordIndex) const;

  /// @brief Total number of records tracked by the meta index
  ///        (sum of recordCount across all committed entries + pending entry).
  size_t totalRecords() const;

  /// @brief All RLE segments: committed (on-disk) entries followed by the pending
  ///        in-memory entry if it is non-empty. Use this for inspection and testing.
  std::vector<IndexRecord> segments() const;

  // ── Transmission-gap interface ─────────────────────────────────────

  /// @brief Mark a transmission gap at the current position.
  ///
  /// Commits the pending entry and inserts a gap marker with all-null
  /// bitset and recordCount equal to the gap duration (in rInterval units)
  /// so that downstream consumers can detect a discontinuity.
  /// The gap entry itself does not consume a record index; it serves as
  /// a marker between records.
  /// @param gapDuration number of missed sampling intervals (default: 1)
  void onTransmissionGap(size_t gapDuration = 1);

  /// @brief Check whether a gap marker exists right before @p recordIndex.
  /// @param recordIndex global position of the record to check
  /// @return true if a gap marker is positioned immediately before this record
  /// @note For recordIndex == 0, returns false (no gap before first record)
  bool isGapBefore(size_t recordIndex) const;

  // ── Gap-detection state machine (przejęte od storage) ─────────────

  /// @brief Enable automatic gap detection driven by consecutive all-null appends.
  ///
  /// Before a gap starts accumulating, @p nullFillCount all-null records pass
  /// through to physical storage (nullfill phase, R17).
  /// @param nullFillCount number of nullfill records written before a gap is marked (default: 2)
  void configureGapDetection(int nullFillCount = 2);

  /// @brief Whether configureGapDetection() was called.
  [[nodiscard]] bool gapDetectionEnabled() const { return gapDetector_.enabled(); }

  /// @brief Feed an appended record's null bit-set into the gap-detection machine.
  ///
  /// Returns true when the record was absorbed into the pending gap (all-null
  /// beyond the nullfill phase) - the caller must NOT write it to storage.
  /// A non-null record flushes the pending gap and resets the nullfill counter.
  /// No-op returning false when gap detection is not configured.
  bool absorbAppend(const std::vector<bool> &nullBitset);

  /// @brief Flush the accumulated pending gap (if any) as a gap entry.
  ///
  /// Called on a non-null record and by storage before the index is destroyed.
  void flushPendingGap();

  // ── Lifecycle interface ────────────────────────────────────────────

  /// @brief Check whether the index is empty (no records registered).
  /// @return true if totalRecords() == 0
  bool isEmpty() const;

  /// @brief Rotate the meta index file: rename current to .old<percounter>, reset to initial state.
  ///
  /// Przy zamknieciu storage przekazuje reopen=false: indeks jest zapisany i archiwizowany
  /// bez odtwarzania aktywnego pliku. Wariant z cieniem archiwizuje tez .meta.shadow.
  /// Domyslne reopen=true przygotowuje nowy pusty indeks do dalszego zapisu.
  /// Po bledzie rotacji nie resetuje indeksu; z reopen=true zwraca blad IO.
  /// If percounter < 0, the rename is skipped and the index is simply reset.
  /// @param percounter rotation counter (same suffix used for data file rotation)
  [[nodiscard]] virtual Result<> rotate(int percounter, bool reopen = true);

  /// @brief Clear all index data and reset to initial state.
  ///
  /// Removes all committed entries, resets the pending entry and the
  /// gap-detection counters.
  /// The meta file is rewritten with only the reserved header.
  /// @note Virtual: the shadow-aware variant (storageShadow) also discards the shadow index.
  virtual void reset();

  /// @brief Flush the pending RLE entry to disk immediately.
  ///
  /// Normally the pending entry is committed lazily (on pattern change,
  /// gap, or destructor). Call this after every write() to guarantee that
  /// null metadata survives a crash or a second storage reader opening
  /// the same file.
  void flushCurrentEntry();

  /// @brief Detach the index from its backing file so no further disk I/O occurs.
  ///
  /// Call before removing a disposable storage's meta file: without this, the destructor's
  /// implicit flushCurrentEntry() would recreate the just-deleted file (appendEntry() opens
  /// with ios::app, which creates a missing file).
  /// @note Virtual: the shadow-aware variant (storageShadow) detaches the shadow index as well.
  virtual void abandonFile();
  [[nodiscard]] virtual const std::optional<Error> &initializationError() const { return store_.initializationError(); }

 private:
  /// @brief State of the lazy-overwrite optimisation for the last on-disk RLE entry.
  ///
  /// Invariant:
  ///   dirty == false, committedCount == 0  →  no tracked last entry (initial / after reset)
  ///   dirty == false, committedCount  > 0  →  on-disk tail is valid; may be re-absorbed on same-pattern append
  ///   dirty == true                        →  on-disk tail is stale; must overwrite before next append
  /// Obiekt klasy DiskTailState powinien:
  /// - [metadata.disk-tail-state.1~1] rozpoczynać i po reset pozostawać w stanie bez śledzonego wpisu: committedCount równe 0 i dirty wyłączone.
  /// - [metadata.disk-tail-state.2~1] przez markWritten(n) zapamiętywać liczbę rekordów ostatniego wpisu zapisanego na dysk i oznaczać ten wpis jako aktualny.
  /// - [metadata.disk-tail-state.3~1] przez markDirty oznaczać wpis na dysku jako nieaktualny i zerować committedCount, tak aby shouldOverwrite zwracało prawdę do kolejnego markWritten lub reset.
  /// - [metadata.disk-tail-state.4~1] przez clearPending zerować committedCount bez zmiany znacznika dirty.
  /// - [metadata.disk-tail-state.5~1] zwracać z shouldOverwrite wartość dirty, a z hasPending prawdę wyłącznie przy dodatnim committedCount.
  /// - [metadata.disk-tail-state.6~1] nie wykonywać żadnego I/O; decyzję o nadpisaniu lub dopisaniu wpisu podejmuje metaData.
  ///   Nietestowalne: własność strukturalna prywatnego DiskTailState; kontrola jego definicji w tym nagłówku: tylko pola, przypisania i zapytania noexcept, bez I/O.
  struct DiskTailState {
    size_t committedCount{0};  ///< recordCount of the last entry written to disk (0 = none)
    bool dirty{false};         ///< on-disk tail entry is stale; must overwrite, not append

    void reset() noexcept {
      committedCount = 0;
      dirty          = false;
    }
    void markWritten(size_t n) noexcept {
      committedCount = n;
      dirty          = false;
    }
    void markDirty() noexcept {
      dirty          = true;
      committedCount = 0;
    }
    void clearPending() noexcept { committedCount = 0; }
    [[nodiscard]] bool shouldOverwrite() const noexcept { return dirty; }
    [[nodiscard]] bool hasPending() const noexcept { return committedCount > 0; }
  };

  void createNullBitsetTemplate();
  void flushPendingEntry();  ///< zapis pending entry bez sprawdzania stanu inicjalizacji - sprawdza wywolujacy
  void loadIndex();          ///< odtwórz stan jak po flushu, bez modyfikacji pliku

  /// @brief Locate the RLE segment and offset within it for a given global record index.
  /// @return {segment index in committed entries (nullopt = currentEntry_), offset within segment}
  std::pair<std::optional<size_t>, size_t> locateRecord(size_t recordIndex) const;

  MetaIndexStore store_;                       ///< raw .meta file I/O (header + committed entries)
  std::shared_ptr<Descriptor> descriptorRef_;  ///< descriptor of the indexed data stream
  size_t committedRecordCount_{0};             ///< cached total records in committed entries on disk
  DiskTailState tail_{};                       ///< lazy-overwrite state for the last on-disk entry
  IndexRecord currentEntry_;                   ///< accumulator for the pending (not yet committed) RLE run
  GapDetector gapDetector_;                    ///< nullfill/absorb state machine (przejęte od storage)
};  // class metaData

}  // namespace rdb
