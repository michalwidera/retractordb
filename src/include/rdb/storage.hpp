#pragma once

#include <cstdint>
#include <memory>  // std::unique_ptr
#include <string>
#include <utility>
#include <vector>

#include <boost/rational.hpp>

#include "descriptor.hpp"
#include "error.hpp"
#include "fainterface.hpp"
#include "memoryStore.hpp"
#include "metaData.hpp"
#include "payload.hpp"
#include "sourceBuffer.hpp"
#include "storagePaths.hpp"

namespace rdb {

class binaryDeviceRO;
class hostQueueRO;

/// @brief Wynik odczytu rekordu.
///
/// Prawdziwa awaria odczytu (blad wejscia-wyjscia, zrodlo deklarowane czytane wprost) wraca jako
/// blad Result; ReadStatus opisuje wylacznie odczyty UDANE. Historia: do 2026-09-23 read() i
/// revRead() zwracaly `bool` o JEDNEJ mozliwej wartosci: kazda prawdziwa
/// awaria konczyla sie FatalError i nie wracala, a jedyna awaria odwracalna - brak rekordu - wracala
/// jako `true` z pamiecia wyzerowana i jawnie oznaczona jako NIE-null. Trzy miejsca obslugi bledu
/// u wolajacych byly przez to martwe, a najgorzej konczylo sie to w reduktorze: zamiast pominac
/// brakujacy rekord, skladal do MIN/MAX/SUM/AVG sfalszowane zero.
///
/// Rekord nieistniejacy jest wartoscia NIEOKRESLONA, nie zerem - dlatego towarzyszy mu payload
/// all-null, tak samo jak w dataModel::fetchForward, ktory te konwencje stosuje od dawna. Dzieki
/// temu wlacza sie pochlanianie NULL-i i wolajacy, ktory statusu nie sprawdzi, dostaje wartosc
/// nieokreslona zamiast zera udajacego dane.
enum class ReadStatus : std::uint8_t {
  Ok,           ///< rekord odczytany ze zrodla, bufora albo wydany w stanie HOLD
  NoSuchRecord  ///< rekordu nie ma; payload jest all-null, a wolajacy ma go POMINAC
};

/// @brief Wynik zapisu rekordu.
///
/// Do 2026-10-03 write() zwracalo `bool` o JEDNEJ mozliwej wartosci: od 7054eb5f kazda awaria
/// akcesora konczy sie FatalError i nie wraca, wiec `result == 0` bylo zawsze prawda. xtrdb
/// odwracal ten bool i po kazdym udanym `write n` meldowal `error` (E-02, #269).
///
/// Jedyna awaria odwracalna to zapis do zrodla deklarowanego, ktore jest tylko do odczytu: akcesor
/// odmawia ENOTSUP, zanim cokolwiek zapisze, wiec licznik rekordow i indeks metadanych zostaja
/// nietkniete. Inna awaria wraca jako blad Result; silnik zatrzymuje przetwarzanie, aby czesciowy zapis
/// nie rozjechal recordsCount_ z count().
enum class WriteStatus : std::uint8_t {
  Ok,       ///< rekord dopisany, nadpisany albo pochloniety przez detekcje gap (rozliczony jako przerwa)
  ReadOnly  ///< magazyn jest zrodlem deklarowanym; nic nie zapisano
};

/// @brief Warstwa koordynująca Descriptor, payload i FileInterface dla odczytu oraz zapisu rekordów.
///
/// Obiekt klasy storage powinien:
/// - [storage.storage.1~1] utrzymywać Descriptor oraz powiązane obiekty payload używane do odczytu, zapisu i buforowania danych,
/// - [storage.storage.2~2] delegować wyliczanie i spójność ścieżek plików magazynu (deskryptor .desc, plik danych, indeks .meta)
///   do obiektu StoragePaths (storagePaths.hpp), łącznie z relokacją wg pola REF deskryptora
///   oraz kasowaniem plików magazynów dysponowalnych; pliki cienia danych i segmenty retencji kasuje przez FileInterface::discard(),
///   tak że po magazynie dysponowalnym nie zostaje żaden jego plik,
/// - [storage.storage.3~1] tworzyć odpowiednią implementację FileInterface na podstawie konfiguracji i typu magazynu zakodowanego w Descriptor,
///   delegując samo odwzorowanie typu magazynu na konkretną klasę akcesora oraz dobór wariantu indeksu metadanych
///   do fabryki (accessorFactory.hpp) - storage zna wyłącznie abstrakcyjny FileInterface,
///   Kontrola strukturalna: initializeAccessor i makeMetaIndex w storage.cc delegują wybór do fabryki.
/// - [storage.storage.4~1] zarządzać plikiem deskryptora oraz inicjalizacją właściwego magazynu danych; odczyt, zapis
///   i weryfikację zgodności pliku .desc delegować do funkcji descriptorIO (descriptorIO.hpp),
/// - [storage.storage.5~1] udostępniać odczyt i zapis rekordów przez logiczne indeksy rekordów, mapowane wewnętrznie na pozycje właściwe dla accessor_,
/// - [storage.storage.6~1] delegować całość metadanych null i gap do wstrzykniętego obiektu metaData, którego wariant jest wybierany
///   przy attachStorage(): storageShadow gdy accessor utrzymuje plik cienia danych (FileInterface::hasShadow()),
///   bazowy metaData dla pozostałych zapisywalnych, wariant inertny (pusta ścieżka pliku) dla źródeł
///   deklarowanych - dzięki temu write()/read() nie zawierają rozgałęzień zależnych od wariantu magazynu,
/// - [storage.storage.7~1] traktować posiadanie pliku cienia danych i posiadanie metaindeksu jako niezależne własności magazynu:
///   plik cienia zachowuje oryginalną, zarejestrowaną zawartość danych (aktualizacje trafiają do cienia aż do
///   merge), a metaindeks pozwala uwzględnić wartości null oraz przerwy w transmisji,
/// - [storage.storage.8~1] dla źródeł deklarowanych tylko do odczytu obsługiwać odczyt bieżącego rekordu oraz opcjonalny bufor historii,
///   delegując komorę bieżącego rekordu, fizyczny odczyt ze źródła i bufor historii do obiektu SourceBuffer
///   (sourceBuffer.hpp); storage zachowuje decyzje o wartościach zastępczych i stan bufferState,
/// - [storage.storage.9~1] wspierać czyszczenie magazynu i odpowiadającego mu indeksu metadanych przez purge() lub reset(),
/// - [storage.storage.10~1] umożliwiać konfigurację interwału próbkowania oraz liczby rekordów nullfill poprzedzających oznaczenie gap;
///   samą maszynę detekcji gap (nullfill/absorpcja/flush) realizuje metaData,
/// - [storage.storage.11~1] przy starcie wyznaczać przerwę w transmisji danych (wynikającą z niedziałania systemu) jako liczbę interwałów próbkowania, które upłynęły od ostatniego zapisu pliku danych do momentu startu, i przekazywać ją do obiektu indeksu metadanych w celu zarejestrowania jako wpis gap,
/// - [storage.storage.12~2] przy zamknieciu rotowac indeks metadanych pod tym samym numerem .old<percounter> co dane,
///   a przy otwarciu pustego magazynu z deskryptorem wolajacego (start planu) usuwac osierocony indeks pozostawiony
///   przez starsza wersje; otwarcie na podstawie samego pliku .desc niczego nie usuwa,
/// - [storage.storage.13~1] po dopisaniu rekordu przekazywać indeksowi metadanych FileInterface::firstRetained(), tak aby rozmiar .meta
///   zależał od liczby rekordów zachowanych przez retencję, a nie od liczby wszystkich zapisanych,
/// - [storage.storage.14~1] gdy przy otwarciu indeks metadanych opisuje inną liczbę rekordów niż dane, otwierać magazyn do odczytu,
///   podawać obie liczby przez indexWarning() i odrzucać write() z Errc::Config aż do udanego purge(); dla MEMORY, którego danych
///   nie ma na dysku, odrzucać zapis tak samo, ale bez ostrzeżenia,
/// - [storage.storage.15~1] przez openArchive() otwierać pliki rotacji `<nazwa>.old<N>` razem z ich indeksem i cieniami, na podstawie
///   istniejącego deskryptora, wyłącznie do odczytu: nie tworzyć, nie zmieniać ani nie usuwać żadnego pliku, a write() i purge()
///   odrzucać z Errc::Config; brak danych archiwum kończy otwarcie błędem,
/// - [storage.storage.16~1] podawać przez firstRetained() indeks najstarszego rekordu, który da się jeszcze odczytać: dla źródła
///   deklarowanego z bufora historii, dla pozostałych magazynów z FileInterface::firstRetained(); getRecordsCount() i indeksy
///   rekordów pozostają liczone od początku strumienia,
/// - [storage.storage.17~1] przez rotatedFiles() podawać wszystkie pliki, którym zamknięcie magazynu nada nazwę archiwum: dane, cień
///   i segmenty z akcesora oraz indeks metadanych z cieniem, a dla źródła deklarowanego, MEMORY, magazynu dysponowalnego
///   i otwartego bez rotacji pustą listę; przez setRotationNumber() zmieniać numer archiwum wszystkich tych plików naraz.
///
/// @note Klasa sama nie implementuje fizycznego formatu magazynu; deleguje operacje I/O do accessor_.
/// @note Semantyka nullfill i gap dotyczy tylko ścieżki zapisu z włączonym mechanizmem gap detection (configureGapDetection()).

class storage {
  std::unique_ptr<FileInterface> accessor_;
  std::unique_ptr<rdb::payload> storagePayload_;
  SourceBuffer buffer_;  ///< komora bieżącego rekordu i historia dla źródeł deklarowanych

