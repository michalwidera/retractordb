#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/rational.hpp>

#include "rdb/descriptor.hpp"
#include "rdb/embed/storageGuard.hpp"
#include "rdb/error.hpp"
#include "rdb/facchost.hpp"
#include "rdb/memoryStore.hpp"
#include "rdb/payload.hpp"
#include "rdb/storage.hpp"

/// Fasada osadzenia (#446): jedno miejsce na polityke CYKLU ZYCIA instancji silnika w procesie
/// hosta, zeby kazdy binding (dzis Python) nie wymyslal jej po swojemu.
///
/// Naglowek celowo NIE wlacza niczego z src/retractor/lib: plan, kompilator, model danych i os
/// czasu siedza za wskaznikiem do typu niekompletnego (Plan), wiec konsument fasady nie kompiluje
/// naglowkow silnika, ktorych nie uzywa.
namespace rdb::embed {

/// Jedna instancja silnika w procesie hosta.
///
/// Usluga buduje swoj stan RAZ, wiec "stan procesu" i "stan silnika" sa w niej nieodroznialne.
/// Notatnik buduje go przy kazdym uruchomieniu komorki i wtedy ta roznica staje sie bledem - dwie
/// komorki dzielily pamiec magazynu MEMORY po samej nazwie strumienia, nic o sobie nie wiedzac.
///
/// Plan wchodzi przez compile(), a jego wykonanie jest CIAGNIETE przez step() - jeden slot na
/// wywolanie, bez zegara sciennego, bez watku komunikacyjnego, bez terminala. Cialo slotu jest tym
/// samym, ktore wykonuje executorsm::run() (os czasu -> maska naleznych strumieni ->
/// dataModel::processRows); rozni sie tylko to, KTO wola i KIEDY.
///
/// Operacje zwracaja Result: odmowa planu lub API nie przerywa procesu. Blad w slocie
/// zatrzaskuje plan z pierwotna przyczyna; odczyty pozostaja dostepne do compile()/close().
/// Naruszenie niezmiennika przez rdb::fatal() konczy proces hosta zgodnie z jego handlerem.
///
/// @note Obiekt jest NIEPRZENOSNY i NIEKOPIOWALNY celowo. storage trzyma surowy wskaznik na
///       MemoryStore tego silnika; przeniesienie Engine przesunieloby Memory Store i zostawiloby kazdy
///       zbudowany magazyn ze wskaznikiem na pustke.
/// Obiekt klasy Engine powinien:
/// - [engine.engine.1~1] posiadać własny MemoryStore używany przez model planu i przez magazyny tworzone przez openStorage, tak aby strumienie MEMORY o tych samych nazwach w różnych instancjach nie współdzieliły danych.
/// - [engine.engine.2~1] zapewniać stabilny adres własnego MemoryStore przez wyłączenie kopiowania i przenoszenia Engine.
///   Sprawdzenie kompilacji: static_assert !is_copy_constructible/assignable i !is_move_constructible/assignable w test_embedEngine.cpp.
/// - [engine.engine.3~1] tworzyć instancję wyłącznie przez fabrykę create zwracającą Result, rozstrzygając OfflinePolicy z argumentów i jawnie wskazanej konfiguracji przed utworzeniem katalogu prywatnego, tak aby odmowa konfiguracji nie pozostawiała utworzonego katalogu.
///   Sprawdzenie kompilacji: static_assert !is_default_constructible w test_embedEngine.cpp.
/// - [engine.engine.4~1] przy tworzeniu bez storageDir zakładać prywatny katalog tymczasowy i przy niszczeniu instancji podejmować jego usunięcie po uzyskaniu blokady, pozostawiając katalog zajęty przez innego użytkownika magazynu.
/// - [engine.engine.5~1] zachowywać katalog prywatny po close dla ponownej kompilacji oraz pozostawiać katalog podany przez użytkownika po zniszczeniu Engine.
/// - [engine.engine.6~1] przed budową nowego planu zamykać poprzedni plan, a po odmowie compile pozostawać bez aktywnego planu.
/// - [engine.engine.7~1] przyjmować tekst RQL przez wspólną ścieżkę parsowania i kompilacji oraz publikować nowy plan dopiero po utworzeniu jego modelu danych i osi czasu.
///   Nietestowalne: moment publikacji po modelu i osi czasu sprawdzony strukturalnie w Engine::compile (plan_ = move(plan)); test nie wymusza kazdej odmowy fabryki modelu.
/// - [engine.engine.8~1] zgłaszać odmowę parsera jako Errc::Syntax, wewnętrzny błąd kompilatora jako Errc::Logic, a odmowę kompilatora, plan bez instrukcji lub bez strumieni oraz odmowę kontroli planu przed budową modelu, w tym brak katalogu dyrektywy STORAGE i źródło niewłaściwego rodzaju, jako Errc::Compile, a odmowę środowiskową tych kontroli jako Errc::IO.
///   Nietestowalne: wewnetrzny status kompilacji nie jest wymuszany przez publiczne Engine::compile; mapowanie isInternalCompilerError na Logic sprawdzone strukturalnie w engine.cc. Test granicy parsera: `PlanSource.parser_contains_internal_standard_and_unknown_exceptions`.
/// - [engine.engine.9~2] odrzucać dyrektywę ROTATION, źródła DEVICE spoza inputs oraz akcje reguł DUMP i SYSTEM jako Errc::Compile przed wykonaniem planu.
/// - [engine.engine.10~1] używać dyrektywy STORAGE z RQL przed domyślnym katalogiem instancji i udostępniać przez storageDir bezwzględną ścieżkę katalogu aktywnego planu, a bez planu domyślny katalog instancji.
/// - [engine.engine.11~2] przed wymianą artefaktów uzyskiwać wyłączną blokadę katalogu przez StorageGuard i utrzymywać ją do zamknięcia planu, sprawdzać ścieżki artefaktów oraz odrzucać źródła spoza inputs znajdujące się wewnątrz katalogu wyników.
/// - [engine.engine.12~1] odmawiać planu w katalogu zajętym przez inną instancję, także wskazanym dyrektywą STORAGE lub aliasem ścieżki, jako Errc::Config z EBUSY, bez wpływu na plan instancji trzymającej katalog.
/// - [engine.engine.13~1] odmawiać przejęcia katalogu zawierającego obce artefakty bez znacznika własności jako Errc::Compile, bez modyfikacji tych artefaktów.
/// - [engine.engine.14~1] przy planie korzystającym z katalogu innego niż własny domyślny katalog prywatny sprawdzać blokady usługi zgodnie z OfflinePolicy instancji.
/// - [engine.engine.15~2] odrzucać brak pliku źródłowego deklaracji spoza inputs jako Errc::IO z kodem systemowym zamiast zastępować brak wejścia rekordami NULL.
/// - [engine.engine.16~1] przy każdym compile, dopiero po uzyskaniu blokady katalogu i zakończeniu kontroli niezmieniających plików, usuwać deskryptory i metadane deklaracji oraz artefakty poprzedniego przebiegu planu, tak aby odmowa we wcześniejszej kontroli zachowywała poprzednie artefakty, a przyjęty plan czytał nowe źródła i liczył wyniki od początku.
///   Ograniczenie weryfikacji: odmowa po rozpoczeciu usuwania artefaktow nie zapewnia rollbacku.
/// - [engine.engine.17~2] udostępniać ostrzeżenia z ostatniej udanej kompilacji: o przestarzałych formach, każde z numerem wiersza planu, najpierw dla deklaracji FILE, potem dla notacji przyrostkowej, a na końcu z compiler::fieldNameWarnings, czyszcząc poprzednie ostrzeżenia przy rozpoczęciu kolejnego compile i nie publikując ostrzeżeń odrzuconego planu.
/// - [engine.engine.18~1] przy pierwszym step wykonać krok zerowy deklaracji, a następnie wykonywać po jednym slocie logicznej osi czasu przez model danych, bez oczekiwania na zegar ścienny i bez uruchamiania obsługi IPC lub terminala.
///   Nietestowalne: brak taktowania sciennego, IPC i terminala potwierdza przeglad Engine::stepPlan; embedding_boundary kontroluje stan procesu i zakonczenie, nie dowodzi braku IPC.
/// - [engine.engine.19~1] po udanym slocie zwracać jego kolejny indeks od zera, zwiększać slotsDone oraz udostępniać wymierny czas tego slotu przez time.
/// - [engine.engine.20~2] przy untilEof włączonym czytać źródła deklarowane bez zawijania, poza deklaracjami LOOP, które zawijają się dalej (#659), a po wykryciu w slocie końca któregokolwiek wejścia zwrócić indeks tego slotu z ważnymi wynikami, oznaczyć endOfInput i w kolejnych step zwracać nullopt bez dalszego przeliczania.
/// - [engine.engine.21~1] przy untilEof wyłączonym czytać źródła deklarowane z zawijaniem i nie kończyć planu z powodu końca wejścia, pozostawiając liczbę slotów pod kontrolą hosta.
/// - [engine.engine.22~1] zwracać obsługiwalne odmowy i błędy wykonania przez Result bez kończenia procesu hosta, zachowując kategorię i kod systemowy błędu przekazane przez warstwę, która go wykryła.
/// - [engine.engine.23~1] po błędzie Result z wykonania slotu oznaczać plan jako failed i odmawiać kolejnych kroków z kategorią, kodem systemowym i przyczyną pierwszego błędu oraz numerem slotu, w którym plan się zatrzymał, aż do compile lub close, pozostawiając możliwość odczytu dostępnych wyników.
/// - [engine.engine.24~1] udostępniać identyfikatory strumieni planu bez dyrektyw w kolejności wykonania, ich schematy, rozróżnienie deklaracji i wyników SELECT oraz liczniki zapisanych rekordów.
/// - [engine.engine.25~1] zwracać z schema wskaźnik do deskryptora magazynu strumienia, ważny do close lub kolejnego compile.
/// - [engine.engine.26~2] wyznaczać retainedFrom jako najstarszy nadal dostępny indeks postępujący, uwzględniając ograniczoną historię deklaracji, pojemność magazynów MEMORY i segmenty usunięte przez RETENTION na dysku.
/// - [engine.engine.27~1] zwracać z record niezależną kopię rekordu wraz z informacją NULL, odrzucając indeksy spoza zakresu od retainedFrom do liczby zapisanych rekordów jako Errc::Config i nie zużywając kolejnego rekordu źródła podczas odczytu historii deklaracji.
/// - [engine.engine.28~1] zwracać z project kopię wybranych elementów numerycznych jako wektor double w kolejności wierszy i wskazanych pól, odwzorowując NULL na NaN oraz odrzucając jako Errc::Config niepoprawne zakresy, indeksy pól i odczytane wartości nienumeryczne.
/// - [engine.engine.29~1] odmawiać operacji wymagających planu, gdy planu nie ma, oraz operacji wskazujących nieznany strumień przez Errc::Config.
/// - [engine.engine.30~1] wykonywać close idempotentnie, niszcząc model i magazyny przed zwolnieniem blokady katalogu oraz przywracając stan bez planu z zerowym licznikiem slotów i czasem oraz wyłączonymi endOfInput i failed.
///   Nietestowalne: kolejnosc niszczenia modelu przed guard wynika z odwrotnej kolejnosci pol Engine::Plan w engine.cc; brak dynamicznego punktu synchronizacji w destruktorach.
/// - [engine.engine.31~1] w buildzie z RDB_HOST_INPUT=ON czytać rekordy deklaracji wymienionych w inputs wyłącznie z pushRecords, dla każdego rodzaju źródła w planie (BINFILE, TEXTFILE, DEVICE), bez otwierania i bez sprawdzania ścieżki z planu; nazwę, która nie jest deklaracją planu, i limit mniejszy niż jeden rekord odrzucać jako Errc::Config, a LOOP, HOLD i DISPOSABLE na takiej deklaracji jako Errc::Compile.
/// - [engine.engine.32~1] w buildzie z RDB_HOST_INPUT=OFF odrzucać compile z niepustą listą inputs jako Errc::Config z nazwą opcji.
/// - [engine.engine.33~1] dla niepustego ciągu rekordów podanego przez pushRecords i zakończonego przez closeInput dawać te same pliki wyników SELECT, slotsDone, time i endOfInput, co dla tego samego ciągu czytanego z BINFILE, niezależnie od podziału na bloki i od przeplotu pushRecords, closeInput i step.
/// - [engine.engine.34~1] przez pushRecords kopiować cały blok albo nic; odmowę (nieznany strumień, strumień spoza inputs, wejście zamknięte, zły rozmiar bloku lub maski) zwracać jako Errc::Config, a blok ponad limit jako Errc::Config z ENOBUFS, bez oznaczania planu jako failed.
/// - [engine.engine.35~1] gdy slotowi brakuje rekordu z otwartego wejścia, zwracać ze step nullopt bez zmiany slotsDone, time, wyników, endOfInput i failed oraz podawać przez pendingInputs nazwy tych wejść; po podaniu rekordu wykonać ten sam slot.
/// - [engine.engine.36~1] przy untilEof włączonym nie zaczynać slotu, dopóki kolejka któregokolwiek otwartego wejścia jest pusta, także nienależnego w tym slocie, a plan kończyć po slocie, który zużył ostatni rekord zamkniętego wejścia, albo w closeInput, gdy ten slot już się wykonał; wejście zamknięte bez żadnego rekordu kończy plan po zerowej liczbie slotów.
/// - [engine.engine.37~1] przy untilEof wyłączonym czekać tylko na wejścia należne w slocie, a po closeInput i opróżnieniu kolejki podawać rekordy all-NULL bez kończenia planu.
/// - [engine.engine.38~1] podawać przez inputRoom, ile rekordów wejście z inputs przyjmie teraz jednym blokiem; dla wejścia zamkniętego zero, a dla strumienia spoza inputs Errc::Config.
class Engine {
 public:
  /// @param storageDir katalog magazynu dla planu, ktory nie niesie wlasnej dyrektywy :STORAGE
  ///        (dyrektywa z RQL wygrywa - ta sama regula co `[storage] dir` w konfiguracji uslugi).
  ///        Pusty => prywatny katalog tymczasowy, zyjacy do zniszczenia Engine.
  /// @param lockDir katalog blokad serwisu (paths.lock_dir); pusty => TMPDIR albo paths.lock_dir z configPath.
  /// @param configPath plik konfiguracji czytany tylko, gdy podany (paths.lock_dir, embedded.lenient_lock_dirs).
  ///        Katalogu prywatnego kontrola blokad serwisu nie dotyczy.
  [[nodiscard]] static Result<std::unique_ptr<Engine>> create(std::string storageDir = {}, const std::string &lockDir = {},
                                                              const std::string &configPath = {});
  Engine(const Engine &)            = delete;
  Engine &operator=(const Engine &) = delete;
  Engine(Engine &&)                 = delete;
  Engine &operator=(Engine &&)      = delete;
  ~Engine();

