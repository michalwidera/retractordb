#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "qTree.hpp"
#include "rdb/error.hpp"

class PersistentCounter;

/// @brief Wczytanie zestawu RQL z TEKSTU i sprzatanie artefaktow poprzedniego planu.
///
/// Obie czynnosci sa wspolne dla dwoch drog, ktorymi plan trafia do silnika: startu
/// z pliku (launcher) i przeladowania w locie komenda `reset` (executorsm). Rozjazd
/// miedzy nimi bylby rozjazdem SEMANTYKI planu - inaczej rozpoznany komentarz albo
/// nieskasowany plik `.desc` po starym strumieniu - wiec zrodlo jest jedno.

/// Wynik wczytania zestawu.
/// @requirements-exempt PlanSource: Wynik parsowania planu: status i lista instrukcji zrodlowych.
struct PlanSource {
  /// "OK" albo komunikat parsera dla pierwszej instrukcji, ktora sie nie powiodla.
  std::string status{"OK"};
  /// Pary (nazwa strumienia tworzonego przez instrukcje, jej tresc) w kolejnosci wystapienia.
  /// Zasila `processedLines` - diagnostyke `xqry -t` i sprzatanie artefaktow.
  std::vector<std::pair<std::string, std::string>> lines;
  /// Ostrzezenia planu przyjetego: stale LET bez zadnego odwolania (#440), w kolejnosci wierszy.
  std::vector<std::string> warnings;
};

/// Funkcja parsePlanText powinna:
/// - [plansource.parse-plan-text.1~1] dzielić tekst na instrukcje przez readLogicalLines i parsować je kolejno przez parserRQLString, z numerem pierwszego wiersza instrukcji i nazwą pliku sourceFile do logu błędów składni, dopisując węzły do plan.
/// - [plansource.parse-plan-text.2~2] dla każdej udanej instrukcji dopisywać do lines parę (nazwa strumienia z zapisu, treść instrukcji) w kolejności wystąpienia; dla RULE, która strumienia nie tworzy, z pustą nazwą.
/// - [plansource.parse-plan-text.3~1] przy pierwszej nieudanej instrukcji przerywać i zwracać jej komunikat jako status, z lines obejmującym tylko instrukcje sprzed niej.
/// - [plansource.parse-plan-text.4~1] dla tekstu pustego albo złożonego wyłącznie z komentarzy i pustych wierszy zwracać status "OK" i pustą listę instrukcji.
/// - [plansource.parse-plan-text.5~1] parsować wszystkie instrukcje tekstu z jedną tablicą stałych LET, która ginie razem z wywołaniem, i dla planu przyjętego dopisywać do warnings po jednym ostrzeżeniu `line N: constant ?X is declared but never used` na stałą bez odwołania, w kolejności wierszy deklaracji.
/// - [plansource.parse-plan-text.6~1] dla zmiennej VAR bez odwołania dopisywać do warnings ostrzeżenie `line N: variable ?X is declared but never used`, w tej samej kolejności wierszy co stałe.
///
/// @note Pusty plan nie jest tu bledem: dla uslugi to tryb bezczynny, dla `--onlycompile` blad - rozstrzyga
///       wolajacy. Funkcja jest wspolna dla startu z pliku (launcher) i przeladowania `reset` (executorsm),
///       bo rozjazd miedzy nimi bylby rozjazdem semantyki planu.
[[nodiscard]] PlanSource parsePlanText(qTree &plan, const std::string &text, std::string_view sourceFile = {});