  bool isDisposable_   = false;  // if true - storage and descriptor will be deleted after use
  bool refFromCaller_  = false;  // REF pochodzi od wolajacego (plan, schemat), nie wylacznie z wczytanego .desc
  bool isOneShot_      = false;  // if false - storage will be looped when end is reached
  bool isHold_         = false;  // if true - no processing until first query appear
  bool writeRefused_   = false;  // archiwum albo indeks niezgodny z danymi (writeRefusal())
  size_t recordsCount_ = 0;
  StoragePaths paths_;
  std::string storageType_;
  int percounter_ = -1;

  boost::rational<int> rInterval_{1};  ///< sampling interval for time calculations

  [[nodiscard, gnu::cold]] Error writeRefusal() const;
  void detectStartupState();  ///< detect rotation or startup gap after meta index is ready
  [[nodiscard]] Result<> attachStorage();

  /// Cztery niezmienniki, ktorych zlamanie znaczy uzycie magazynu przed attachDescriptor().
  /// Szybka sciezka inline: wolajacy (read, revRead, write - kazdy rekord) placa jedna galaz, a
  /// Result<> sukcesu znika po wklejeniu. Tresc bledu buduje zimne notPrepared().
  [[nodiscard]] Result<> requirePrepared() const {
    if (!descriptor.empty() && accessor_ && storagePayload_ && metaData_) [[likely]]
      return {};
    return notPrepared();
  }
  [[nodiscard, gnu::cold]] Result<> notPrepared() const;
  [[nodiscard]] Result<> initializeAccessor();