  /// Efektywny katalog planu, a bez planu domyslny katalog tego Engine.
  [[nodiscard]] const std::string &storageDir() const noexcept;

  /// Memory Store tej instancji. Publiczny, bo test izolacji musi umiec zapytac, do ktorego
  /// Memory Store trafil zapis.
  [[nodiscard]] MemoryStore &memory() noexcept { return memory_; }
  [[nodiscard]] const MemoryStore &memory() const noexcept { return memory_; }

  /// Magazyn zwiazany z TYM silnikiem: dostaje jego Memory Store zamiast instancji domyslnej
  /// procesu. Poza tym argumenty i znaczenie jak w konstruktorze rdb::storage.
  ///
  /// Zwracany magazyn NIE MOZE przezyc silnika - trzyma wskaznik na jego Memory Store.
  /// @return sukces albo blad Result z kategoria i komunikatem.
  [[nodiscard]] Result<std::unique_ptr<storage>> openStorage(std::string_view qryID,                    //
                                                             std::string_view fileName,                 //
                                                             std::string_view storageParam,             //
                                                             std::string_view storageType = "DEFAULT",  //
                                                             bool oneShot                 = false,      //
                                                             bool isHold                  = false,      //
                                                             int percounter               = -1);

  /// Przyjmuje plan: parsowanie, kompilacja, kontrola magazynu, budowa modelu danych i osi czasu.
  /// Poprzedni plan, jesli byl, jest zamykany PRZED budowa nowego.
  ///
  /// Silnik osadzony nie ma czterech rzeczy uslugi i odrzuca je tutaj (Errc::Compile):
  /// dyrektywy :ROTATION (licznik rotacji jest stanem uslugi), regul DUMP (siegaja po model przez
  /// globalny pProc), regul SYSTEM (::system() w procesie hosta) i zrodel DEVICE (faza DEVICE
  /// petli uslugi, #347).
  ///
  /// @param rql tekst zestawu RQL - to samo, co plik podawany xretractorowi.
  /// @param untilEof zrodla deklarowane czytane BEZ zawijania, jak przy `xretractor -u`: po koncu
  ///        pliku step() zglasza koniec wejscia zamiast produkowac rekordy z danych, ktore juz raz
  ///        przeszly. Musi byc znane tutaj, nie przy step(): ONESHOT wchodzi do fabryki akcesorow
  ///        przy budowie modelu. Deklaracja LOOP zawija sie takze wtedy (#659).
  /// @param inputs nazwy deklaracji, ktorych rekordy poda host przez pushRecords() (#718). Tekst RQL
  ///        zostaje ten sam, wiec ten sam plan dziala w usludze. Wymaga buildu z RDB_HOST_INPUT=ON.
  /// @param inputLimitBytes limit pamieci kolejki KAZDEGO z tych strumieni.
  /// @return sukces albo blad Result z kategoria i komunikatem.
  [[nodiscard]] Result<> compile(std::string_view rql, bool untilEof = true, const std::vector<std::string> &inputs = {},
                                 std::size_t inputLimitBytes = hostQueueRO::kDefaultLimitBytes);

