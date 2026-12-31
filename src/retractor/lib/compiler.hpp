#pragma once

#include <cstdint>
#include <expected>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "appConfig.hpp"  // appcfg::kDefaultHistoryMemoryMib
#include "qTree.hpp"      // for qTree, query, token

/// Funkcja requireResolvedForEveryNode powinna:
/// - [compiler.require-resolved-for-every-node.1~1] zwracać "OK", gdy mapa resolved zawiera identyfikator każdego węzła planu, także deklaracji i dyrektyw.
/// - [compiler.require-resolved-for-every-node.2~1] dla pierwszego węzła spoza mapy zwracać przez internalCompilerError status z nazwą przebiegu pass, wielkości quantity i identyfikatorem węzła.
///
/// @note Wspolna bramka przebiegow compiler::computeLogicalOrigin i compiler::computeStartupLatency. Do
///       2026-08-07 wezel pominiety dostawal po cichu domyslne 0, czyli rezim ZANIZAJACY ogon. Legalny plan
///       nie zostawia wezla nierozwiazanego, wiec to defekt kompilatora; regule da sie zlamac tylko z testu
///       jednostkowego, ktory podaje mape wprost - stad deklaracja w naglowku.
[[nodiscard]] std::string requireResolvedForEveryNode(const qTree &plan, const std::map<std::string, int> &resolved,
                                                      std::string_view pass, std::string_view quantity);

/// Przedrostek statusu compile() dla zlamanego niezmiennika kompilatora - bledu w kodzie, a nie
/// w planie. Wolajacy (Engine::compile, demon) odrozniaja go od bledu planu uzytkownika.
inline constexpr std::string_view kInternalCompilerError = "internal compiler error: ";

/// Funkcja internalCompilerError powinna:
/// - [compiler.internal-compiler-error.1~1] zwracać message poprzedzony przedrostkiem kInternalCompilerError.
/// - [compiler.internal-compiler-error.2~1] zapisywać ten sam tekst w logu na poziomie ERROR.
///
/// @note Zlamany niezmiennik kompilatora nie moze wrocic do klienta jako blad jego planu: Engine::compile
///       zglasza go jako Errc::Logic, a demon traktuje jak blad krytyczny.
[[nodiscard]] std::string internalCompilerError(const std::string &message);

/// Funkcja isInternalCompilerError powinna:
/// - [compiler.is-internal-compiler-error.1~1] zwracać true wyłącznie dla statusu zaczynającego się od kInternalCompilerError, czyli błędu wewnętrznego kompilatora, a nie błędu planu.
[[nodiscard]] bool isInternalCompilerError(std::string_view status);

/// Pola jednego strumienia w rekordzie FROM zapytania - patrz compiler::sourceBlocksInFrom().
struct fromBlock {
  int offset;                ///< pierwszy slot
  std::optional<int> width;  ///< liczba slotow; nullopt - okno albo reduktor zmieszaly je z innymi polami sumy
  bool viaInterleave;        ///< strumien jest skladowa przeplotu, wiec jego pol nie da sie odroznic od pol drugiej skladowej
};