  /// @brief Czy magazyn trzyma dane w pamięci, a nie na dysku (polityka TYPE deskryptora).
  ///
  /// Rozróżnienie potrzebne sondzie materializacji (K6): plan z `SUBSTRAT 'memory'`
  /// nie może raportować objętości, której nigdy nie zapisał na dysk.
  [[nodiscard]] bool isMemoryBackedStorage() const;

  /// Rola strumienia dla sondy logicznych zapisów (K23): substrat to materializowany
  /// podplan, strumień publiczny wchodzi do mianownika metryki. `storage` sam tego nie
  /// wie - `isSubstrat` należy do planu, więc rolę ustawia właściciel przy konstrukcji.
  bool isSubstrate_ = false;

  /// Kanoniczna szerokość rekordu, liczona raz i pamiętana: iteracja po polach przy każdym
  /// zapisie obciążałaby budżet slotu, który mierzy sonda E1. Zero = jeszcze nie liczona.
  ///
  /// Pamiętana tu, a nie w funkcji pomocniczej: metoda poza `if constexpr` miałaby ciało
  /// kompilowane w KAŻDYM buildzie i zostawiała w `storage.cc.o` odwołanie do
  /// `probe::canonicalRecordBytes` także przy wyłączonej sondzie. Sprawdzone `nm`.
  std::size_t canonicalRecordBytes_ = 0;

  std::unique_ptr<rdb::metaData> metaData_;

  /// Memory Store magazynu MEMORY, jesli wolajacy podal wlasny; nullptr znaczy instancje domyslna
  /// procesu. Przekazywany do makeAccessor przy budowie akcesora - patrz memoryStore.hpp.
  /// Dla pozostalych typow magazynu bez znaczenia.
  MemoryStore *memory_ = nullptr;