  /// Podaje rekordy strumieniowi z `inputs`: kopia, caly blok albo nic. Rekord k strumienia o
  /// interwale D nalezy do slotu o czasie (k+1)*D, jak rekord k pliku.
  ///
  /// @param records rekordy jeden za drugim, w ukladzie schema() bez wyrownania - jak w BINFILE.
  /// @param nulls pusta albo jeden bajt na kazde pole danych kazdego rekordu, wierszami; != 0 to NULL.
  /// @return sukces albo Errc::Config; ENOBUFS w err() znaczy, ze blok nie miesci sie w limicie i ze
  ///         po wykonaniu slotow ten sam blok moze przejsc.
  [[nodiscard]] Result<> pushRecords(const std::string &stream, std::span<const std::uint8_t> records,
                                     std::span<const std::uint8_t> nulls = {});

  /// Ile rekordow kolejka strumienia z `inputs` przyjmie teraz jednym blokiem. Host, ktory ma ich
  /// wiecej, dzieli dane sam, zamiast dostawac odmowe calego bloku.
  [[nodiscard]] Result<std::size_t> inputRoom(const std::string &stream) const;

  /// Rekordow strumienia wiecej nie bedzie. Ponowne wywolanie niczego nie zmienia.
  [[nodiscard]] Result<> closeInput(const std::string &stream);