/// Funkcja dropStalePlanArtifacts powinna:
/// - [plansource.drop-stale-plan-artifacts.1~1] pomijać dyrektywy kompilatora i brać katalog z dyrektywy `:STORAGE` planu, bez katalogu domyślnego (pusty = katalog roboczy).
/// - [plansource.drop-stale-plan-artifacts.2~1] dla deklaracji kasować wyłącznie `<id>.desc` zapisany przed #346 z TYPE DEVICE, gdy plan deklaruje TYPE BINFILE, a REF i sloty się zgadzają; każdy inny `.desc` deklaracji, także przy błędzie jego sprawdzenia lub odczytu, zostawiać.
/// - [plansource.drop-stale-plan-artifacts.3~1] dla pozostałych węzłów, także pośrednich i instancji generatora, kasować pełną rodzinę plików: `<id>.desc`, plik danych (nazwa z `FILE` albo id) z cieniem `.shadow`, `.meta` z cieniem oraz segmenty retencji `<nazwa>_segment_N` z cieniami.
/// - [plansource.drop-stale-plan-artifacts.4~2] przy dyrektywie `:ROTATION` przenosić pliki węzłów plikowych do archiwum, zostawiając ich `<id>.desc`, a rodziny strumieni MEMORY (`VOLATILE` albo `STORAGE memory`) kasować.
/// - [plansource.drop-stale-plan-artifacts.5~1] błąd usunięcia pliku logować ostrzeżeniem i iść dalej, a błąd odczytu katalogu kończyć tylko szukanie segmentów.
///   Zakres testow: `PlanSource.cleanup_errors_leave_files_but_do_not_stop_the_start` (pominiety pod root; tresci ostrzezenia nie sprawdza, bo Release wycina SPDLOG_WARN).
/// - [plansource.drop-stale-plan-artifacts.6~1] archiwizować pod numerem przerwanej sesji, o jeden mniejszym od zapisanego w pliku licznika, a gdy numeru 0 jeszcze nie rozdano albo archiwum któregoś z plików już go nosi - pod pierwszym wolnym numerem zarezerwowanym w liczniku; istniejącego archiwum nie nadpisywać.
/// - [plansource.drop-stale-plan-artifacts.7~1] zwracać błąd licznika albo przemianowania, a pliki tej archiwizacji zostawiać wtedy pod dawnymi nazwami.
/// - [plansource.drop-stale-plan-artifacts.8~1] przy dyrektywie `:ROTATION` przesuwać na końcu licznik, jednym zapisem, na pierwszy numer, którego nie nosi jeszcze archiwum żadnego węzła plikowego planu; gdy numer z licznika jest wolny, licznika nie ruszać ani nie tworzyć.
///
/// @note Katalog domyslny konfiguracji dopisuje do planu wolajacy. Wolac przed otwarciem licznika sesji:
///       numer zarezerwowany dla zastanych plikow ma byc mniejszy od numeru nowej sesji. Do 0.1.16 przy
///       `:ROTATION` pliki zostawaly na miejscu: nowa sesja dopisywala do nich, archiwum mieszalo dwie sesje,
///       a strumien siegajacy w historie dostawal same NULL (#707). Numer przerwanej sesji jest dokladny, gdy
///       pliki zostaly po ostatniej sesji; starszych, spoza jej planu, nie da sie przypisac.
///       `.desc` strumienia MEMORY to konfiguracja POPRZEDNIEGO przebiegu (magazyn bierze TYPE i RETMEMORY z
///       pliku). Do 2026-09-27 znikaly tylko `<id>`, `<id>.desc` i `<id>.meta`: stare segmenty wracaly pod
///       swieze metadane ("record count mismatch"), a pliki wezlow posrednich rosly.
[[nodiscard]] rdb::Result<> dropStalePlanArtifacts(const qTree &plan);

/// Funkcja dropStaleAdHocArtifacts powinna:
/// - [plansource.drop-stale-ad-hoc-artifacts.1~1] dla węzłów wynikowych z listy nazw stosować regułę startu planu: bez otwartego licznika sesji kasować pełną rodzinę plików, a z licznikiem przenosić pliki węzłów plikowych do archiwum; pozostałych węzłów, dyrektyw i deklaracji nie dotykać.
/// - [plansource.drop-stale-ad-hoc-artifacts.2~1] wybierać numer archiwum jak dropStalePlanArtifacts, licząc przerwaną sesję od numeru bieżącej, który pozostaje bez zmian.
/// - [plansource.drop-stale-ad-hoc-artifacts.3~2] zanim zmieni jakikolwiek plik, odmawiać według reguły checkFileOwners dla węzłów z listy, z plikiem otwartego licznika sesji w miejscu dyrektywy `:ROTATION`; dla pustej listy nie robić nic.
///
/// @param storageDir katalog magazynu dzialajacego planu - dyrektyw `:STORAGE` i `:ROTATION` w drzewie juz nie ma
/// @param session licznik biezacej sesji albo nullptr, gdy plan nie ma `:ROTATION`
///
/// @note Wolac po ostatniej kontroli, ktora moze odrzucic zapytanie, i przed otwarciem magazynow: odmowa nie
///       moze zmieniac plikow. Strumien ad hoc nie nalezy do planu, wiec start jego plikow nie sprzata, a to
///       samo zapytanie po restarcie albo po `--reset` dopisywalo do nich i dostawalo same NULL (#707).
[[nodiscard]] rdb::Result<> dropStaleAdHocArtifacts(const qTree &plan, std::string_view storageDir,
                                                    const std::vector<std::string> &streamNames,
                                                    const PersistentCounter *session);

