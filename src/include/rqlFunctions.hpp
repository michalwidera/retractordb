#pragma once

#include <cctype>

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

/// Jedna lista funkcji skalarnych RQL - wspolna dla kontroli w kompilatorze i dla
/// ewaluatora. Do 2026-08-30 listy byly dwie i rozjezdzaly sie w OBIE strony:
///
/// - `RQL.g4` wymienial `Abs`, `Sign`, `Chr`, `Length`, `ToNumber`, `ToTimeStamp`,
///   `FloatCast`, `IntCast`, `Count`, `Crc`, `Sum`, `IsZero`, `IsNonZero`, ktorych
///   ewaluator nie znal. Program kompilowal sie czysto, a `-c` przechodzilo - proces
///   ginal dopiero w wykonaniu na `Unsupported function call`. `Abs`, `IsZero` i `IsNonZero`
///   zostaly wtedy zaimplementowane, `Length` doszedl 30.08.2026, reszta znikla;
/// - `round`, `trunc`, `sin`, `cos`, `tan`, `log` i `log2` byly zaimplementowane
///   w ewaluatorze, ale nie stalo ich w gramatyce, wiec byly nieosiagalne z RQL.
///
/// Nazwy dopasowuje sie BEZ WZGLEDU na wielkosc liter, bo do 2026-08-29 wielkosc liter
/// byla czescia skladni: `Sqrt(x)` przechodzilo, `sqrt(x)` bylo bledem skladni, a dla
/// `to_integer` i `isnull` bylo odwrotnie.
///
/// `canonical` jest postacia zapisywana do tokena - NIE ta, ktora napisal autor
/// zapytania. To jest istotne w dwoch miejscach naraz:
///
/// - zrzuty planu pokazuja `CALL(Sqrt)` i tak wygladaja wzorce testow integracyjnych
///   oraz zapisy planow pilota H9 w `test/research_gate/h9/pilot/out/`; kanonizacja
///   pozwala dopuscic dowolna pisownie w zrodle bez ruszania ani jednego z tych plikow;
/// - `RQLParser::exitExpression` i `exprSimplify` porownuja `getStr_() == "to_string"`
///   doslownie. Bez kanonizacji `TO_STRING(x:16)` przeszloby te warunki bokiem i dalo
///   zla szerokosc pola w deskryptorze.
///
/// Ograniczenia gramatyki (do 2026-12-08 w `src/retractor/lib/CLAUDE.md`). Pilnuja ich
/// `rule_guards` (brak `COMMA` w `function_call`, nazwa nie koliduje z tokenem leksera)
/// i `every_rql_function_has_an_evaluator_branch` (kazdy wiersz ma galaz w ewaluatorze);
/// nowa funkcja nie wymaga zmiany gramatyki, tylko wiersza ponizej i galezi ewaluatora:
///
/// - BEZ `COMMA` w argumentach: `select_list` rozdziela wyrazenia przecinkiem, a tryb SLL
///   ANTLR4 ignoruje kontekst stosu wywolan, wiec `f(a, b)` w wielopozycyjnym SELECT
///   parsuje sie jako `f(a)` i osobna pozycja listy `b`;
/// - gramatyka ma dokladnie dwa ksztalty: `f(expr)` i `f(expr : int_const)`. Drugi nalezy
///   tylko do `to_string`: `N` (literal albo stala `LET` `?NAZWA`, #440) to zadeklarowana
///   szerokosc pola wyjsciowego niesiona w tokenie jako `IDXPAIR`, nie wartosc na stosie.
///   Funkcja z dwoma OBLICZANYMI argumentami potrzebuje nowej alternatywy gramatyki
///   (sprawdzone: `fn=ID '(' expression_factor ( COLON expression_factor )* ')'` parsuje sie)
///   i wiersza arnosci;
/// - `MIN`, `MAX`, `AVG`, `SUMC` sa tokenami leksera, wiec minimum skalarne potrzebuje innej
///   nazwy. Sluza reduktorowi strumienia `MIN(s)` we `FROM` i agregatowi okna rekordow
///   `MIN(expr : N)` w wyrazeniu `SELECT` (`window_agg`), ktory dzieli ksztalt `expr : N`
///   z `to_string`, ale nie jego znaczenie.
namespace rdb {

/// @requirements-exempt RqlFunction: Rekord katalogu funkcji RQL: nazwy i dopuszczalna liczba argumentow.
struct RqlFunction {
  std::string_view canonical;
  int minArgs;
  int maxArgs;
  /// Druga dopuszczalna pisownia w zapytaniu (2026-09-14: skroty konwersji, zeby zapis potoku
  /// miescil sie w kolumnie artykulu). Parser zapisuje do tokena `canonical`, wiec skrot nie siega
  /// ani ewaluatora, ani typowania, ani zrzutow planu.
  ///
  /// Skrot dziala bez wzgledu na wielkosc liter, z JEDNYM wyjatkiem: `FLOAT` i `Float` leksuja sie
  /// jako token typu z DECLARE (RQL.g4), a nie jako ID, wiec `Float(x)` jest bledem skladni.
  /// Dziala `float(x)`.
  std::string_view alias;
};

/// Arnosc jest DANYMI, nie ksztaltem gramatyki. Gramatyka zna dzis dwa ksztalty
/// wywolania (jednoargumentowy i `to_string(expr : N)`), ale liczbe argumentow
/// sprawdza compiler::checkFunctionCalls() z tej tabeli. Gdy pojawi sie funkcja
/// dwuargumentowa nad wyrazeniami, zmienia sie tabela i jedna alternatywa w regule
/// `function_call` - reszta potoku zostaje bez zmian.
///
/// UWAGA na przyszly `min(a, b)`: `MIN`, `MAX`, `AVG` i `SUMC` sa tokenami leksera
/// stojacymi PRZED `ID` (reduktory strumieniowe), wiec `min` nigdy nie zaleksuje sie
/// jako nazwa funkcji skalarnej. Skalarne minimum bedzie musialo nazywac sie inaczej.
inline constexpr std::array<RqlFunction, 21> kRqlFunctions{{
    {.canonical = "Sqrt", .minArgs = 1, .maxArgs = 1},       //
    {.canonical = "Ceil", .minArgs = 1, .maxArgs = 1},       //
    {.canonical = "Floor", .minArgs = 1, .maxArgs = 1},      //
    {.canonical = "Abs", .minArgs = 1, .maxArgs = 1},        //
    {.canonical = "round", .minArgs = 1, .maxArgs = 1},      //
    {.canonical = "trunc", .minArgs = 1, .maxArgs = 1},      //
    {.canonical = "sin", .minArgs = 1, .maxArgs = 1},        //
    {.canonical = "cos", .minArgs = 1, .maxArgs = 1},        //
    {.canonical = "exp", .minArgs = 1, .maxArgs = 1},        //
    {.canonical = "tan", .minArgs = 1, .maxArgs = 1},        //
    {.canonical = "log", .minArgs = 1, .maxArgs = 1},        //
    {.canonical = "log2", .minArgs = 1, .maxArgs = 1},       //
    {.canonical = "isnull", .minArgs = 1, .maxArgs = 1},     //
    {.canonical = "null2zero", .minArgs = 1, .maxArgs = 1},  // NULL -> 0; wartosc nie-NULL przechodzi bez zmian
    {.canonical = "IsZero", .minArgs = 1, .maxArgs = 1},     //
    {.canonical = "IsNonZero", .minArgs = 1, .maxArgs = 1},  //
    {.canonical = "Length", .minArgs = 1, .maxArgs = 1},     // WYLACZNIE nad napisem - argument liczbowy jest bledem wykonania
    {.canonical = "to_integer", .minArgs = 1, .maxArgs = 1, .alias = "int"},  // `INT` to token typu
    {.canonical = "to_float", .minArgs = 1, .maxArgs = 1, .alias = "float"},  // `FLOAT`/`Float` to token typu
    {.canonical = "to_double", .minArgs = 1, .maxArgs = 1, .alias = "real"},  //
    {.canonical = "to_string",
     .minArgs   = 1,
     .maxArgs   = 2,
     .alias     = "str"},  // drugi argument to ZADEKLAROWANA SZEROKOSC pola, nie wartosc na stosie
}};

/// Funkcja findRqlFunction powinna:
/// - [rqlfunctions.find-rql-function.1~1] zwracać wpis tabeli kRqlFunctions, którego nazwa kanoniczna albo niepusty skrót jest równy podanej nazwie bez względu na wielkość liter.
/// - [rqlfunctions.find-rql-function.2~1] dla nazwy nieznanej zwracać nullopt.
inline std::optional<RqlFunction> findRqlFunction(std::string_view name) {
  const auto sameIgnoringCase = [](std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
             return std::tolower(x) == std::tolower(y);
           });
  };

  const auto *const it = std::ranges::find_if(kRqlFunctions, [&](const RqlFunction &fn) {
    return sameIgnoringCase(fn.canonical, name) || (!fn.alias.empty() && sameIgnoringCase(fn.alias, name));
  });
  if (it == kRqlFunctions.end()) return std::nullopt;
  return *it;
}

}  // namespace rdb