  /// Wejscia, na ktorych rekord czeka slot wstrzymany przez ostatni step(), w kolejnosci planu. Pusta
  /// lista razem z nullopt ze step() znaczy koniec wejscia, niepusta - brak danych.
  [[nodiscard]] std::vector<std::string> pendingInputs() const;

  /// Ostrzezenia K6 ostatniego udanego compile(): przestarzale `DECLARE ... FILE` i notacja
  /// przyrostkowa `s.avg` (w tej kolejnosci, kazde z numerem wiersza planu), a za nimi odwolania do pol z `SELECT *`,
  /// ktore w 0.1.18 wskazywaly inne pole (#738). Usluga wypisuje je na stderr albo do logu;
  /// host osadzony pokazuje je po swojemu (Python: DeprecationWarning).
  [[nodiscard]] const std::vector<std::string> &warnings() const noexcept { return warnings_; }

  /// Czy jest przyjety plan. false po zbudowaniu i po close().
  [[nodiscard]] bool hasPlan() const noexcept { return plan_ != nullptr; }

  /// Jeden slot planu. Pierwsze wywolanie wykonuje najpierw krok zerowy (rekord startowy kazdej
  /// deklaracji), dokladnie jak petla uslugi przed pierwszym slotem.
  ///
  /// @return numer wykonanego slotu (od 0) albo nullopt, gdy wejscie sie skonczylo (patrz untilEof
  ///         w compile) lub slot czeka na rekordy hosta (patrz pendingInputs). Rekordy policzone
  ///         w slocie, ktory wykryl koniec wejscia, sa poprawne: deklaracje czytane sa na koncu
  ///         slotu, a ich rekord konsumuje dopiero slot nastepny - ta sama regula co w
  ///         executorsm::run().
  /// Blad Result zatrzymuje plan z pierwotna przyczyna (patrz opis klasy).
  [[nodiscard]] Result<std::optional<std::uint64_t>> step();