/// Funkcja checkKeptStores powinna:
/// - [plansource.check-kept-stores.1~1] dla planu bez dyrektywy `:ROTATION` zwracać pustą odmowę.
/// - [plansource.check-kept-stores.2~1] badać tylko węzły wynikowe, z pominięciem deklaracji, dyrektyw i strumieni MEMORY, a przy niepustej liście nazw tylko węzły z listy.
/// - [plansource.check-kept-stores.3~1] pomijać węzeł bez pliku `<id>.desc` w katalogu planStorageDir(plan, defaultStorageDir).
/// - [plansource.check-kept-stores.4~1] odrzucać z klasą Plan `.desc`, który nie jest zwykłym plikiem ani dowiązaniem, a błąd lstat inny niż ENOENT zwracać z klasą Environment i errno.
/// - [plansource.check-kept-stores.5~1] zwracać odmowę wczytania `.desc`, gdy pliku nie da się wczytać.
/// - [plansource.check-kept-stores.6~1] porównywać konfigurację magazynu z pliku (TYPE z `.desc`, a bez niego STORAGE planu, oraz RETENTION) z planowaną i przy różnicy zwracać odmowę klasy Plan nazywającą strumień, plik i obie konfiguracje.
/// - [plansource.check-kept-stores.7~1] zwracać pierwszą znalezioną odmowę, a pustą, gdy wszystkie zachowane magazyny zgadzają się z planem.
///
/// @note TYPE i RETENTION z zachowanego `.desc` wygrywaja w magazynie z planem, a zmiana pojemnosci przy
///       zachowanych segmentach przestawilaby adresowanie (groupFile liczy segment jako indeks / capacity).
///       Dlatego rozjazd jest odmowa, zanim cokolwiek zostanie zmienione (decyzja P5). Bez `:ROTATION`
///       start kasuje rodziny plikow.
[[nodiscard]] rdb::Refusal checkKeptStores(qTree &plan, std::string_view defaultStorageDir,
                                           const std::vector<std::string> &streamNames = {});