/// Obiekt klasy compiler powinien:
/// - [compiler.compiler.1~1] przez compile zwracać OK albo status błędu planu, a złamany niezmiennik kompilatora zgłaszać statusem z przedrostkiem kInternalCompilerError, nigdy wyjątkiem.
/// - [compiler.compiler.2~1] przed rozwinięciem generatorów odrzucać nieznane funkcje, niepoprawną arność i odwołania pól w reduktorach strumieni.
/// - [compiler.compiler.3~1] podczas rozwijania odrzucać niepoprawne generatory, a po ich rozwinięciu, przed wydzieleniem substratów, odrzucać
///   odwołania FROM do strumieni spoza planu i okna AGSE o niedodatnim kroku.
/// - [compiler.compiler.4~1] rozwijać generatory strumieni do N instancji i odrzucać plan, który po rozwinięciu przekracza limit liczby strumieni.
/// - [compiler.compiler.5~1] sprowadzać każdą klauzulę FROM do jednego operatora strumieniowego przez wydzielenie strumieni pośrednich (substratów) o nazwach mieszczących się w budżecie długości, i odrzucać różne programy pod tą samą nazwą substratu.
/// - [compiler.compiler.6~1] rozwijać wieloznaczniki schematu, rozwiązywać interwały strumieni, odwołania pól i okna rekordowe, wyznaczać typy pól i odrzucać warunki reguł o niewłaściwym kształcie.
/// - [compiler.compiler.7~1] wyliczać dla każdego węzła origin i ogon dokładną arytmetyką wymierną, odrzucając plan z węzłem bez wyliczonej wartości.
/// - [compiler.compiler.8~1] wyznaczać pojemność historii każdego strumienia wymaganą przez konsumentów i odrzucać plan przekraczający budżet
///   pamięci historii ustawiony przez setHistoryMemoryBudget; domyślną retencję dyskową z setDefaultRetention stosować
///   do niedeklarowanych strumieni w magazynach DEFAULT i DIRECT bez własnego RETENTION.
/// - [compiler.compiler.9~1] zwracać plan w porządku topologicznym, w którym każdy producent poprzedza swoich konsumentów, niezależnie od tego, które optymalizacje zadziałały.
/// - [compiler.compiler.10~1] stosować optymalizacje faktoryzacji przesunięć przez przeplot, deduplikacji substratów, upraszczania wyrażeń i współdzielenia równoważnych SELECT wyłącznie za odpowiednim przełącznikiem RDB_OPT_*, tak aby wyłączenie każdego z nich nie zmieniało wartości wyników, a ogon co najwyżej wydłużało.
/// - [compiler.compiler.11~1] po każdej optymalizacji sprawdzać, że nazwy pól widoczne dla użytkownika nie zmieniły się, i odrzucać plan, gdy zmieniły się.
///   Kontrola strukturalna: compiler.cpp - snapshot i verifyUserFieldNamesPreserved po kazdym z czterech przebiegow; odmowa zmiany nazw ma jawny status. Test sprawdza zachowanie nazw, nie wymusza odmowy.
/// - [compiler.compiler.12~1] przez importFrom dopisywać do planu węzły źródła nieobecne w nim, z pominięciem dyrektyw, zwracać ich nazwy i ograniczać współdzielenie SELECT w następnej kompilacji do tych węzłów, tak aby nie przepisać istniejących instancji strumieni.
/// - [compiler.compiler.13~1] przez reset kasować stan zebrany podczas kompilacji, zachowując powiązanie z tym samym planem, tak aby kompilacja nowego planu nie widziała strumieni poprzedniego.
/// - [compiler.compiler.14~1] przez unboundedDiskStreams zwracać strumienie wynikowe zapisywane na dysku bez granicy retencji wraz z powodem.
/// - [compiler.compiler.15~1] program prawej strony akcji SET (#531) prowadzić przez te same kontrole, rozwiązanie odwołań i uproszczenia co warunek reguły,
///   a plan, w którym jego typ nie jest typem zmiennej z deklaracji albo nie daje się ustalić, odrzucać z pozycją celu, nazwą reguły i oboma typami (D4);
///   regułę SET na rodzinie generatora strumieni odrzucać, bo jej kopie w instancjach pisałyby jedną zmienną z tym samym numerem w tekście.
/// - [compiler.compiler.16~1] w odmowie niezgodnego typu prawej strony SET (D4) podpowiadać deklarację `VAR <nazwa> : <typ wyrażenia> = ...`, gdy typ wyrażenia jest skalarem INTEGER, UINT, FLOAT, DOUBLE albo RATIONAL (#546, H4); dla innych typów zostawiać komunikat bez podpowiedzi.
/// - [compiler.compiler.17~1] nie stosować faktoryzacji przesunięć przez przeplot w planie deklarującym choćby jedną zmienną VAR (#626), bo skrócony ogon zmieniałby wartość odczytu ?VAR i chwilę wykonania reguły DO SET, także reguły dołączonej później ad hoc.
/// - [compiler.compiler.18~1] w `SELECT *` z pojedynczego źródła nadawać polu nazwę `<źródło>_<k>`, gdzie k jest pozycją pola w rekordzie źródła liczoną od zera, niezależnie od pozostałych zapytań planu, ich nazw i kolejności (#738).
/// - [compiler.compiler.19~1] nazwę pola bez nazwy strumienia, obecną w obu różnych źródłach sumy strumieni, odrzucać ze wskazaniem zapisu przez indeks dla każdego z nich, niezależnie od przełączników RDB_OPT_*.
/// - [compiler.compiler.20~1] po udanej kompilacji przez fieldNameWarnings zwracać po jednym ostrzeżeniu na odwołanie po nazwie z listy SELECT i z reguły, które w wydaniu 0.1.18 wskazywało inne pole, z zapisem obu pól przez indeks; odwołanie do nazwy, którą miało tylko 0.1.18, odrzucać z zapisem dawnego pola.
/// - [compiler.compiler.21~1] zastępować substrat strumieniem użytkownika tylko wtedy, gdy pole k tego strumienia jest niezmienioną kopią slotu k rekordu FROM, jego retencja zostawia co najmniej tyle rekordów co retencja substratu, a każde odwołanie planu czyta po zastąpieniu ten sam slot co przed nim (#745).
/// - [compiler.compiler.22~1] przy ponownej kompilacji planu nie łączyć deduplikacją węzła skompilowanego wcześniej z węzłem o innej nazwie, tak aby dołączenie zapytania nie zmieniało źródeł działających strumieni (#745).
/// - [compiler.compiler.23~1] odwołanie do składowej przeplotu odrzucać tak samo niezależnie od przełączników RDB_OPT_*: przed pierwszym przebiegiem za przełącznikiem wiązać nazwy pól ze strumieniami i sprawdzać składowe, a faktoryzacji przesunięć nie stosować, gdy plan nazywa węzeł przeplotu, który by utworzyła lub użyła ponownie (#749).
/// - [compiler.compiler.24~1] przeplot składowych o różnej liczbie pól płaskich odrzucać niezależnie od listy pól i przełączników RDB_OPT_*, z nazwą zapytania użytkownika oraz nazwą i liczbą pól każdej składowej, a w planie z pętlą zgłaszać pętlę (#754).
/// - [compiler.compiler.25~1] odwołanie `strumień.pole` do strumienia spoza planu odrzucać z nazwą tego strumienia, a do rodziny generatora ze wskazaniem instancji: na liście pól, w warunku reguły i po prawej stronie SET; w regule odrzucać także `x[_]` i `$`, tak aby przyjęty plan nie zawierał nierozwiązanego odwołania (#758).
/// - [compiler.compiler.26~1] w odwołaniu po nazwie czytać pełną nazwę strumienia i pola, także ze znakiem `$` (#758).
/// - [compiler.compiler.27~1] okno rekordowe z listy SELECT nad strumieniem innym niż strumień z FROM zapytania odrzucać tym samym komunikatem co odwołanie bez okna, niezależnie od szerokości okna, pozostałych zapytań planu i przełączników RDB_OPT_* (#757).
/// - [compiler.compiler.28~1] plan, w którym strumień użytkownika albo deklaracja nosi nazwę substratu, odrzucać z tą nazwą niezależnie od kolejności zapytań i przełączników RDB_OPT_*, także przy dołączaniu zapytania do działającego planu; nazwę zgodną z konwencją kompilatora przyjmować, dopóki w planie nie powstaje taki substrat (#747).
/// - [compiler.compiler.29~1] plan, w którym dwa strumienie użytkownika albo deklaracje mają tę samą nazwę, odrzucać z tą nazwą, także przy równych definicjach, niezależnie od ich kolejności i przełączników RDB_OPT_*; powtórzonych dyrektyw nie traktować jak strumieni (#763).
/// - [compiler.compiler.30~1] z listy `X.*` oddawać tylko pola strumienia `X`, o nazwach `X_0`, `X_1`, ..., a cały rekord FROM pod nazwami z `*`, gdy `X` wypełnia go samo albo jest nazwą zapytania; `X` spoza FROM, spoza planu i bez spójnego bloku pól w FROM odrzucać, niezależnie od przełączników RDB_OPT_* (#756).
/// - [compiler.compiler.31~1] zapytanie dołączane do działającego planu, które powtarza podwyrażenie jego strumienia pośredniego, przyjmować także wtedy, gdy optymalizacja przepisała program tego strumienia: czytać z niego bez zmiany jego programu i bez dodatkowych strumieni pośrednich, a nazwy w zapytaniu rozwiązywać według pierwotnego podwyrażenia (#748).
/// - [compiler.compiler.32~1] odwołanie z listy SELECT w każdym zapisie (`X[k]`, `X.pole`, `pole`, `pole[k]`, `X[_]`, `X.*`) odrzucać, gdy wskazuje slot spoza bloku pól strumienia w rekordzie FROM albo gdy okno lub reduktor nad sumą zmieszały te pola z innymi, także przy oknie o tylu pozycjach, ile pól ma suma; pozycję i szerokość bloku brać z tego samego, pierwszego wystąpienia strumienia, niezależnie od przełączników RDB_OPT_* i także przy dołączaniu zapytania do działającego planu (#764).
/// - [compiler.compiler.33~1] odwołanie z listy SELECT do strumienia spoza FROM zapytania odrzucać z nazwami, które napisał użytkownik, niezależnie od pozostałych zapytań planu i przełączników RDB_OPT_*, także gdy to samo odwołanie stoi w kilku zapytaniach (#765).
/// - [compiler.compiler.34~1] współdzielić obliczenie zapytań o przestawionych składnikach sumy tylko wtedy, gdy każde odwołanie z listy SELECT czyta w obu to samo pole: także gdy jeden strumień stoi pod oboma składnikami albo suma jest składową przeplotu lub operandem okna czy reduktora; zapytania o składnikach z różnych źródeł nadal mają wspólny strumień (#766).
/// - [compiler.compiler.35~1] regułę na całej rodzinie generatora dawać każdej instancji tak, jakby ręcznie zapisano ją z nazwą tej instancji: nazwa rodziny w warunku, w zapisie `rodzina[k]` i `rodzina.pole`, oznacza rekord instancji; regułę `ON rodzina$k` dawać tylko instancji k, także z akcją SET, a SET na całej rodzinie odrzucać (#760).
/// - [compiler.compiler.36~1] w zapytaniu dołączanym do działającego planu czytać `rodzina[k]` w klauzuli FROM jako działający strumień `rodzina$k`, a `k` spoza zakresu instancji odrzucać z tym zakresem; w planie z pliku rozwijać tylko rodziny z jego tekstu (#761).
struct compiler {
  explicit compiler(qTree &coreInstance) : coreInstance(coreInstance) {};
  compiler() = delete;