  /// Liczba slotow wykonanych od compile().
  [[nodiscard]] std::uint64_t slotsDone() const noexcept;

  /// Czas ostatniego wykonanego slotu na osi planu (sekundy); 0 przed pierwszym slotem.
  [[nodiscard]] boost::rational<std::int64_t> time() const noexcept;

  /// Czy plan doszedl do konca wejscia; dalsze step() niczego nie policza.
  [[nodiscard]] bool endOfInput() const noexcept;

  /// Czy step() zakonczyl sie bledem, po ktorym plan nie liczy dalej (patrz opis klasy).
  [[nodiscard]] bool failed() const noexcept;

  /// Identyfikatory strumieni planu w kolejnosci wykonania (bez dyrektyw).
  /// @return sukces albo blad Result z kategoria i komunikatem.
  [[nodiscard]] Result<std::vector<std::string>> streams() const;

  /// Deskryptor magazynu strumienia - uklad rekordu, ktory zwraca record().
  /// @return sukces albo blad Result z kategoria i komunikatem.
  [[nodiscard]] Result<const Descriptor *> schema(const std::string &stream) const;

  /// Czy strumien jest deklaracja (zrodlo czytane z pliku), a nie zapytaniem SELECT.
  [[nodiscard]] Result<bool> isDeclared(const std::string &stream) const;