  storage(StoragePaths paths, std::string_view storageType, bool oneShot, bool isHold, int percounter, MemoryStore *memory);

 public:
  storage() = delete;

  /// Jedyna droga do magazynu. Zla konfiguracja (pusty identyfikator, katalog :STORAGE, ktorego
  /// nie ma) wraca jako Errc::Config, zanim obiekt powstanie - wiec destruktor magazynu
  /// disposable nie ma czego kasowac. Dawny konstruktor rzucal ConfigError z listy inicjalizacyjnej.
  [[nodiscard]] static Result<std::unique_ptr<storage>> create(std::string_view qryID,                    //
                                                               std::string_view fileName,                 //
                                                               std::string_view storageParam,             //
                                                               std::string_view storageType = "DEFAULT",  //
                                                               bool oneShot                 = false,      //
                                                               bool isHold                  = false,      //
                                                               int percounter               = -1,         //
                                                               MemoryStore *memory          = nullptr     //
  );
  /// @brief Archiwum rotacji `<fileName>.old<number>` do odczytu. Deskryptor musi istniec; wolac attachDescriptor() bez argumentu.
  [[nodiscard]] static Result<std::unique_ptr<storage>> openArchive(std::string_view qryID, std::string_view fileName,
                                                                    int number, std::string_view storageParam,
                                                                    std::string_view storageType = "DEFAULT");
  storage(const storage &)            = delete;
  storage &operator=(const storage &) = delete;
  virtual ~storage();

  Descriptor descriptor;

  sourceState bufferState{sourceState::empty};  // ? test lock

  /// @return sukces albo powod odmowy: odczyt deskryptora (CorruptDescriptor tresc jak w
  ///         tryLoadDescriptorFile), niezgodnosc schematu albo brak deskryptora (Config), zapis .desc
  ///         lub otwarcie magazynu (IO).
  [[nodiscard]] Result<> attachDescriptor(const Descriptor *descriptor = nullptr);

  /// @brief Oznacz magazyn jako materializowany podplan (substrat) dla sondy K23.
  ///
  /// Bez tego sonda logicznych zapisów nie odróżni zapisu pośredniego od publicznego
  /// wyniku, a metryka pierwotna H9 wymaga obu wielkości rozdzielnie. Setter jest
  /// w nagłówku, żeby w buildzie bez sondy nie powstał osobny symbol w bibliotece.
  void markAsSubstrate(const bool value) { isSubstrate_ = value; }

  [[nodiscard]] Result<WriteStatus> write(size_t recordIndex = std::numeric_limits<size_t>::max());

  [[nodiscard]] Result<ReadStatus> revRead(size_t recordIndexFromBack, uint8_t *destination = nullptr);
  /// @brief Rekord, ktory revRead(recordIndexFromBack) wpisalby do payloadu magazynu, bez tej kopii.
  ///
  /// Rekord z historii zrodla deklarowanego jest zwracany wprost z bufora; kazdy inny przypadek
  /// (magazyn plikowy, hold, odczyt biezacy w stanie flux, brak rekordu) idzie przez revRead().
  /// nullptr = status inny niz Ok. Wskaznik wazny do nastepnego odczytu z tego magazynu.
  [[nodiscard]] Result<const payload *> revPeek(size_t recordIndexFromBack);
  /// Errc::Config dla zrodla deklarowanego (czyta sie je przez revRead), Errc::IO dla nieudanego odczytu.
  [[nodiscard]] Result<ReadStatus> read(size_t recordIndexFromFront, uint8_t *destination = nullptr);
  void fire();
  [[nodiscard]] Result<> purge();

  /// @brief Mark a transmission gap at the current position.
  ///
  /// Indicates a discontinuity in the data stream. This is recorded in the meta index
  /// for later detection and handling. The gap is inserted as a marker entry.
  /// @note The gap is marked in the meta index; actual data storage is unaffected.
  void markTransmissionGap(size_t gapDuration = 1);

  /// @brief Check if there is a transmission gap before the given record.
  /// @param recordIndex global position of the record
  /// @return true if a gap marker exists immediately before this record
  [[nodiscard]] bool hasGapBefore(size_t recordIndex) const;

  /// @brief Check if the meta index is empty (no records tracked).
  /// @return true if neither storage nor meta index contain any records
  [[nodiscard]] bool isMetaIndexEmpty() const;