  std::string compile();
  std::vector<std::string> importFrom(qTree &source);

  /// Kasuje stan zebrany podczas kompilacji, zostawiajac wiazanie z tym samym drzewem.
  ///
  /// Potrzebne przy przeladowaniu planu w locie (`xqry --reset`): referencja `coreInstance`
  /// jest nierebindowalna, wiec plan wymienia sie PRZEZ ZAWARTOSC tego samego obiektu.
  /// Bez wyczyszczenia zapamietanych odwolan kompilacja nowego planu widzialaby strumienie
  /// poprzedniego.
  void reset();

  /// Budzet pamieci historii planu w MiB, `[limits] history_memory_mib` (A2 M11).
  ///
  /// Setter, a nie argument konstruktora, bo kompilator launchera powstaje, zanim wczyta sie
  /// konfiguracja. Wartosc domyslna jest wartoscia domyslna KLUCZA, a nie konfiguracja operatora,
  /// wiec kazde miejsce kompilujace plan w procesie serwera musi ja ustawic: start i `-c`
  /// (launcher), getAdHoc, attachAdHocRule i validatePlanText.
  void setHistoryMemoryBudget(int mib) { historyMemoryMib_ = mib; }

  /// Retencja strumieni plikowych bez RETENTION, `[storage] default_retention` (D8). Pusta = brak
  /// retencji. Ustawiana w tych samych miejscach co setHistoryMemoryBudget - inaczej .desc tego
  /// samego strumienia zalezalby od kanalu, ktorym przyszedl plan.
  void setDefaultRetention(rdb::retention_t retention) { defaultRetention_ = retention; }