  /// Liczba rekordow strumienia zapisanych od startu planu.
  [[nodiscard]] Result<std::size_t> recordCount(const std::string &stream) const;

  /// Indeks najstarszego rekordu, ktory da sie jeszcze odczytac. Zero dla strumienia na dysku bez
  /// RETENTION; z RETENTION n s rosnie o n z kazdym usunietym segmentem. Dla deklaracji i strumieni
  /// VOLATILE (pierscien MEMORY) trzymany jest tylko ogon o pojemnosci z kompilatora.
  [[nodiscard]] Result<std::size_t> retainedFrom(const std::string &stream) const;

  /// Rekord strumienia o indeksie POSTEPUJACYM (0 = najstarszy). KOPIA - nastepny slot nie ma jak
  /// go uniewaznic. Indeks ponizej retainedFrom() zglaszany jest odmowa (Request), nigdy oddawany
  /// jako cudzy rekord.
  [[nodiscard]] Result<payload> record(const std::string &stream, std::size_t index);

  /// Gesta projekcja: rekordy [first, first+count) x elementy splaszczone `flatFields` (kolejnosc
  /// jak w argumencie), wierszami. Wartosc null daje NaN. To jest kopia, o ktorej mowi decyzja
  /// "kopiuj, nie przypinaj" z zalacznika API Python:
  /// https://documentation.retractordb.com/appendices/python-jupyter-api.html#memory-ownership-numpy-and-dlpack
  /// Double miesci dokladnie kazdy typ liczbowy deskryptora poza UINT powyzej 2^53.
  /// @return sukces albo blad Result z kategoria i komunikatem.
  [[nodiscard]] Result<std::vector<double>> project(const std::string &stream, const std::vector<int> &flatFields,
                                                    std::size_t first, std::size_t count);

  /// Zamyka plan: model danych i jego magazyny. Idempotentne; destruktor wola to samo.
  void close() noexcept;

 private:
  struct Plan;
  Engine(OfflinePolicy offline, std::string storageDir, bool temporaryDir);

  /// Wylacznie plan, ktory jest; bez planu Errc::Config z nazwa operacji.
  [[nodiscard]] Result<Plan *> requirePlan(const char *operation) const;
  [[nodiscard]] Result<storage *> streamStorage(const std::string &stream, const char *operation) const;
  /// Kolejka strumienia z `inputs`; dla innego strumienia Errc::Config.
  [[nodiscard]] Result<hostQueueRO *> hostInput(const std::string &stream, const char *operation) const;
  /// Cialo step() bez zatrzasku planu.
  [[nodiscard]] Result<std::optional<std::uint64_t>> stepPlan(Plan &plan);

  // Przed storageDir_: odmowa konfiguracji nie moze zostawic utworzonego katalogu prywatnego.
  OfflinePolicy offline_;
  std::string storageDir_;
  bool temporaryDir_{false};
  std::vector<std::string> warnings_;
  MemoryStore memory_;
  std::unique_ptr<Plan> plan_;
};

}  // namespace rdb::embed
