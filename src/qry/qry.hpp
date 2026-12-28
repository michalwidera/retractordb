#pragma once
#include <chrono>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <boost/program_options.hpp>
#include <boost/property_tree/ptree.hpp>

#include "formatters.hpp"
#include "ipcClient.hpp"

inline constexpr int kDefaultServerNoDataTimeoutMs{10'000};

/// Najdluzsza przerwa miedzy kadrami gnuplota przy ciaglym naplywie wierszy (#659). Kadr idzie
/// zwykle po oproznieniu kolejki lokalnej; gdyby wiersze naplywaly stale szybciej, niz petla je
/// zdejmuje, kolejka nie bylaby pusta nigdy i okno nie pokazaloby zadnego kadru. 100 ms to co
/// najmniej ~10 kadrow/s, a zapis do gnuplota blokuje, wiec tempo nadal dopasowuje sie samo.
inline constexpr std::chrono::milliseconds kGnuplotMaxFrameInterval{100};

/// Rozmiar porcji, na ktore dzielony jest plan wysylany komenda `--reset`.
///
/// Kolejka komend przyjmuje komunikat do ipc::kQueryQueueMaxMessageSize (1000 B), a wysylany
/// jest nie sam tekst, tylko dokument `info` z nim w srodku: kazdy znak nowej linii, cudzyslow
/// i backslash zajmuja tam po dwa bajty. 400 bajtow surowego tekstu miesci sie w limicie
/// nawet przy najgorszym mozliwym rozstrzeleniu, z zapasem na klucze dokumentu.
inline constexpr std::size_t kResetChunkBytes{400};
inline constexpr int kDefaultClientResponseMaxFails{kIpcClientDefaultResponseMaxFails};

/// Werdykt komendy wysłanej do serwera. Rozróżnia tryby porażki, bo wszystkie trzy dawały
/// wcześniej albo kod 0, albo mylący komunikat o innym błędzie (issue_215). Wspólny dla
/// wszystkich komend odpytujących serwer - `select`, `dir`/`dirYaml`, `detailShow*` - bo stan
/// serwera nie zależy od tego, która komenda go zastała, więc jego nazwa i kod wyjścia też
/// nie mogą.
///
/// Zasada: klient, który nie przeczytał ani jednego elementu, NIGDY nie kończy
/// się sukcesem. Cichy sukces bez danych wygląda w harnessie i w CI dokładnie
/// tak samo jak poprawny przebieg.
enum class selectResult : std::uint8_t {
  ok,                  ///< strumień czytany; przeczytano co najmniej jeden element
  streamNotFound,      ///< serwer odpowiedział, ale nie zna tego strumienia
  serverNoResponse,    ///< serwer nie odpowiedział na komendę w wyznaczonym czasie
  clientQueueMissing,  ///< serwer nie utworzył kolejki odpowiedzi tego klienta
  noData,              ///< dołączono do strumienia, ale nie przyszedł ani jeden element
  noActivePlan,        ///< serwer odpowiedział, ale nie ma wczytanego planu (tryb bezczynny)
  serverStopping,      ///< serwer odpowiedział, ale właśnie się zamyka
  renderFailed,        ///< odbiór albo renderowanie przerwane wyjątkiem po stronie klienta
  clientDropped,       ///< serwer żyje, ale wypisał tego klienta: nie nadążał z odbiorem strumienia (#659)
  streamSilent         ///< serwer żyje i klient jest zapisany, ale strumień nie dał elementu w limicie ciszy
};

/// Funkcja toString powinna:
/// - [qry.to-string.1~2] zwracać stały opis wyniku selectResult w języku angielskim do komunikatu dla operatora: "ok", "stream unknown to the server", "server did not answer within the timeout", "server did not create the client response queue", "no data in stream", "server has no plan loaded (idle); load one with --reset", "server is shutting down", "select loop failed in the client; reason in the client log", "server dropped this client: it did not keep up with the stream" i "stream delivered nothing within the timeout; the server is alive".
/// - [qry.to-string.2~1] dla wartości spoza wyliczenia zwracać "unknown".
const char *toString(selectResult result);

/// Obiekt klasy qry powinien:
/// - [qry.qry.1~1] rozmawiać z serwerem o podanej nazwie przez IpcClient, przyjmując limit ciszy serwera i budżety prób nie mniejsze niż 1.
///   Ograniczenie: konstruktor qry i przekazanie nazwy/budzetow do IpcClient sa kontrola strukturalna st_stage12_contracts.
/// - [qry.qry.2~1] rozpoznawać odpowiedź serwera w kolejności: error.response jako brak odpowiedzi, db.stream jako listę strumieni, db równe odpowiedzi braku planu jako stan bezczynny, db równe odpowiedzi zamykania jako zamykanie serwera, a każdą inną jako odpowiedź nieprawidłową raportowaną jak brak odpowiedzi.
/// - [qry.qry.3~1] w select subskrybować strumień komendą show przed jakąkolwiek inną komendą, a dopiero potem sprawdzać przez get istnienie strumienia, tak aby serwer wstrzymany bramką nie emitował wierszy przed utworzeniem kolejki klienta.
/// - [qry.qry.4~1] w select zwracać streamNotFound dla strumienia nieznanego serwerowi, noActivePlan, serverStopping albo serverNoResponse według odpowiedzi na get, a clientQueueMissing, gdy serwer odrzucił subskrypcję istniejącego strumienia.
/// - [qry.qry.5~1] w select renderować elementy wybranego strumienia formatem outputFormatMode do wyczerpania limitu elementów, końca strumienia oznaczonego zarezerwowanym identyfikatorem, ciszy serwera dłuższej niż limit albo przerwania przez operatora.
/// - [qry.qry.6~1] zatrzymywać select klawiszem wyłącznie w przebiegu bez limitu elementów i bez wymogu Ctrl+C, a przy limicie N renderować dokładnie N elementów także wtedy, gdy producent dostarczył ich więcej naraz.
/// - [qry.qry.7~1] po zakończeniu pętli select zatrzymywać i dołączać wątek producenta przed ustaleniem werdyktu.
///   Nietestowalne: kolejnosc done, producer_thread.join i werdyktu jest kontrola strukturalna st_stage12_contracts; test brakujacej kolejki sprawdza tylko widoczny wynik.
/// - [qry.qry.8~3] zwracać z select renderFailed przy wyjątku w pętli odbioru albo w wątku producenta przed wyczerpaniem limitu elementów, clientQueueMissing albo noData, gdy nie wyrenderowano żadnego elementu, werdykt ciszy według qry.qry.19, gdy strumień zamilkł po części elementów, a ok wyłącznie po co najmniej jednym elemencie bez tych zdarzeń.
/// - [qry.qry.9~1] przez adhoc wysyłać zapytanie ad hoc i zwracać prawdę przy pustym zapytaniu albo odpowiedzi innej niż OK.
/// - [qry.qry.10~2] przez reset dzielić tekst planu na porcje po kResetChunkBytes bajtów, wysyłać reset-begin z liczbą porcji, kolejne reset-chunk i reset-commit, przerywać przy pierwszej odpowiedzi innej niż OK z jednym komunikatem na stderr wskazującym etap i powód i zwracać wtedy prawdę; odpowiedź z error.response zgłaszać jako brak potwierdzenia, a nie odmowę, na etapie reset-commit z uwagą, że serwer mógł plan przyjąć; pusty plan wysyłać jako zero porcji, co przy przyjęciu przeprowadza instancję w stan bezczynny.
/// - [qry.qry.11~1] przez hello zwracać sukces wyłącznie przy odpowiedzi world, a w przeciwnym razie protocol_error.
/// - [qry.qry.12~1] przez dir zwracać tabelę strumieni z nazwą, czasem, rozmiarem, liczbą rekordów, lokalizacją i pojemnością, a przez dirYaml dokument YAML z nazwą, czasem, liczbą rekordów, rozmiarem pomijanym przy wartości -1 i lokalizacją pomijaną, gdy jest pusta; dla instancji bezczynnej zwracać wydruk braku planu albo dokument YAML z pustą listą, a dla braku odpowiedzi lub zamykania werdykt zamiast wydruku.
/// - [qry.qry.13~1] przez detailShow i detailShowYaml zwracać nazwę, okres, zapytanie oraz pola strumienia z typami, a dla nieznanego strumienia, instancji bezczynnej, zamykania lub braku odpowiedzi, także przy przeładowaniu planu między get i detail, odpowiedni werdykt zamiast wyjątku.
/// - [qry.qry.14~1] przez jsonCommand wypisywać na stdout zdarzenia JSON w wersji 1, jedno na wiersz: pong dla hello, streams dla dir, schema dla detail, a dla select schema, kolejne record z wartościami i null oraz end z przyczyną limit albo server_stopped_or_reloaded, a każdą porażkę zgłaszać zdarzeniem error z kodem i kodem wyjścia 1.
///   Ograniczenie: st_api_real wymaga osobnego zbudowania i wykonania przez test-api; sam ninja test nie wykonuje protokolu strumieniowego API.
/// - [qry.qry.15~1] przez vars zwracać tabelę zmiennych VAR planu z nazwą, typem i wartością w kolejności z odpowiedzi serwera, a przez varsYaml dokument YAML z tą samą listą albo z pustą listą dla planu bez zmiennych i instancji bezczynnej; dla instancji bezczynnej vars zwraca wydruk braku planu, a dla braku odpowiedzi, odpowiedzi bez listy zmiennych lub zamykania obie zwracają werdykt zamiast wydruku.
/// - [qry.qry.16~1] w select po wyczerpaniu limitu elementów kończyć się bez oczekiwania na opróżnienie kolejki producenta, niezależnie od tempa strumienia.
/// - [qry.qry.17~1] przez horizon zwracać czas do horyzontu osi w postaci `D d H h M min S s` (bez zerowych członów wiodących, sekundy zawsze) oraz horyzont, bieżącą chwilę i strumień wyznaczający horyzont z jego interwałem; dla instancji bezczynnej wydruk braku planu, a dla braku odpowiedzi, odpowiedzi bez horyzontu lub zamykania werdykt zamiast wydruku.
/// - [qry.qry.18~2] w select w trybie gnuplot liniowym dopisywać do okna każdy odebrany element, a kadr wypisywać raz po każdym opróżnieniu kolejki lokalnej oraz w trakcie opróżniania, gdy od poprzedniego kadru minęło kGnuplotMaxFrameInterval, tak aby klient wolniejszy od strumienia łączył zaległe elementy w jeden kadr z najnowszym stanem zamiast tracić subskrypcję, a ciągły napływ elementów nie wstrzymywał kadrów.
///   Kontrola strukturalna: kadr wymuszony czasem wymaga elementów naplywajacych stale szybciej, niz petla je zdejmuje, czego nie da sie wywolac deterministycznie; it_xqry_gnuplot_coalesce sprawdza laczenie kadrow.
/// - [qry.qry.19~1] w select po ciszy strumienia dłuższej niż limit, która nastąpiła po co najmniej jednym elemencie, pytać serwer komendą hello: brak odpowiedzi world dawać serverNoResponse, odpowiedź world przy braku nazwy kolejki odpowiedzi tego klienta dawać clientDropped (serwer wypisał klienta za powolny odbiór), a odpowiedź world przy istniejącej kolejce dawać streamSilent; w jsonCommand ciszę dłuższą niż idle timeout przy wypisanym kliencie zgłaszać kodem client_dropped zamiast idle_timeout.
/// - [qry.qry.20~1] przez kill zatrzymywać serwer i zwracać ok wyłącznie po odpowiedzi bez error.response, a w przeciwnym razie serverNoResponse; w select z opcją kill, po wyrenderowaniu zamówionych elementów, zwracać wynik kill, a ok także wtedy, gdy obiektów IPC serwera nie ma przed wysłaniem polecenia albo po upływie czasu na odpowiedź.
class qry {
  int elemLimitCnt{0};
  int serverNoDataTimeoutMs_{kDefaultServerNoDataTimeoutMs};
  std::map<std::string, boost::property_tree::ptree> streamTable;
  std::unique_ptr<IpcClient> transport_;
  std::unique_ptr<Formatter> formatter_;

  /// Odpowiedz serwera na 'detail' albo werdykt, dlaczego jej nie ma. Wspolna dla obu form
  /// wydruku detalu, bo rozstrzygniecie "jest / nie ma" nalezy do serwera i nie moze zalezec
  /// od wybranego formatu.
  std::expected<boost::property_tree::ptree, selectResult> detailNode(const std::string & /*input*/);

  /// Werdykt ciszy strumienia (#659, kierunek B): czy serwer zyje i czy ten klient jest wciaz zapisany.
  selectResult silenceVerdict();

  /// `kill` po wyczerpaniu limitu elementow w select: serwer, ktorego juz nie ma, daje ok.
  selectResult killAfterLimit();

  /// Odpowiedz serwera na 'vars', pusta dla instancji bezczynnej (wartosc, jak w dir()), albo werdykt.
  std::expected<std::optional<boost::property_tree::ptree>, selectResult> varsNode();

 public:
  formatMode outputFormatMode{formatMode::RAW};
  bool gnuplotRightToLeft{false};
  bool gnuplotOhlc{false};

  /// serverName pusta => serwer jednoinstancyjny (nazwy historyczne); niepusta => instancja
  /// o tej nazwie, czyli jej wlasny obszar IPC.
  explicit qry(int serverNoDataTimeoutMs     = kDefaultServerNoDataTimeoutMs,
               int clientResponseMaxFails    = kDefaultClientResponseMaxFails,
               int responseQueueOpenMaxFails = kIpcClientDefaultResponseQueueOpenMaxFails, std::string_view serverName = {});
  selectResult select(boost::program_options::variables_map &vm, int /*iElemLimit*/, const std::string & /*input*/,
                      std::tuple<int, int, int> /*gnuplotDim*/, bool /*gnuplotRightToLeft*/ = false);
  int jsonCommand(const std::string &command, const std::string &input, int limit, int idleTimeoutMs);
  bool adhoc(const std::string & /*sAdhoc*/);

  /// Przeladowanie CALEGO planu instancji trescia @p planText. Zwraca true przy odmowie
  /// (spojnie z adhoc()). Tekst pusty jest zadaniem poprawnym: sprowadza instancje do stanu
  /// bezczynnego. Powod odmowy - komunikat serwera - trafia na stderr, bo jest to jedyna
  /// rzecz, ktora operator moze z ta odmowa zrobic.
  bool reset(const std::string & /*planText*/);

  /// Lista strumieni albo werdykt, dlaczego jej nie ma. Instancja bezczynna ma tu WARTOSC
  /// (wlasny, niepusty wydruk), bo odpowiedziala - porazka jest zarezerwowana dla serwera,
  /// ktory listy nie dostarczyl.
  std::expected<std::string, selectResult> dir();
  std::expected<std::string, selectResult> dirYaml();
  int hello();
  /// Zatrzymanie serwera: ok albo serverNoResponse, gdy serwer go nie potwierdzil.
  selectResult kill();
  /// Wydruk detalu strumienia albo werdykt. Pusty wydruk nie odrozniał nieznanej nazwy od
  /// milczacego serwera i od instancji bez planu - wszystkie trzy konczyly sie tym samym
  /// kodem wyjscia i bez slowa na stderr, mimo ze kazdy z nich to inna naprawa.
  std::expected<std::string, selectResult> detailShow(const std::string & /*input*/);
  std::expected<std::string, selectResult> detailShowYaml(const std::string & /*input*/);
  /// Zmienne VAR planu (#531, etap D) - nazwa, typ z deklaracji i wartosc zatwierdzona po ostatnim
  /// slocie - albo werdykt, jak dir().
  std::expected<std::string, selectResult> vars();
  std::expected<std::string, selectResult> varsYaml();
  /// Raport horyzontu osi czasu (#640): odliczanie dla czlowieka i wartosci w sekundach.
  std::expected<std::string, selectResult> horizon();
  virtual boost::property_tree::ptree netClient(const std::string & /*cmd*/, const std::string & /*arg*/);
  virtual ~qry();
};