  /// Strumienie skompilowanego planu rosnace na dysku bez granicy: nazwa i powod (D8).
  [[nodiscard]] std::vector<std::pair<std::string, std::string>> unboundedDiskStreams() const;

  /// Odwolania po nazwie pola, ktore w wydaniu 0.1.18 wskazywaly inne pole (#738), w kolejnosci planu.
  /// Wazne po udanym compile().
  [[nodiscard]] const std::vector<std::string> &fieldNameWarnings() const { return fieldNameWarnings_; }

 private:
  qTree &coreInstance;
  int historyMemoryMib_       = appcfg::kDefaultHistoryMemoryMib;
  bool restrictSelectSharing_ = false;
  std::set<std::string> selectSharingScope_;
  rdb::retention_t defaultRetention_{.segments = 0, .capacity = 0};
  /// Nazwy strumieni, po których sięgnął UŻYTKOWNIK, per zapytanie - sprawdzane przez bramkę
  /// przeplotu w checkInterleaveReferences(). Zbierane z dwóch miejsc, bo formy zapisu różnią się
  /// momentem, w którym znana jest nazwa strumienia:
  ///  * `A[0]` i `A.pole` - snapshotNamedSourceRefs(), przed pierwszym przebiegiem, bo później
  ///    buildOutputSchema() syntetyzuje własne PUSH_ID2 i typ tokenu przestaje odróżniać
  ///    użytkownika od kompilatora (te syntetyczne dwuznaczne nie są);
  ///  * goła nazwa pola - resolveTokenReferences(), bo nazwa strumienia powstaje dopiero
  ///    z wyszukania pola w schematach argumentów. PUSH_ID3 wystawia wyłącznie parser.
  std::map<std::string, std::set<std::string>> namedSourceRefs_;
  /// Szerokosc rekordu FROM i bloki strumieni w nim, zapamietane na czas resolveFieldReferences().
  /// Przebieg przepisuje wylacznie tokeny programow pol, wiec schematy i programy FROM sie w nim nie
  /// zmieniaja. Bez pamieci descriptorFrom() budowal sie od nowa dla kazdego odwolania, czyli
  /// kwadratowo wzgledem szerokosci wezla: `SELECT * FROM src@(1,65536)` kompilowal sie ok. 2 minut.
  std::map<std::string, int> fromWidthMemo_;
  std::map<std::string, std::map<std::string, fromBlock>> fromBlocksMemo_;
  std::vector<std::string> fieldNameWarnings_;
  /// Programy dzialajacych substratow, ktorym extractIntermediateStreams() przywrocilo na czas rozwiazywania nazw
  /// program pierwotny (#748); oddaje je returnRunningPrograms().
  std::map<std::string, std::list<token>> runningPrograms_;
  [[nodiscard]] std::string checkRecordShape(const query &q, std::int64_t *planElements) const;
  std::string checkInputRecord(query &q);
  /// "OK" i schemat w `schema` albo status odmowy (schemat nietkniety). Status, a nie
  /// std::expected<std::list<field>, std::string>: GCC 14 z -O2 zglaszal na tej postaci falszywe
  /// -Wfree-nonheap-object (napis w unii expected po inliningu).
  [[nodiscard]] std::string buildOutputSchema(const std::string &sName1, const std::string &sName2, token &cmd_token,
                                              std::list<field> &schema);
  [[nodiscard]] std::optional<rdb::rField> sourceFieldAt(const std::string &streamId, int flatIndex) const;
  std::string composeStreamName(const std::string &sName1, const std::string &sName2, const token &cmd);
  std::string resolveTokenReferences(std::list<token> &lProgram, query &q, const std::string &ruleName);
  std::string checkInputSlot(query &q, const std::string &stream, int slot, const std::string &text);
  void snapshotNamedSourceRefs();