/// Funkcja checkDescriptorFiles powinna:
/// - [plansource.check-descriptor-files.1~2] pomijać dyrektywy; deklaracje badać zawsze, a węzły wynikowe tylko przy `:ROTATION` i poza strumieniami MEMORY; przy niepustej liście nazw tylko węzły z listy.
/// - [plansource.check-descriptor-files.2~1] pomijać węzeł bez pliku `<id>.desc` w katalogu planStorageDir(plan, defaultStorageDir), a `.desc` niebędący zwykłym plikiem ani dowiązaniem, błąd lstat i błąd wczytania zgłaszać jak checkKeptStores.
/// - [plansource.check-descriptor-files.3~1] odrzucać z klasą Plan TYPE z pliku spoza typów deklaracji (dla deklaracji) albo spoza typów zapisywalnych (dla węzła wynikowego).
/// - [plansource.check-descriptor-files.4~1] dla TYPE TEXTSOURCE odrzucać z klasą Plan pole o niezerowej długości typu innego niż BYTE, INTEGER, UINT, FLOAT, DOUBLE i STRING.
/// - [plansource.check-descriptor-files.5~2] odrzucać z klasą Plan rozjazd schematu: dla deklaracji porównując deskryptor planu z deskryptorem pliku w kierunku plan == plik, a dla węzła wynikowego także wtedy, gdy pola danych różnią się liczbą, typem, rozmiarem albo krotnością; nazwy pól pomijać.
/// - [plansource.check-descriptor-files.6~1] dla węzła wynikowego odrzucać z klasą Plan każde niepuste REF w pliku.
/// - [plansource.check-descriptor-files.7~1] dla deklaracji przepuszczać tylko dawny TYPE DEVICE (sprzed #346) zwykłego pliku binarnego, gdy plan deklaruje TYPE BINFILE, a REF i sloty się zgadzają, a poza nim odrzucać z klasą Plan różnicę TYPE albo REF między plikiem a planem.
/// - [plansource.check-descriptor-files.8~1] zwracać pierwszą znalezioną odmowę, a pustą, gdy wszystkie pliki zgadzają się z planem.
///
/// @note Magazyn bierze TYPE i REF z pliku, nie z planu (#346): do tej zmiany plan wskazywal `w.txt`, a silnik
///       czytal `v.txt` sprzed zmiany. Przepuszczony dawny TYPE DEVICE zastepuje dropStalePlanArtifacts().
///       Ad-hoc przekazuje tylko nowo dodawane strumienie, a ich zastane pliki traktuje jak start planu: bez
///       ROTATION i dla MEMORY kasuje (#707). REF w `.desc` wyniku przenioslby zapis tam, gdzie plan nie pisze (#278).
///       Descriptor::operator== jest asymetryczny, stad kierunek jak w rdb::verifyDescriptorMatch.
[[nodiscard]] rdb::Refusal checkDescriptorFiles(qTree &plan, std::string_view defaultStorageDir,
                                                const std::vector<std::string> &streamNames = {});

/// Funkcja checkDeclaredSources powinna:
/// - [plansource.check-declared-sources.1~1] badać tylko deklaracje, a przy niepustej liście nazw tylko deklaracje z listy.
/// - [plansource.check-declared-sources.2~1] dla TYPE TEXTSOURCE odrzucać z klasą Plan pole o niezerowej długości typu innego niż BYTE, INTEGER, UINT, FLOAT, DOUBLE i STRING.
///   Nietestowalne: gramatyka DECLARE dopuszcza tylko BYTE, STRING, UINT, INTEGER, FLOAT i DOUBLE, wiec plan z parsera nie niesie odrzucanego pola; te sama kontrole pol dla zachowanego `.desc` sprawdza `PlanSource.text_source_refuses_a_kept_rational_even_when_its_schema_fits_double`.
/// - [plansource.check-declared-sources.3~2] sprawdzac rodzaj pliku przez stat() i prawo odczytu przez access(R_OK), bez otwierania;
///   kazdy blad tych kontroli, takze brak pliku (ENOENT, ENOTDIR), zwracac z klasa Environment,
///   nazwa strumienia, sciezka, przyczyna systemowa i errno.
/// - [plansource.check-declared-sources.4~1] odrzucać z klasą Plan, z nazwą strumienia i ścieżką, BINFILE albo TEXTFILE, które nie wskazują zwykłego pliku, oraz DEVICE, które nie wskazuje urządzenia znakowego ani FIFO.
/// - [plansource.check-declared-sources.5~1] dla deklaracji w przestarzałej formie `FILE` dopisywać do odmowy słowo wybrane przez regułę, a gdy pod ścieżką leży urządzenie znakowe, FIFO albo zwykły plik - także pasujące słowo (DEVICE albo "BINFILE or TEXTFILE").
/// - [plansource.check-declared-sources.6~1] pomijać deklarację rodzaju sourceKind::host razem z jej ścieżką i typami pól, bo rekordy podaje proces gospodarza.
///
/// @note stat() zamiast otwarcia, wiec FIFO bez pisarza niczego nie wiesza. Brak zrodla odmawia startu z klasa K4 (#488).
///       Nie w `-c` - kompilacja nie musi biec na maszynie z danymi.
[[nodiscard]] rdb::Refusal checkDeclaredSources(const qTree &plan, const std::vector<std::string> &streamNames = {});