  /// Payload magazynu. Istnieje po kazdym udanym attachDescriptor(); wolanie wczesniej to blad w
  /// kodzie wolajacego (RDB_ASSERT), nie stan, ktory trzeba obslugiwac.
  std::unique_ptr<rdb::payload>::pointer getPayload();

  /// Archiwum nigdy nie jest dysponowalne: jego .desc nalezy tez do zywego strumienia i pozostalych archiwow.
  void setDisposable(bool value);
  /// @brief Czy to archiwum rotacji z openArchive(), czyli magazyn tylko do odczytu.
  [[nodiscard]] bool isArchive() const { return paths_.archive() >= 0; }

  /// @brief Ostrzezenie dla czlowieka, gdy indeks opisuje inna liczbe rekordow niz dane; pusty napis = zgodne.
  ///
  /// Magazyn tylko je podaje: wypisuje je xtrdb (stderr) i wiazanie Pythona (UserWarning).
  [[nodiscard]] std::string indexWarning() const;

  /// @brief Sciezka indeksu metadanych otwartego magazynu, takze archiwum i pliku spod REF.
  [[nodiscard]] const std::string &metaIndexFile() const { return paths_.metaIndexFile(); }

  /// @brief Pliki pod nazwami roboczymi, ktorym zamkniecie nada przyrostek `.old<N>`.
  [[nodiscard]] std::vector<std::string> rotatedFiles() const;

  /// @brief Zmienia numer archiwum magazynu otwartego z rotacja; ujemny zostawia jego pliki pod nazwami roboczymi.
  void setRotationNumber(int number);

  /// @brief Katalogi spoza katalogu magazynu, do których REF z wczytanego `.desc` może przenieść
  ///        zapisywalny plik danych (`storage.ref_dirs`, #278). Wołać przed attachDescriptor().
  void allowRefDirs(std::vector<std::string> dirs) { paths_.allowRefDirs(std::move(dirs)); }

  void releaseOnHold();
  [[nodiscard]] size_t getRecordsCount() const;
  /// @brief Indeks najstarszego rekordu do odczytania; równy getRecordsCount(), gdy nie ma żadnego.
  [[nodiscard]] size_t firstRetained() const;
  [[nodiscard]] bool descriptorFileExist() const;

  /// @brief Rekord historii źródła deklarowanego (0 = najnowszy) bez mutacji bieżącego payloadu.
  [[nodiscard]] const payload &history(size_t recordIndexFromBack) const { return buffer_.history(recordIndexFromBack); }

  /// @brief Liczba rekordów dostępnych w historii bufora źródła deklarowanego.
  [[nodiscard]] size_t historySize() const { return buffer_.size(); }
  [[nodiscard]] size_t historyCapacity() const { return buffer_.capacity(); }

  [[nodiscard]] bool isDeclared() const;

  /// @brief Czy źródło deklarowane wyczerpało wejście (patrz FileInterface::exhausted()).
  ///
  /// Pytanie ma sens wyłącznie dla źródeł czytanych bez zawijania; magazyny zapisywalne
  /// i źródła zawijane zawsze odpowiadają false.
  [[nodiscard]] bool sourceExhausted() const { return accessor_ != nullptr && accessor_->exhausted(); }

  /// @brief Akcesor źródła DEVICE dla fazy DEVICE (rdb::awaitRecords, #347); nullptr dla każdego innego magazynu.
  [[nodiscard]] binaryDeviceRO *deviceSource() const;

  /// @brief Kolejka źródła HOST dla fasady osadzenia (#718); nullptr dla każdego innego magazynu.
  [[nodiscard]] hostQueueRO *hostSource() const;

  void setCapacity(int capacity);
  void cleanPayload(uint8_t *destination = nullptr);

  /// @brief Configure sampling interval and nullfill length for gap detection.
  ///
  /// When set, write() will automatically detect transmission gaps based on
  /// consecutive all-null records from the source. Before a gap marker is registered,
  /// nullFillCount null/fallback records are written to storage and the meta index,
  /// satisfying R17.
  /// @param rInterval     sampling interval (e.g. 1/10 = 100ms)
  /// @param nullFillCount number of nullfill records to write before marking a gap (default: 2)
  void configureGapDetection(boost::rational<int> rInterval, int nullFillCount = 2);

  /// @brief Return the current sampling interval configured in storage.
  [[nodiscard]] boost::rational<int> getSamplingInterval() const;

  // technical function - for unit tests
  [[nodiscard]] Result<> resetForUnitTest();
};
}  // namespace rdb