  // compile chain steps
  std::string checkFunctionCalls();
  std::string checkStreamReducerFieldRefs();
  std::string expandStreamGenerators();

  /// Kazde odwolanie do strumienia w klauzuli FROM wskazuje strumien planu, a okno `@` ma krok
  /// dodatni. Pierwszy przebieg po rozwinieciu generatorow: kazdy pozniejszy siega po wezly przez
  /// qTree::getQuery() i query::descriptorFrom(), ktore traktuja oba warunki jako niezmienniki.
  std::string checkStreamReferences();
  std::string substituteOrdinal(query &instance, int ordinal);
  std::string resolveStreamIntervals();
  std::string extractIntermediateStreams();
  void returnRunningPrograms();
  void eraseUnreferencedSubstrats();
  std::string expandSchemaWildcards();
  std::string keepFieldsOfStream(query &q, const std::string &name);
  std::string expandIndexWildcards(query &q);
  std::string checkFieldNameReferences();
  std::string checkFieldNames(const std::list<token> &program, query &q, const std::string &ruleName);
  std::string resolveFieldReferences();
  std::string checkInterleaveReferences();
  std::string resolveWindowAggregates();
  std::string inferFieldShapes();
  std::string checkRuleConditionShapes();
  std::string localizeFieldOffsets();
  std::map<std::string, fromBlock> sourceBlocksInFrom(query &q);
  void collectSourceBlocks(const query &node, fromBlock record, bool reshaped, std::map<std::string, fromBlock> &result);
  std::vector<std::optional<int>> referencedInputSlots(query &q);
  std::string validateSubstratNameUniqueness();
  std::string validateConstraints();
  std::expected<std::map<std::string, int>, std::string> computeRequiredCapacities();
  std::string applyCapacitiesToStreams(const std::map<std::string, int> &capMap);
  std::string checkHistoryMemory();
  std::string applyDiskRetention();
  [[nodiscard]] std::map<std::string, std::vector<std::string>> snapshotUserFieldNames() const;
  [[nodiscard]] std::string verifyUserFieldNamesPreserved(const std::map<std::string, std::vector<std::string>> &before) const;
  std::string computeLogicalOrigin();
  std::string computeStartupLatency();
  std::string factorMatchedHashTimeMoves();
  std::string simplifyFieldExpressions();
  void retargetSchemaReferences(query &q, const std::string &oldName, const std::string &newName);
  void replaceStreamReferences(const std::string &oldName, const std::string &newName);
  bool canReplaceSubstrat(const query &substrat, query &user);
  std::string deduplicateSubstrats();
  std::string shareEquivalentSelectComputations();
};