/// Funkcja checkStorageDirectory powinna:
/// - [plansource.check-storage-directory.1~1] dla planu złożonego wyłącznie z dyrektyw oraz dla pustego katalogu (katalog roboczy) zwracać pustą odmowę.
/// - [plansource.check-storage-directory.2~1] sprawdzać katalog planStorageDir(plan, defaultStorageDir) bez końcowych separatorów (poza samym "/"), także gdy wszystkie strumienie są MEMORY, i nigdy go nie tworzyć.
/// - [plansource.check-storage-directory.3~1] dla nieistniejącego katalogu zwracać odmowę klasy Plan z ENOENT, ścieżką bezwzględną i podpowiedzią `mkdir -p`.
/// - [plansource.check-storage-directory.4~1] dla ścieżki, która nie jest katalogiem (także ENOTDIR ze stat), zwracać odmowę klasy Plan, a dla innego błędu stat odmowę klasy Environment, w obu przypadkach z errno.
[[nodiscard]] rdb::Refusal checkStorageDirectory(const qTree &plan, std::string_view defaultStorageDir);

/// Funkcja checkFileOwners powinna:
/// - [plansource.check-file-owners.1~1] odrzucać z klasą Plan plan, w którym plik zapisywany przez jeden węzeł należy też do innego: jest jego plikiem albo źródłem jego deklaracji, podając strumień, plik i właściciela.
/// - [plansource.check-file-owners.2~1] za pliki zapisywane uważać `<id>.desc` każdego węzła, a dla węzła wynikowego, także pośredniego i MEMORY, całą rodzinę kasowaną przez start: plik danych (nazwa z `FILE` albo id) z cieniem `.shadow`, `.meta` z cieniem i segmenty retencji z cieniami, niezależnie od RETENTION w planie.
/// - [plansource.check-file-owners.3~1] odrzucać zapis do pliku licznika z dyrektywy `:ROTATION`.
/// - [plansource.check-file-owners.4~1] porównywać ścieżki rozwiązane względem katalogu roboczego i dowiązań, bez rozróżniania wielkości liter; w ścieżce wyniku nie rozwiązywać ostatniego członu.
/// - [plansource.check-file-owners.5~1] przyjmować źródło wspólne dla kilku deklaracji, także gdy leży w katalogu magazynu.
/// - [plansource.check-file-owners.6~1] przy niepustej liście nazw badać tylko pliki zapisywane przez węzły z listy, porównując je ze wszystkimi węzłami planu.
/// - [plansource.check-file-owners.7~2] nie zmieniać żadnego pliku i nie otwierać żadnego poza plikiem licznika, z którego odczytuje numer następnej sesji.
/// - [plansource.check-file-owners.8~1] przy `:ROTATION` odrzucać z klasą Plan plan, w którym licznik albo plik zapisywany nazywa się jak archiwum `.old<N>` któregoś z węzłów plikowych, dla każdego N, a źródło deklaracji - dla N nie mniejszego od numeru najbliższego archiwum; archiwum to plik danych, cień, `.meta` z cieniem i segmenty retencji z cieniami.
/// - [plansource.check-file-owners.9~1] za numer najbliższego archiwum brać session, a bez niego numer z pliku licznika (brak pliku to 0); gdy licznika nie da się odczytać, źródeł nie porównywać z archiwami.
///
/// @note #708: magistrala porownuje pliki tylko miedzy instancjami. Do 0.1.16 dwa wyniki w jednym pliku konczyly
///       proces bledem krytycznym przy pierwszym zapisie, a wynik wskazujacy zrodlo - przez `FILE` albo sama
///       nazwe strumienia - kasowal plik uzytkownika w dropStalePlanArtifacts. Segmenty licza sie zawsze, bo
///       start kasuje je takze po poprzednim planie: strumienie `x` i `x_segment_0` nie moga stac obok siebie.
///       Ad-hoc moze zadeklarowac zrodlo, ktore dzialajacy plan wlasnie pisze - niczego to nie kasuje.
///       #740: do 0.1.18 koniec sesji nadpisywal zrodlo o nazwie jej archiwum. Numery tylko rosna, wiec plan
///       raz przyjety nie zostanie z tego powodu odrzucony po restarcie, chyba ze ktos cofnie licznik.
///
/// @param session numer biezacej sesji dla zapytania ad hoc: w pliku licznika stoi juz nastepny
[[nodiscard]] rdb::Refusal checkFileOwners(const qTree &plan, std::string_view defaultStorageDir,
                                           const std::vector<std::string> &streamNames = {}, std::optional<int> session = {});

/// Funkcja checkPlanStorage powinna:
/// - [plansource.check-plan-storage.1~2] wykonywać kolejno checkStorageDirectory, checkFileOwners, checkKeptStores, checkDescriptorFiles, checkDeclaredSources i checkOutputFilesOpenable z tymi samymi argumentami i zwracać pierwszą niepustą odmowę.
/// - [plansource.check-plan-storage.2~1] nie sprawdzać licznika rotacji, który wołający sprawdza osobno przez checkRotationCounter.
///
/// @note Wspolny preflight czterech drog (#473), przed kasowaniem plikow, importem i rezerwacja. Pusta lista
///       oznacza wymiane calego planu; lista nazw - nowe strumienie ad-hoc.
[[nodiscard]] rdb::Refusal checkPlanStorage(qTree &plan, std::string_view defaultStorageDir,
                                            const std::vector<std::string> &streamNames = {}, std::optional<int> session = {});

/// Wynik checkRotationCounter(): pusty `refusal` = plan bez `:ROTATION` albo licznik uzyteczny.
/// @requirements-exempt CounterCheck: Wynik sprawdzenia licznika rotacji; sprawdzenie realizuje funkcja modulu.
struct CounterCheck {
  bool environment{false};  ///< true: pliku nie da sie sprawdzic ani odczytac (K4); false: wadliwa tresc (K2)
  std::string refusal;
};

/// Funkcja checkRotationCounter powinna:
/// - [plansource.check-rotation-counter.1~1] dla planu bez dyrektywy `:ROTATION` ze ścieżką zwracać pusty wynik.
/// - [plansource.check-rotation-counter.2~1] tylko odczytywać licznik przez PersistentCounter::read, bez rezerwowania numeru.
/// - [plansource.check-rotation-counter.3~1] dla brakującego pliku i dla poprawnej wartości zwracać pusty wynik.
/// - [plansource.check-rotation-counter.4~1] dla pliku, którego nie da się odczytać, zwracać environment = true i odmowę ze ścieżką i przyczyną (K4).
/// - [plansource.check-rotation-counter.5~1] dla wadliwej treści zwracać environment = false i odmowę ze ścieżką, przyczyną i instrukcją naprawy albo usunięcia pliku (K2).
///
/// @note #472: ta sama odmowa co checkKeptStores, zanim cokolwiek zostanie zmienione, bo konstruktor
///       PersistentCounter biegnie juz po punkcie bez powrotu. Start reaguje na obie przyczyny inaczej:
///       wadliwa tresc to odmowa planu, nieczytelny plik - awaria srodowiska z planem zachowanym.
///       Nie w `-c` - kompilacja nie musi biec na maszynie z danymi.
[[nodiscard]] CounterCheck checkRotationCounter(const qTree &plan);

/// Funkcja deprecatedFileWarnings powinna:
/// - [plansource.deprecated-file-warnings.1~1] zwracać po jednym ostrzeżeniu na deklarację w przestarzałej formie `DECLARE ... FILE` (#346), z numerem wiersza, nazwą strumienia, ścieżką i słowem wybranym przez zamrożoną regułę.
/// - [plansource.deprecated-file-warnings.2~1] porządkować ostrzeżenia według wiersza deklaracji w planie, nie według kolejności węzłów.
/// - [plansource.deprecated-file-warnings.3~1] przy niepustej liście nazw ograniczać się do strumieni z listy.
///
/// @note Kompilator sortuje wezly po interwale, stad sortowanie po wierszu. Wypisuje je tylko wolajacy z
///       --verbose: bez niego stare plany, testy i narzedzia pomiarowe nie zmieniaja wyjscia. Ad-hoc
///       przekazuje tylko nowo dodawane strumienie.
[[nodiscard]] std::vector<std::string> deprecatedFileWarnings(const qTree &plan,
                                                              const std::vector<std::string> &streamNames = {});

/// Funkcja deviceTimeoutWarnings powinna:
/// - [plansource.device-timeout-warnings.1~1] zwracać po jednym ostrzeżeniu na źródło DEVICE, którego efektywny TIMEOUT (effectiveDeviceTimeout z configured, w trybie z zegarem) jest ściśle dłuższy od interwału strumienia, z wierszem, nazwą, terminem, jego pochodzeniem i interwałem.
/// - [plansource.device-timeout-warnings.2~1] porządkować ostrzeżenia według wiersza deklaracji.
/// - [plansource.device-timeout-warnings.3~1] przy niepustej liście nazw ograniczać się do strumieni z listy.
///
/// @note #347: czekanie dluzsze od interwalu przekracza slot. @p configured pochodzi z `[sources] timeout_s`.
[[nodiscard]] std::vector<std::string> deviceTimeoutWarnings(const qTree &plan, std::optional<double> configured,
                                                             const std::vector<std::string> &streamNames = {});

/// Funkcja deviceTimeoutReport powinna:
/// - [plansource.device-timeout-report.1~1] zwracać po jednym wpisie na każde źródło DEVICE z efektywnym terminem i jego pochodzeniem z effectiveDeviceTimeout ("RQL", "config", "default" albo "no-clock" przy noClock), w kolejności węzłów planu.
/// - [plansource.device-timeout-report.2~1] przy niepustej liście nazw ograniczać się do strumieni z listy.
///
/// @note #347: wpis do dziennika przy starcie epoki i przy imporcie ad-hoc - operator widzi, z jakim terminem
///       naprawde czyta kazde zrodlo.
[[nodiscard]] std::vector<std::string> deviceTimeoutReport(const qTree &plan, std::optional<double> configured, bool noClock,
                                                           const std::vector<std::string> &streamNames = {});

/// Funkcja planStreamNames powinna:
/// - [plansource.plan-stream-names.1~1] zwracać identyfikatory wszystkich węzłów planu poza dyrektywami kompilatora, w kolejności planu.
///
/// @note To nazwy, ktore plan ROSCI na magistrali.
[[nodiscard]] std::vector<std::string> planStreamNames(const qTree &plan);

/// Funkcja planCounterPath powinna:
/// - [plansource.plan-counter-path.1~1] zwracać absolutePathOf ścieżki z pierwszej dyrektywy `:ROTATION` o niepustej ścieżce, a pusty napis, gdy takiej nie ma.
[[nodiscard]] std::string planCounterPath(const qTree &plan);

/// Funkcja planStorageDir powinna:
/// - [plansource.plan-storage-dir.1~1] zwracać ścieżkę z dyrektywy `:STORAGE` planu (przy kilku - z ostatniej), a bez niej defaultStorageDir.
///
/// @note defaultStorageDir to domyslny katalog z konfiguracji. Pusty wynik znaczy "katalog roboczy".
[[nodiscard]] std::string planStorageDir(const qTree &plan, std::string_view defaultStorageDir);

/// Funkcja planStorePaths powinna:
/// - [plansource.plan-store-paths.1~1] zwracać ścieżki plików danych węzłów wynikowych, znormalizowane przez absolutePathOf, w katalogu planStorageDir(plan, defaultStorageDir) i pod nazwą z `FILE` albo identyfikatorem węzła.
/// - [plansource.plan-store-paths.2~1] pomijać dyrektywy, deklaracje i strumienie MEMORY (`VOLATILE` albo `STORAGE memory`).
/// - [plansource.plan-store-paths.3~1] pomijać powtórzenia ścieżki, zachowując kolejność pierwszego wystąpienia.
/// - [plansource.plan-store-paths.4~1] nie uwzględniać przestawienia pliku magazynu przez pole REF istniejącego `.desc`.
///
/// @param defaultStorageDir katalog uzywany, gdy plan nie niesie dyrektywy `:STORAGE` -- ta sama
///        wartosc, ktora launcher dokleja z konfiguracji (`[storage] dir`). Bez niej rezerwacja
///        wskazywalaby katalog roboczy, a plan pisalby gdzie indziej.
///
/// @note Nazwa strumienia chroni tylko deskryptor `<id>.desc`; plik danych bierze `qry.filename` przy klauzuli
///       `FILE`, wiec dwa plany o rozlacznych nazwach moga wskazywac jeden magazyn. Deklaracje sa zrodlami
///       TYLKO DO ODCZYTU (wiele serwerow czytajacych jeden plik jest poprawne - it_multiserver_uniqueness),
///       a `rdb::memoryFile` nie dotyka systemu plikow. Powtorzenie nie wnosi nic, bo roszczenie porownuje
///       wylacznie instancje; dwa strumienie jednego planu przy jednym pliku odrzuca checkFileOwners.
///       ZNANY LIMIT: REF (rdb::StoragePaths::relocateFromRef) z planu nie widac, a czytanie deskryptorow
///       przy roszczeniu byloby operacja dyskowa w sciezce atomowej i krotkiej.
[[nodiscard]] std::vector<std::string> planStorePaths(const qTree &plan, std::string_view defaultStorageDir);

/// Funkcja checkOutputFilesOpenable powinna:
/// - [plansource.check-output-files-openable.1~1] badać węzły wynikowe, z pominięciem dyrektyw, deklaracji i strumieni MEMORY, a przy niepustej liście nazw tylko węzły z listy.
/// - [plansource.check-output-files-openable.2~1] sprawdzać plik `<katalog>/<FILE albo id>`, przy TYPE DEFAULT i DIRECT z RETENTION jego segment `_segment_0`, a przy DEFAULT i POSIXSHD także cień `.shadow`.
/// - [plansource.check-output-files-openable.3~1] istniejący plik otwierać jak akcesor (O_RDWR, O_NOFOLLOW, O_NONBLOCK) i zamykać, odrzucając z klasą Plan plik, który nie jest zwykłym plikiem, a błąd fstat lub close zwracając z klasą Environment i errno.
///   Zakres testow: `PlanSource.output_preflight_scope_segments_shadows_and_permissions`; bledow fstat i close na otwartym deskryptorze nie da sie wywolac z testu - te dwie galezie zostaja bez testu.
/// - [plansource.check-output-files-openable.4~1] błąd otwarcia inny niż ENOENT zwracać z errno, z klasą Plan dla EISDIR i ENOTDIR, a Environment dla pozostałych.
/// - [plansource.check-output-files-openable.5~1] nie tworzyć pliku: dla nieistniejącego odrzucać z klasą Plan brak katalogu nadrzędnego albo rodzica niebędącego katalogiem, a z klasą Environment inny błąd stat rodzica i brak prawa zapisu i przeszukania w nim.
///   Zakres testow: `PlanSource.output_preflight_distinguishes_plan_and_environment_without_creating_files`, `PlanSource.output_preflight_scope_segments_shadows_and_permissions`; rodzic niebedacy katalogiem i inny blad stat rodzica sa nieosiagalne bez wyscigu, bo open() zglasza wczesniej ENOTDIR albo EACCES.
/// - [plansource.check-output-files-openable.6~1] zwracać pierwszą znalezioną odmowę, a pustą, gdy każdy plik da się otworzyć albo utworzyć.
///
/// @note Brak tworzenia pliku chroni nosnik embedded przed zapisem przy kazdym resecie. K2: wadliwa sciezka
///       lub rodzaj pliku; K4: system odmowil operacji (z zachowanym errno).
[[nodiscard]] rdb::Refusal checkOutputFilesOpenable(const qTree &plan, std::string_view defaultStorageDir,
                                                    const std::vector<std::string> &streamNames = {});

/// Funkcja absolutePathOf powinna:
/// - [plansource.absolute-path-of.1~1] dla pustej ścieżki zwracać pusty napis.
/// - [plansource.absolute-path-of.2~1] zwracać weakly_canonical(absolute(path)), a przy błędzie absolute samo path, przy błędzie weakly_canonical - ścieżkę bezwzględną.
///
/// @note Normalizuje sciezke publikowana w slocie magistrali. absolute() PRZED weakly_canonical(): plik
///       licznika przy pierwszym starcie jeszcze nie istnieje, a weakly_canonical nad nieistniejaca sciezka
///       wzgledna zwraca ja bez katalogu roboczego, o ktory w tej normalizacji chodzi.
[[nodiscard]] std::string absolutePathOf(const std::string &path);
