#include "expressionEvaluator.hpp"

#include <fmt/format.h>
#include <spdlog/spdlog.h>
#include <boost/container/small_vector.hpp>

#include <algorithm>  // std::ranges::transform
#include <boost/regex.hpp>
#include <cctype>      // std::tolower
#include <cmath>       // sqrt, std::fabs
#include <cstdint>     // std::int64_t
#include <cstdlib>     // atoi
#include <functional>  // std::function
#include <limits>      // std::numeric_limits
#include <optional>
#include <stack>
#include <string>
#include <string_view>
#include <type_traits>  // std::is_same_v
#include <utility>      // std::cmp_greater_equal
#include <variant>

#include "checkedArith.hpp"
#include "rdb/convertTypes.hpp"
#include "rdb/error.hpp"
#include "rdb/probe.hpp"

static cast<rdb::descFldVT> castFldVT;

expressionEvaluator::expressionEvaluator(/* args */) = default;

// Ewaluator nie rzuca. Wartosc, ktorej nie da sie policzyc dla tych operandow (operator na
// napisach, para w kontekscie logicznym, funkcja spoza listy), wraca jako Errc::Eval - ten sam
// tekst, ktory dawniej niosl std::runtime_error. Brak wyniku w zbiorze wartosci (dzielenie przez
// zero, przepelnienie) NIE jest bledem i zostaje NULL-em, jak dotad. Zlamany niezmiennik
// ewaluatora (typy rozne PO normalizacji) to RDB_ASSERT.
//
// Funkcje operacji zwracaja sama wartosc, a blad zglaszaja przez `error` - stala tresc, ktora
// eval() zamienia na Errc::Eval; pusty widok znaczy "bez bledu". Pomiar trend.py (#511):
// Result<descFldVT> na kazdym kroku kosztowal +61 % instrukcji eval() na planach H9,
// std::expected<descFldVT, std::string_view> wciaz jedno przeniesienie wariantu za duzo (+0,4 % Ir),
// a std::optional<std::string_view> &error +0,5 % przez zmiane wklejania. Po ustawieniu `error`
// wartosc zwrocona nie ma znaczenia. Tresci sa literalami o statycznym czasie zycia - widok na
// napis tymczasowy bylby tu bledem.
static std::unexpected<rdb::Error> evalError(std::string message) { return rdb::fail(rdb::Errc::Eval, std::move(message)); }

/// Zgloszenie bledu z funkcji operacji: tresc do `error`, wartosc bez znaczenia.
static rdb::descFldVT failWith(std::string_view &error, std::string_view message) {
  error = message;
  return {};
}

using pairRef = std::pair<const rdb::descFldVT &, const rdb::descFldVT &>;

/// Nazwa funkcji złożona do małych liter. Nazwy pochodzą z gramatyki, więc ASCII wystarcza,
/// a wynik mieści się w SSO - dopasowanie nazwy nie alokuje.
static std::string lowercased(std::string text) {
  std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return text;
}

bool isNullValue(const rdb::descFldVT &value) { return std::holds_alternative<std::monostate>(value); }

std::optional<bool> toLogicValue(const rdb::descFldVT &value, std::string_view &error) {
  using LogicResult = std::optional<bool>;
  return std::visit(
      Overload{[](std::monostate) -> LogicResult { return std::nullopt; }, [](uint8_t a) -> LogicResult { return a != 0; },
               [](int a) -> LogicResult { return a != 0; }, [](unsigned a) -> LogicResult { return a != 0; },
               [](double a) -> LogicResult { return a != 0.0; }, [](float a) -> LogicResult { return a != 0.0F; },
               [](boost::rational<int> a) -> LogicResult { return a != boost::rational<int>(0); },
               [](const std::string &a) -> LogicResult { return !a.empty(); },
               [&error](std::pair<int, int>) -> LogicResult {
                 error = "toLogicValue: INTPAIR type not supported in logical context";
                 return std::nullopt;
               },
               [&error](const std::pair<std::string, int> &) -> LogicResult {
                 error = "toLogicValue: IDXPAIR type not supported in logical context";
                 return std::nullopt;
               }},
      value);
}

rdb::descFldVT logicResultAsType(bool value, const rdb::descFldVT &typeRef, std::string_view &error) {
  using Value = rdb::descFldVT;
  return std::visit(
      Overload{[value](uint8_t) -> Value { return static_cast<uint8_t>(value ? 1 : 0); },
               [value](int) -> Value { return value ? 1 : 0; }, [value](unsigned) -> Value { return value ? 1U : 0U; },
               [value](double) -> Value { return value ? 1.0 : 0.0; }, [value](float) -> Value { return value ? 1.0F : 0.0F; },
               [value](boost::rational<int>) -> Value { return boost::rational<int>(value ? 1 : 0); },
               [](std::monostate) -> Value { return std::monostate{}; },
               // Wynik logiczny nad napisem jest INTEGER, nie napisem `"1"`/`"0"`: `"0"` jest niepusty,
               // wiec toLogicValue() czytal go jako PRAWDE i `NOT ('a' = 'b')` dawalo falsz.
               [value](const std::string &) -> Value { return value ? 1 : 0; },
               [&error](std::pair<int, int>) -> Value {
                 error = "logicResultAsType: INTPAIR type not supported";
                 return {};
               },
               [&error](const std::pair<std::string, int> &) -> Value {
                 error = "logicResultAsType: IDXPAIR type not supported";
                 return {};
               }},

      typeRef);
}

rdb::descFldVT logicResultTypeRef(const rdb::descFldVT &a, const rdb::descFldVT &b) {
  if (!isNullValue(a)) return a;
  if (!isNullValue(b)) return b;
  return a;
}

/// Operandy sprowadzone do wspolnego typu: wygrywa wyzszy indeks wariantu. Zgodne typy wracaja
/// jako referencje do oryginalow, bez kopii. Przy roznych promowana strona laduje w `promoted`,
/// ktore daje wolajacy i ktore musi zyc tak dlugo jak wynik (#289).
///
/// NULL wychodzi z normalizacji po stronie, ktora byla NULL albo nie ma reprezentacji w typie
/// docelowym (ujemny INTEGER promowany do UINT - castFldVT daje wtedy NULL). Monostate ma
/// najwyzszy indeks, wiec NULL na wejsciu promuje druga strone do NULL. Wolajacy sprawdza
/// operandy PO normalizacji i jednym warunkiem obsluguje oba przypadki - z jednym wyjatkiem:
/// para INTEGER/UINT idzie wtedy do signedUnsignedOrNull(), ktory liczy ja dokladnie.
pairRef normalize(const rdb::descFldVT &a, const rdb::descFldVT &b, rdb::descFldVT &promoted) {
  if (a.index() == b.index()) return {a, b};

  if (a.index() > b.index()) {
    promoted = castFldVT(b, static_cast<rdb::descFld>(a.index()));
    return {a, promoted};
  }
  promoted = castFldVT(a, static_cast<rdb::descFld>(b.index()));
  return {promoted, b};
}

/// Wynik z checkedArith jako wartosc wyrazenia. Przepelnienie INTEGER albo RATIONAL nie ma wyniku
/// w zbiorze wartosci typu, wiec jest NULL - ta sama decyzja co przy dzieleniu przez zero ponizej.
/// Do 2026-09-14 wynik zawijal sie po cichu: `9/1 * 1000000000` zapisywalo 410065408/1.
template <typename T>
rdb::descFldVT orNull(const std::optional<T> &value) {
  return value.has_value() ? rdb::descFldVT{*value} : rdb::descFldVT{std::monostate{}};
}

namespace {

/// Para INTEGER z UINT, w kolejnosci operandow, jako liczby dokladne - int64 miesci obie.
std::optional<std::pair<std::int64_t, std::int64_t>> signedUnsignedPair(const rdb::descFldVT &a, const rdb::descFldVT &b) {
  if (const auto *x = std::get_if<int>(&a))
    if (const auto *y = std::get_if<unsigned>(&b)) return std::pair<std::int64_t, std::int64_t>{*x, *y};
  if (const auto *x = std::get_if<unsigned>(&a))
    if (const auto *y = std::get_if<int>(&b)) return std::pair<std::int64_t, std::int64_t>{*x, *y};
  return std::nullopt;
}

/// Wynik pary INTEGER/UINT w typie UINT - tym samym, ktory dalby normalize(). NULL, gdy wynik
/// nie ma w nim reprezentacji.
rdb::descFldVT asUintOrNull(std::int64_t value) {
  if (!std::in_range<unsigned>(value)) return std::monostate{};
  return static_cast<unsigned>(value);
}

/// Galaz NULL po normalize() w + - * / i szesciu porownaniach.
///
/// Dla pary INTEGER/UINT NULL z promocji znaczy ujemny INTEGER, ktory nie ma reprezentacji w UINT
/// (od da67e5a3). Nie znaczy jednak, ze nie ma jej WYNIK: `u + i` dla u = 10, i = -2 to 8. Wynik
/// liczy sie wiec na wartosciach dokladnych - kazde + - * / z int i unsigned miesci sie w int64 -
/// i dopiero on jest zawezany do UINT; porownanie jest dokladne i daje UINT 1/0, jak porownanie
/// dwoch UINT. Nieujemny INTEGER tu nie trafia: promocja sie udaje, a arytmetyka UINT z kontrola
/// zakresu daje ten sam wynik. Kazdy inny NULL, w tym NULL na wejsciu, zostaje NULL.
rdb::descFldVT signedUnsignedOrNull(const rdb::descFldVT &a, const rdb::descFldVT &b, command_id op) {
  const auto pair = signedUnsignedPair(a, b);
  if (!pair.has_value()) return std::monostate{};
  const auto [x, y] = *pair;

  switch (op) {
    case ADD:
      return asUintOrNull(x + y);
    case SUBTRACT:
      return asUintOrNull(x - y);
    case MULTIPLY:
      return asUintOrNull(x * y);
    case DIVIDE:
      if (y == 0) return std::monostate{};
      return asUintOrNull(x / y);
    case CMP_EQUAL:
      return x == y ? 1U : 0U;
    case CMP_NOT_EQUAL:
      return x != y ? 1U : 0U;
    case CMP_LT:
      return x < y ? 1U : 0U;
    case CMP_GT:
      return x > y ? 1U : 0U;
    case CMP_LE:
      return x <= y ? 1U : 0U;
    case CMP_GE:
      return x >= y ? 1U : 0U;
    default:
      rdb::fatal(
          fmt::format("signedUnsignedOrNull: operator {} is not a binary arithmetic or comparison", GetStringcommand_id(op)));
  }
}

/// `^` dla pary INTEGER/UINT, ktorej normalize() nie sprowadzil do UINT: ujemna podstawa albo
/// ujemny wykladnik. Reguly te same co w power() dla typow dokladnych - wykladnik calkowity
/// nieujemny liczy sie iloczynem, ujemny przez std::pow z obcieciem - tyle ze do UINT zawezany
/// jest dopiero wynik: `(-2) ^ 2` daje 4, `(-2) ^ 3` NULL.
rdb::descFldVT signedUnsignedPower(const rdb::descFldVT &a, const rdb::descFldVT &b) {
  const auto pair = signedUnsignedPair(a, b);
  if (!pair.has_value()) return std::monostate{};
  const auto [base, exponent] = *pair;

  if (exponent < 0) {  // podstawa jest wtedy UINT
    const double result = std::pow(static_cast<double>(base), static_cast<double>(exponent));
    if (!std::isfinite(result)) return std::monostate{};
    return castFldVT(rdb::descFldVT{result}, rdb::UINT);
  }

  // Podstawa ujemna, wykladnik nieujemny. -1 zmienia tylko znak, a |podstawa| >= 2 wychodzi poza
  // zakres UINT najpozniej po 32 mnozeniach - petla jest krotka takze dla wykladnika 4e9. Iloczyn
  // |wynik| <= UINT_MAX razy |podstawa| <= 2^31 miesci sie w int64.
  if (base == -1) return asUintOrNull(exponent % 2 == 0 ? 1 : -1);
  constexpr std::int64_t uintMax = std::numeric_limits<unsigned>::max();
  std::int64_t result            = 1;
  for (std::int64_t step = 0; step < exponent; ++step) {
    result *= base;
    if (result > uintMax || result < -uintMax) return std::monostate{};
  }
  return asUintOrNull(result);
}

}  // namespace

/// Operatory dwuargumentowe ponizej (+ - * / i szesc porownan) wypisuja kazda pare (T,T) jawnie.
/// Przypadek ogolny na koncu kazdego Overload bierze TYLKO pary mieszane (T != U): std::visit na
/// dwoch wariantach wymaga wszystkich kombinacji, a mieszane odcina wczesniej RDB_ASSERT na indeksie.
/// Do 2026-10 cialo przypadku ogolnego brzmialo `retVal = a + b` i kompilowalo sie tylko dlatego, ze
/// operator byl wtedy `operator+` na descFldVT: wyszukiwanie znajdowalo jego samego (obie strony
/// konwertuja sie do wariantu), czyli martwa galaz byla rekurencja bez konca. Teraz jest jawnym
/// rdb::fatal - galaz jest nieosiagalna i tak ma byc zapisana.
/// Zawezenie jest istotne: dla nowej alternatywy wariantu para (T,T) nie ma tu kandydata, wiec
/// jest bledem kompilacji, a nie cichym wynikiem w czasie pracy (#267).
rdb::descFldVT evalAdd(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, ADD);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(Overload{
                 [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },                                 //
                 [&retVal](uint8_t a, uint8_t b) { retVal = a + b; },                                                      //
                 [&retVal](int a, int b) { retVal = orNull(checkedArith::add(a, b)); },                                    //
                 [&retVal](unsigned a, unsigned b) { retVal = orNull(checkedArith::add(a, b)); },                          //
                 [&retVal](const std::string &a, const std::string &b) { retVal = a + b; },                                //
                 [&retVal](double a, double b) { retVal = a + b; },                                                        //
                 [&retVal](float a, float b) { retVal = a + b; },                                                          //
                 [&retVal](boost::rational<int> a, boost::rational<int> b) { retVal = orNull(checkedArith::add(a, b)); },  //
                 [&error](std::pair<int, int>, std::pair<int, int>) { error = "Operator '+' not defined for INTPAIR operands"; },
                 [&retVal](const std::pair<std::string, int> &a, const std::pair<std::string, int> &b) {
                   retVal = std::make_pair(a.first + b.first, a.second + b.second);
                 },
                 []<typename T, typename U>(const T &, const U &) requires(!std::is_same_v<T, U>) {
                   rdb::fatal("expressionEvaluator: mixed operand types reached '+' after normalization");
                 }  //
             },
             a, b);

  return retVal;
}

rdb::descFldVT evalSubtract(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, SUBTRACT);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(
      Overload{
          [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },                                        //
          [&retVal](uint8_t a, uint8_t b) { retVal = a - b; },                                                             //
          [&retVal](int a, int b) { retVal = orNull(checkedArith::sub(a, b)); },                                           //
          [&retVal](unsigned a, unsigned b) { retVal = orNull(checkedArith::sub(a, b)); },                                 //
          [&error](const std::string &, const std::string &) { error = "Operator '-' not defined for string operands"; },  //
          [&retVal](double a, double b) { retVal = a - b; },                                                               //
          [&retVal](float a, float b) { retVal = a - b; },                                                                 //
          [&retVal](boost::rational<int> a, boost::rational<int> b) { retVal = orNull(checkedArith::sub(a, b)); },         //
          [&error](std::pair<int, int>, std::pair<int, int>) { error = "Operator '-' not defined for INTPAIR operands"; },
          [&retVal](const std::pair<std::string, int> &a, const std::pair<std::string, int> &b) {
            retVal = std::make_pair(/* TODO? define str-str */ "?? -", a.second - b.second);
          },
          []<typename T, typename U>(const T &, const U &) requires(!std::is_same_v<T, U>) {
            rdb::fatal("expressionEvaluator: mixed operand types reached '-' after normalization");
          }  //
      },
      a, b);

  return retVal;
}

rdb::descFldVT evalMultiply(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, MULTIPLY);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(
      Overload{
          [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },                                        //
          [&retVal](uint8_t a, uint8_t b) { retVal = a * b; },                                                             //
          [&retVal](int a, int b) { retVal = orNull(checkedArith::mul(a, b)); },                                           //
          [&retVal](unsigned a, unsigned b) { retVal = orNull(checkedArith::mul(a, b)); },                                 //
          [&error](const std::string &, const std::string &) { error = "Operator '*' not defined for string operands"; },  //
          [&retVal](double a, double b) { retVal = a * b; },                                                               //
          [&retVal](float a, float b) { retVal = a * b; },                                                                 //
          [&retVal](boost::rational<int> a, boost::rational<int> b) { retVal = orNull(checkedArith::mul(a, b)); },         //
          [&error](std::pair<int, int>, std::pair<int, int>) { error = "Operator '*' not defined for INTPAIR operands"; },
          [&retVal](const std::pair<std::string, int> &a, const std::pair<std::string, int> &b) {
            retVal = std::make_pair(/* TODO? define str*str */ "?? *", a.second * b.second);
          },
          []<typename T, typename U>(const T &, const U &) requires(!std::is_same_v<T, U>) {
            rdb::fatal("expressionEvaluator: mixed operand types reached '*' after normalization");
          }  //
      },
      a, b);

  return retVal;
}

rdb::descFldVT evalDivide(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, DIVIDE);

  // INTPAIR nie ma arytmetyki, wiec zero skladowej nie jest dzielnikiem. Napis IDXPAIR nie jest dzielony. Bez catch-allu: nowa
  // alternatywa wariantu ma byc tu bledem kompilacji, nie cichym `false` (#267).
  const bool divisorIsZero = std::visit(
      Overload{[](uint8_t v) { return v == 0; }, [](int v) { return v == 0; }, [](unsigned v) { return v == 0U; },
               [](double v) { return v == 0.0; }, [](float v) { return v == 0.0F; },
               [](boost::rational<int> v) { return v == boost::rational<int>(0); }, [](std::pair<int, int>) { return false; },
               [](const std::pair<std::string, int> &v) { return v.second == 0; }, [](const std::string &) { return false; },
               [](std::monostate) { return false; }},
      b);

  if (divisorIsZero) {
    // Dzielenie przez zero nie ma wyniku w zbiorze wartości, więc jest wartością POCHŁANIAJĄCĄ -
    // tym samym, czym dane oczekiwane a nieobecne. Strumień oddaje NULL i pracuje dalej.
    //
    // Wcześniej leciał tu std::domain_error, czyli pojedyncza próbka o zerowym mianowniku
    // przerywała przetwarzanie całego zapytania. To była niezgodność z semantyką NULL: silnik
    // ma pochłaniać brak wyniku, a nie zatrzymywać strumień. Rozróżnienie względem pozostałych
    // wyjątków w tym pliku: tamte sygnalizują błędy TYPÓW i programu (np. '/' na łańcuchach),
    // które nie zależą od danych i muszą pozostać błędami.
    return std::monostate{};
  }

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(
      Overload{
          [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },                                        //
          [&retVal](uint8_t a, uint8_t b) { retVal = a / b; },                                                             //
          [&retVal](int a, int b) { retVal = orNull(checkedArith::div(a, b)); },                                           //
          [&retVal](unsigned a, unsigned b) { retVal = a / b; },                                                           //
          [&error](const std::string &, const std::string &) { error = "Operator '/' not defined for string operands"; },  //
          [&retVal](double a, double b) { retVal = a / b; },                                                               //
          [&retVal](float a, float b) { retVal = a / b; },                                                                 //
          [&retVal](boost::rational<int> a, boost::rational<int> b) { retVal = orNull(checkedArith::div(a, b)); },         //
          [&error](std::pair<int, int>, std::pair<int, int>) { error = "Operator '/' not defined for INTPAIR operands"; },
          [&retVal](const std::pair<std::string, int> &a, const std::pair<std::string, int> &b) {
            const auto second = checkedArith::div(a.second, b.second);
            if (second)
              retVal = std::make_pair(/* TODO? define str/str */ "?? /", *second);
            else
              retVal = std::monostate{};
          },  //
          []<typename T, typename U>(const T &, const U &) requires(!std::is_same_v<T, U>) {
            rdb::fatal("expressionEvaluator: mixed operand types reached '/' after normalization");
          }  //
      },
      a, b);

  return retVal;
}

/// Potegowanie `b ^ a` - operator ExpPow z RQL.g4.
///
/// Typ wyniku ustala normalize(), tak samo jak dla `+`, `-`, `*` i `/`: wygrywa wyzszy
/// indeks wariantu. Dzieki temu `pole ^ 2` na polu INTEGER zostaje INTEGER-em (dokladny
/// odpowiednik dotychczasowego `pole * pole`), a `pole ^ 0.5` promuje sie do FLOAT.
///
/// Rachunek idzie przez double - tak samo jak callFun() dla Sqrt/Log/Sin - bo std::pow nie
/// ma przeciazenia dla boost::rational, a wykladnik ulamkowy i tak wyprowadza poza ciala
/// calkowite. Rzut z powrotem na typ znormalizowany robi ten sam castFldVT, ktorego uzywa
/// reszta pliku.
///
/// Wynik nieskonczony albo NaN (`0 ^ -1`, `(-8) ^ 0.5`) daje NULL. Jest to ta sama decyzja,
/// co przy dzieleniu przez zero kilkadziesiat linii wyzej: brak wyniku w zbiorze wartosci
/// jest wartoscia POCHLANIAJACA, a nie bledem zatrzymujacym strumien. Rzutowanie takiego
/// double na int byloby zreszta zachowaniem niezdefiniowanym.
///
/// Operand tekstowy jest bledem, jak dla `*`, `-` i `/`. normalize() promuje wtedy druga
namespace {

/// Typy o arytmetyce DOKLADNEJ - te same, ktore isExact() wyroznia w exprSimplify.
bool hasExactArithmetic(rdb::descFld type) {
  return type == rdb::BYTE || type == rdb::INTEGER || type == rdb::UINT || type == rdb::RATIONAL;
}

/// Wykladnik jako nieujemna liczba calkowita - o ile nia jest.
std::optional<int> integralExponent(const rdb::descFldVT &value) {
  return std::visit(
      Overload{[](uint8_t v) -> std::optional<int> { return v; },
               [](int v) -> std::optional<int> { return v >= 0 ? std::optional<int>{v} : std::nullopt; },
               [](unsigned v) -> std::optional<int> {
                 return v <= static_cast<unsigned>(std::numeric_limits<int>::max()) ? std::optional<int>{static_cast<int>(v)}
                                                                                    : std::nullopt;
               },
               [](boost::rational<int> v) -> std::optional<int> {
                 return (v.denominator() == 1 && v.numerator() >= 0) ? std::optional<int>{v.numerator()} : std::nullopt;
               },
               [](const auto &) -> std::optional<int> { return std::nullopt; }},
      value);
}

/// Potega typu dokladnego, liczona TYM SAMYM operator*, ktorego uzywa MULTIPLY.
///
/// To nie jest optymalizacja, tylko warunek poprawnosci przepisania `a*a` -> `a^2`
/// (regula D w exprSimplify): gdyby `^` szlo tu przez std::pow, przepisanie zmienialoby
/// wynik wszedzie tam, gdzie mnozenie sie przekreca albo promuje typ. Przy tej definicji
/// `a^k` JEST iloczynem `a*a*...*a` - z zawinieciem, promocja BYTE do int i dokladna
/// arytmetyka wymierna wlacznie.
///
/// Potegowanie przez kwadraty wolno tu zastosowac, bo mnozenie w tych typach jest laczne
/// (takze modulo 2^n), wiec grupowanie nie zmienia wyniku. Chroni to przed `a^1000000000`
/// w petli na kazdym interwale.
///
/// Wynik NIE jest rzutowany z powrotem na typ podstawy - typ ma byc dokladnie ten, ktory
/// dalby zapisany wprost iloczyn (dla BYTE jest to INTEGER, bo `uint8_t * uint8_t`
/// promuje sie do int).
///
/// Jedynka startowa dla BYTE jest wiec od razu INTEGER. Do 2026-10-16 byla BYTE, a przy
/// wykladniku 0 nie zachodzilo zadne mnozenie: `b^0` zostawal BYTE, choc kompilator
/// (arithmeticValueType) deklaruje INTEGER, i `-(b^0)` dawal 254 zamiast -1 (#521).
rdb::descFldVT exactPower(const rdb::descFldVT &base, int exponent, std::string_view &error) {
  const auto baseType   = static_cast<rdb::descFld>(base.index());
  rdb::descFldVT result = castFldVT(rdb::descFldVT{1}, baseType == rdb::BYTE ? rdb::INTEGER : baseType);
  rdb::descFldVT factor = base;
  for (int rest = exponent; rest > 0; rest >>= 1) {
    if ((rest & 1) != 0) {
      result = evalMultiply(result, factor, error);
      if (!error.empty()) return {};
    }
    if (rest > 1) {
      factor = evalMultiply(factor, factor, error);
      if (!error.empty()) return {};
    }
  }
  return result;
}

/// Wynik policzony w double, sprowadzony do typu `type`, albo NULL, gdy nie jest skonczona liczba. FLOAT sprawdza
/// sie po konwersji: 1e60 jest skonczone w double, a we FLOAT to juz nieskonczonosc (#709).
rdb::descFldVT finiteOrNull(double result, rdb::descFld type) {
  if (!std::isfinite(result)) return std::monostate{};
  auto value = castFldVT(rdb::descFldVT{result}, type);
  if (const auto *real = std::get_if<float>(&value); real != nullptr && !std::isfinite(*real)) return std::monostate{};
  return value;
}

}  // namespace

/// strone do STRING, wiec wystarczy sprawdzic typ znormalizowany. To samo zdanie zalatwia
/// INTPAIR i IDXPAIR, ktore nie sa wartosciami wyrazen.
rdb::descFldVT power(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT promoted;
  auto [base, exponent] = normalize(aParam, bParam, promoted);
  if (isNullValue(base) || isNullValue(exponent)) return signedUnsignedPower(aParam, bParam);

  const auto resultType = static_cast<rdb::descFld>(base.index());
  if (resultType > rdb::DOUBLE) return failWith(error, "Operator '^' not defined for non-numeric operands");

  // Typ dokladny + calkowity nieujemny wykladnik: liczymy iloczynem, nie std::pow. Patrz
  // exactPower() - od tego zalezy, czy `a*a` wolno przepisac na `a^2`.
  if (hasExactArithmetic(resultType))
    if (const auto steps = integralExponent(exponent)) return exactPower(base, *steps, error);

  const double result =
      std::pow(std::get<double>(castFldVT(base, rdb::DOUBLE)), std::get<double>(castFldVT(exponent, rdb::DOUBLE)));
  return finiteOrNull(result, resultType);
}

rdb::descFldVT is_eq(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, CMP_EQUAL);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(Overload{
                 [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },              //
                 [&retVal](uint8_t a, uint8_t b) { retVal = (a == b) ? uint8_t(1) : uint8_t(0); },      //
                 [&retVal](int a, int b) { retVal = (a == b) ? 1 : 0; },                                //
                 [&retVal](unsigned a, unsigned b) { retVal = (a == b) ? unsigned(1) : unsigned(0); },  //
                 [&retVal](const std::string &a, const std::string &b) { retVal = (a == b) ? 1 : 0; },  //
                 [&retVal](double a, double b) { retVal = (a == b) ? double(1) : double(0); },          //
                 [&retVal](float a, float b) { retVal = (a == b) ? float(1) : float(0); },              //
                 [&retVal](boost::rational<int> a, boost::rational<int> b) {
                   retVal = (a == b) ? boost::rational<int>(1) : boost::rational<int>(0);
                 },                                                                                               //
                 [&error](std::pair<int, int>, std::pair<int, int>) { error = "is_eq: INTPAIR not supported"; },  //
                 [&error](const std::pair<std::string, int> &, const std::pair<std::string, int> &) {
                   error = "is_eq: IDXPAIR not supported";
                 },  //
                 [&error]<typename T, typename U>(const T &, const U &)
                     requires(!std::is_same_v<T, U>) { error = "is_eq: unsupported operand types"; }  //
             },
             a, b);

  return retVal;
}

rdb::descFldVT is_neq(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, CMP_NOT_EQUAL);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(Overload{
                 [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },              //
                 [&retVal](uint8_t a, uint8_t b) { retVal = (a != b) ? uint8_t(1) : uint8_t(0); },      //
                 [&retVal](int a, int b) { retVal = (a != b) ? 1 : 0; },                                //
                 [&retVal](unsigned a, unsigned b) { retVal = (a != b) ? unsigned(1) : unsigned(0); },  //
                 [&retVal](const std::string &a, const std::string &b) { retVal = (a != b) ? 1 : 0; },  //
                 [&retVal](double a, double b) { retVal = (a != b) ? double(1) : double(0); },          //
                 [&retVal](float a, float b) { retVal = (a != b) ? float(1) : float(0); },              //
                 [&retVal](boost::rational<int> a, boost::rational<int> b) {
                   retVal = (a != b) ? boost::rational<int>(1) : boost::rational<int>(0);
                 },                                                                                                //
                 [&error](std::pair<int, int>, std::pair<int, int>) { error = "is_neq: INTPAIR not supported"; },  //
                 [&error](const std::pair<std::string, int> &, const std::pair<std::string, int> &) {
                   error = "is_neq: IDXPAIR not supported";
                 },  //
                 [&error]<typename T, typename U>(const T &, const U &)
                     requires(!std::is_same_v<T, U>) { error = "is_neq: unsupported operand types"; }  //
             },
             a, b);

  return retVal;
}

rdb::descFldVT is_lt(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, CMP_LT);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(Overload{
                 [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },             //
                 [&retVal](uint8_t a, uint8_t b) { retVal = (a < b) ? uint8_t(1) : uint8_t(0); },      //
                 [&retVal](int a, int b) { retVal = (a < b) ? 1 : 0; },                                //
                 [&retVal](unsigned a, unsigned b) { retVal = (a < b) ? unsigned(1) : unsigned(0); },  //
                 [&retVal](const std::string &a, const std::string &b) { retVal = (a < b) ? 1 : 0; },  //
                 [&retVal](double a, double b) { retVal = (a < b) ? double(1) : double(0); },          //
                 [&retVal](float a, float b) { retVal = (a < b) ? float(1) : float(0); },              //
                 [&retVal](boost::rational<int> a, boost::rational<int> b) {
                   retVal = (a < b) ? boost::rational<int>(1) : boost::rational<int>(0);
                 },                                                                                               //
                 [&error](std::pair<int, int>, std::pair<int, int>) { error = "is_lt: INTPAIR not supported"; },  //
                 [&error](const std::pair<std::string, int> &, const std::pair<std::string, int> &) {
                   error = "is_lt: IDXPAIR not supported";
                 },  //
                 [&error]<typename T, typename U>(const T &, const U &)
                     requires(!std::is_same_v<T, U>) { error = "is_lt: unsupported operand types"; }  //
             },
             a, b);

  return retVal;
}

rdb::descFldVT is_gt(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, CMP_GT);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(Overload{
                 [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },             //
                 [&retVal](uint8_t a, uint8_t b) { retVal = (a > b) ? uint8_t(1) : uint8_t(0); },      //
                 [&retVal](int a, int b) { retVal = (a > b) ? 1 : 0; },                                //
                 [&retVal](unsigned a, unsigned b) { retVal = (a > b) ? unsigned(1) : unsigned(0); },  //
                 [&retVal](const std::string &a, const std::string &b) { retVal = (a > b) ? 1 : 0; },  //
                 [&retVal](double a, double b) { retVal = (a > b) ? double(1) : double(0); },          //
                 [&retVal](float a, float b) { retVal = (a > b) ? float(1) : float(0); },              //
                 [&retVal](boost::rational<int> a, boost::rational<int> b) {
                   retVal = (a > b) ? boost::rational<int>(1) : boost::rational<int>(0);
                 },                                                                                               //
                 [&error](std::pair<int, int>, std::pair<int, int>) { error = "is_gt: INTPAIR not supported"; },  //
                 [&error](const std::pair<std::string, int> &, const std::pair<std::string, int> &) {
                   error = "is_gt: IDXPAIR not supported";
                 },  //
                 [&error]<typename T, typename U>(const T &, const U &)
                     requires(!std::is_same_v<T, U>) { error = "is_gt: unsupported operand types"; }  //
             },
             a, b);

  return retVal;
}

rdb::descFldVT is_le(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, CMP_LE);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(Overload{
                 [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },              //
                 [&retVal](uint8_t a, uint8_t b) { retVal = (a <= b) ? uint8_t(1) : uint8_t(0); },      //
                 [&retVal](int a, int b) { retVal = (a <= b) ? 1 : 0; },                                //
                 [&retVal](unsigned a, unsigned b) { retVal = (a <= b) ? unsigned(1) : unsigned(0); },  //
                 [&retVal](const std::string &a, const std::string &b) { retVal = (a <= b) ? 1 : 0; },  //
                 [&retVal](double a, double b) { retVal = (a <= b) ? double(1) : double(0); },          //
                 [&retVal](float a, float b) { retVal = (a <= b) ? float(1) : float(0); },              //
                 [&retVal](boost::rational<int> a, boost::rational<int> b) {
                   retVal = (a <= b) ? boost::rational<int>(1) : boost::rational<int>(0);
                 },                                                                                               //
                 [&error](std::pair<int, int>, std::pair<int, int>) { error = "is_le: INTPAIR not supported"; },  //
                 [&error](const std::pair<std::string, int> &, const std::pair<std::string, int> &) {
                   error = "is_le: IDXPAIR not supported";
                 },  //
                 [&error]<typename T, typename U>(const T &, const U &)
                     requires(!std::is_same_v<T, U>) { error = "is_le: unsupported operand types"; }  //
             },
             a, b);

  return retVal;
}

rdb::descFldVT is_ge(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  rdb::descFldVT retVal{0};
  rdb::descFldVT promoted;
  auto [a, b] = normalize(aParam, bParam, promoted);
  if (isNullValue(a) || isNullValue(b)) return signedUnsignedOrNull(aParam, bParam, CMP_GE);

  RDB_ASSERT(a.index() == b.index(), "expressionEvaluator: operand types do not match after normalization");

  std::visit(Overload{
                 [&retVal](std::monostate, std::monostate) { retVal = std::monostate{}; },              //
                 [&retVal](uint8_t a, uint8_t b) { retVal = (a >= b) ? uint8_t(1) : uint8_t(0); },      //
                 [&retVal](int a, int b) { retVal = (a >= b) ? 1 : 0; },                                //
                 [&retVal](unsigned a, unsigned b) { retVal = (a >= b) ? unsigned(1) : unsigned(0); },  //
                 [&retVal](const std::string &a, const std::string &b) { retVal = (a >= b) ? 1 : 0; },  //
                 [&retVal](double a, double b) { retVal = (a >= b) ? double(1) : double(0); },          //
                 [&retVal](float a, float b) { retVal = (a >= b) ? float(1) : float(0); },              //
                 [&retVal](boost::rational<int> a, boost::rational<int> b) {
                   retVal = (a >= b) ? boost::rational<int>(1) : boost::rational<int>(0);
                 },                                                                                               //
                 [&error](std::pair<int, int>, std::pair<int, int>) { error = "is_ge: INTPAIR not supported"; },  //
                 [&error](const std::pair<std::string, int> &, const std::pair<std::string, int> &) {
                   error = "is_ge: IDXPAIR not supported";
                 },  //
                 [&error]<typename T, typename U>(const T &, const U &)
                     requires(!std::is_same_v<T, U>) { error = "is_ge: unsupported operand types"; }  //
             },
             a, b);

  return retVal;
}

rdb::descFldVT is_logic_or(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  const auto a = toLogicValue(aParam, error);
  if (!error.empty()) return {};
  const auto b = toLogicValue(bParam, error);
  if (!error.empty()) return {};

  if ((a.has_value() && *a) || (b.has_value() && *b)) {
    return logicResultAsType(true, logicResultTypeRef(aParam, bParam), error);
  }

  if (a.has_value() && b.has_value()) {
    return logicResultAsType(false, logicResultTypeRef(aParam, bParam), error);
  }

  return std::monostate{};
}

rdb::descFldVT is_logic_and(const rdb::descFldVT &aParam, const rdb::descFldVT &bParam, std::string_view &error) {
  const auto a = toLogicValue(aParam, error);
  if (!error.empty()) return {};
  const auto b = toLogicValue(bParam, error);
  if (!error.empty()) return {};

  if ((a.has_value() && !*a) || (b.has_value() && !*b)) {
    return logicResultAsType(false, logicResultTypeRef(aParam, bParam), error);
  }

  if (a.has_value() && b.has_value()) {
    return logicResultAsType(true, logicResultTypeRef(aParam, bParam), error);
  }

  return std::monostate{};
}

rdb::descFldVT neg(const rdb::descFldVT &inVar, std::string_view &error) {
  rdb::descFldVT retVal;
  if (isNullValue(inVar)) return std::monostate{};

  std::visit(Overload{
                 [&retVal](std::monostate) { retVal = std::monostate{}; },                      //
                 [&retVal](uint8_t a) { retVal = static_cast<uint8_t>(~a); },                   // xor ?
                 [&retVal](int a) { retVal = orNull(checkedArith::neg(a)); },                   //
                 [&retVal](unsigned a) { retVal = (~a); },                                      // xor ?
                 [&retVal](boost::rational<int> a) { retVal = orNull(checkedArith::neg(a)); },  //
                 [&retVal](float a) { retVal = -a; },                                           //
                 [&retVal](double a) { retVal = -a; },                                          //
                 [&error](std::pair<int, int>) { error = "Operator 'negate' not defined for INTPAIR operands"; },
                 [&retVal](const std::pair<std::string, int> &a) { retVal = std::make_pair("-" + a.first, -a.second); },  //
                 [&error](const std::string &) { error = "Operator 'negate' not defined for string operands"; }           //
             },
             inVar);

  return retVal;
}

/// `~a` (#328) - bitowa negacja, zdefiniowana tylko dla BYTE i UINT; tam rowna neg().
/// Inne typy odrzuca juz kompilator (inferExpressionShape), wiec wyjatek ponizej jest
/// tylko straza programu, ktory bramke ominal.
rdb::descFldVT bit_not(const rdb::descFldVT &inVar, std::string_view &error) {
  if (isNullValue(inVar)) return std::monostate{};
  if (const auto *a = std::get_if<uint8_t>(&inVar)) return static_cast<uint8_t>(~*a);
  if (const auto *a = std::get_if<unsigned>(&inVar)) return ~*a;
  return failWith(error, "Operator '~' defined only for BYTE and UINT operands");
}

rdb::descFldVT logic_not(const rdb::descFldVT &inVar, std::string_view &error) {
  const auto value = toLogicValue(inVar, error);
  if (!error.empty()) return {};
  if (!value.has_value()) return std::monostate{};
  return logicResultAsType(!(*value), inVar, error);
}

rdb::descFldVT isnull(const rdb::descFldVT &inVar) { return isNullValue(inVar) ? 1 : 0; }

/// Wartosc bezwzgledna, napisana wprost na wariancie, a NIE przez callFun.
///
/// callFun przepuszcza argument przez double i z powrotem (castFldVT), a droga powrotna dla
/// RATIONAL idzie przez Rationalize z tolerancja 1e-6 - czyli gubi dokladna wartosc wymierna.
/// Dla `Abs` ta strata bylaby czysto zbedna: wartosc bezwzgledna nie zmienia ani typu, ani
/// mianownika. Wzorzec wziety z neg() powyzej, ktore jest tym samym rodzajem operacji. NaN i nieskonczonosc
/// daja NULL, jak w kazdej funkcji matematycznej (#709); neg() je przepuszcza, bo jest operatorem.
rdb::descFldVT absolute(const rdb::descFldVT &inVar, std::string_view &error) {
  if (isNullValue(inVar)) return std::monostate{};

  rdb::descFldVT retVal;
  std::visit(
      Overload{[&retVal](std::monostate) { retVal = std::monostate{}; },                 //
               [&retVal](uint8_t a) { retVal = a; },                                     // bez znaku - tozsamosc
               [&retVal](int a) { retVal = a < 0 ? orNull(checkedArith::neg(a)) : a; },  //
               [&retVal](unsigned a) { retVal = a; },                                    // bez znaku - tozsamosc
               [&retVal](boost::rational<int> a) { retVal = a < 0 ? orNull(checkedArith::neg(a)) : a; },  //
               [&retVal](float a) { retVal = finiteOrNull(std::fabs(a), rdb::FLOAT); },                   //
               [&retVal](double a) { retVal = finiteOrNull(std::fabs(a), rdb::DOUBLE); },                 //
               [&error](std::pair<int, int>) { error = "Function 'Abs' not defined for INTPAIR operands"; },
               [&error](const std::pair<std::string, int> &) { error = "Function 'Abs' not defined for IDXPAIR operands"; },
               [&error](const std::string &) { error = "Function 'Abs' not defined for string operands"; }},
      inVar);

  return retVal;
}

/// IsZero / IsNonZero - predykat liczbowy zwracajacy 0 albo 1 jako INTEGER.
///
/// Wynik jest INTEGER, a nie typem argumentu (inaczej niz w logic_not), bo na tym polega cala
/// ich wartosc uzytkowa: porownania (`>=`, `<`, ...) zyja w regule `term_logic` i nie sa dostepne
/// wewnatrz wyrazenia w SELECT. Te dwie funkcje sa jedynym sposobem wniesienia predykatu do
/// wyrazenia jako wartosci 0/1 - stad ich przydatnosc obok RULE.
///
/// Dla stringa predykat nie ma sensu i jest bledem, a nie cicha konwersja: toLogicValue()
/// uznaje kazdy niepusty napis za prawde, co dla nazwy `IsZero` byloby mylace.
rdb::descFldVT isZeroValue(const rdb::descFldVT &inVar, bool wantZero, std::string_view &error) {
  if (isNullValue(inVar)) return std::monostate{};
  if (std::holds_alternative<std::string>(inVar))
    return failWith(error, "Functions 'IsZero'/'IsNonZero' are not defined for string operands");

  const auto value = toLogicValue(inVar, error);
  if (!error.empty()) return {};
  if (!value.has_value()) return std::monostate{};
  const bool isZero = !(*value);
  return (isZero == wantZero) ? 1 : 0;
}

/// Length - liczba bajtow wartosci tekstowej, jako INTEGER.
///
/// Liczona jest WARTOSC, nie zadeklarowana szerokosc pola: payload::getItemVT przycina pole
/// STRING na pierwszym bajcie zerowym, wiec `STRING[8]` z wartoscia `42` dochodzi tu jako
/// dwuznakowy napis. Zadeklarowanej szerokosci ewaluator nie widzi i widziec nie moze.
///
/// Argument nietekstowy jest bledem, a nie cicha konwersja przez to_string - symetrycznie do
/// Abs i IsZero, ktore odrzucaja napis. `Length(k)` nad polem INTEGER jest niemal na pewno
/// literowka, a nie prosba o dlugosc zapisu dziesietnego; kto chce tej drugiej rzeczy, pisze
/// `Length(to_string(k))` i mowi to wprost.
rdb::descFldVT stringLength(const rdb::descFldVT &inVar, std::string_view &error) {
  if (isNullValue(inVar)) return std::monostate{};

  const auto *text = std::get_if<std::string>(&inVar);
  if (text == nullptr) return failWith(error, "Function 'Length' is defined for string operands only");

  return static_cast<int>(text->length());
}

/// Funkcje matematyczne trafiaja do callFun()/callRealFun() jako lambdy, a NIE przez adres.
///
/// Pobranie adresu funkcji biblioteki standardowej jest od C++20 nieokreslone
/// ([namespace.std]/6), wiec `static_cast<double (*)(double)>(std::floor)` nie jest
/// gwarancja jezyka. `floor` jest przy tym zbiorem przeciazen (float, double, long double,
/// w libc++ dodatkowo szablonem dla typow calkowitych). Lambda `[](double x) { return std::floor(x); }`
/// funkcje WOLA, wiec przeciazenie <double(double)> wybiera zwykle rozstrzyganie przeciazen.

/// Wynik niefinitywny - `Sqrt(-1)`, `log(0)`, `Floor(NaN)` - jest NULL takze nad FLOAT i DOUBLE. Do 0.1.16 wracal
/// tam jako NaN albo nieskonczonosc i psul kazde okno, ktore go obejmowalo, bo agregaty pomijaja NULL, a nie NaN (#709).
rdb::descFldVT callFun(rdb::descFldVT &inVar, const std::function<double(double)> &fnName, std::string_view &error) {
  if (isNullValue(inVar)) return std::monostate{};
  auto backResultType = inVar.index();
  if (backResultType >= rdb::BYTE && backResultType <= rdb::DOUBLE) {
    return finiteOrNull(fnName(std::get<double>(castFldVT(inVar, rdb::DOUBLE))), (rdb::descFld)backResultType);
  }
  return failWith(error, "callFun: unsupported type - math functions require numeric operand");
}

/// Funkcje o niewymiernej przeciwdziedzinie (`sin`, `cos`, `exp`) oddaja DOUBLE, bez
/// stratnego powrotu na typ argumentu, ktory robi callFun(). Wynik niefinitywny - `exp(1000)`
/// albo NaN - jest NULL, tak samo jak przy operatorze potegowania.
///
/// RATIONAL jest tu policzony, mimo ze kompilator ODRZUCA go dla tych trzech nazw
/// (rejectedIrrationalOverExact w expressionShape.cpp). Ewaluator stoi PONIZEJ tej bramki
/// i wykonuje takze programy skladane z pominieciem kompilatora, wiec nie powtarza jego
/// decyzji o kontrakcie jezyka; rachunek przez double jest tu poprawny i nie ma czego
/// zabraniac.
rdb::descFldVT callRealFun(const rdb::descFldVT &inVar, const std::function<double(double)> &fnName, std::string_view &error) {
  if (isNullValue(inVar)) return std::monostate{};
  if (inVar.index() < rdb::BYTE || inVar.index() > rdb::DOUBLE)
    return failWith(error, "callRealFun: math functions require numeric operand");
  const double result = fnName(std::get<double>(castFldVT(inVar, rdb::DOUBLE)));
  return std::isfinite(result) ? rdb::descFldVT{result} : rdb::descFldVT{std::monostate{}};
}

rdb::Result<rdb::descFldVT> expressionEvaluator::eval(const std::list<token> &program, const rdb::payload *payload,
                                                      const std::vector<windowStats> *windowValues,
                                                      const std::vector<rdb::descFldVT> *variables) {
  // Kontener stosu: small_vector z inline-storage zamiast domyślnej std::deque.
  // std::deque alokuje mapę + blok już przy konstrukcji pustego stosu (~2 alok.),
  // a eval() jest wołane raz na pole/regułę co interwał (gorąca ścieżka K1 -
  // 52.8% alokacji processRows). Inline 16 pokrywa typowe głębokości wyrażeń RPN
  // bez sterty; głębsze spilują na stertę (bezpieczny fallback). API std::stack
  // bez zmian - ciało eval() nietknięte. Patrz speed_improvement (run_alloc.sh).
  std::stack<rdb::descFldVT, boost::container::small_vector<rdb::descFldVT, 16>> rStack;
  rdb::descFldVT a;
  rdb::descFldVT b;

  // Zdjecie operandu; false = programu RPN zabraklo operandu (blad programu, Errc::Eval).
  auto pop = [&rStack](rdb::descFldVT &out) -> bool {
    if (rStack.empty()) return false;
    out = std::move(rStack.top());
    rStack.pop();
    return true;
  };

  // Wynik operacji na stos albo powrot z jej bledem. Operacja dostaje `opError` jako ostatni
  // argument (dopisuje go makro) i ustawia go tylko przy bledzie.
  std::string_view opError;
#define RDB_EVAL_PUSH(op, ...)                     \
  do {                                             \
    auto rdbEvalValue_ = op(__VA_ARGS__, opError); \
    if (!opError.empty()) [[unlikely]]             \
      return evalError(std::string(opError));      \
    rStack.push(std::move(rdbEvalValue_));         \
  } while (false)

  rdb::probe::onEval(program.size());

  // S1: token przez referencje (byl przez wartosc -> kopia tokena per iteracja, a token
  // trzyma descFldVT, ktory moze zawierac std::string). getStr_() liczone LENIWIE - tylko
  // CALL/CALL2/PUSH_ID2 go potrzebuja, a wczesniej budowal sie string dla kazdego tokena
  // (arytmetyka, PUSH_VAL, PUSH_ID) tylko po to, by go wyrzucic.
  for (const auto &tk : program) {
    switch (tk.getCommandID()) {
      case ADD:
      case SUBTRACT:
      case MULTIPLY:
      case DIVIDE:
      case POWER:
        if (!pop(a) || !pop(b)) return evalError("Invalid expression: missing operand for binary operator");
        // Sprawdzamy przed promocja: INTPAIR z liczba, napisem lub NULL tez jest bledem typu.
        if (std::holds_alternative<std::pair<int, int>>(a) || std::holds_alternative<std::pair<int, int>>(b))
          return evalError("Arithmetic operators are not defined for INTPAIR operands");
        break;
      case CMP_EQUAL:
      case CMP_NOT_EQUAL:
      case CMP_LT:
      case CMP_GT:
      case CMP_LE:
      case CMP_GE:
      case OR:
      case AND:
        if (!pop(a)) return evalError("Invalid expression: missing operand for binary operator");
        [[fallthrough]];
      case CALL:
      case CALL2:
      case NEGATE:
      case BIT_NOT:
      case NOT:
        if (!pop(b)) return evalError("Invalid expression: missing operand for unary operator");
        break;
      default:
        break;
    }
    switch (tk.getCommandID()) {
      case PUSH_VAL:
        rStack.push(tk.getVT());
        break;
      case ADD:
        RDB_EVAL_PUSH(evalAdd, b, a);
        break;
      case SUBTRACT:
        RDB_EVAL_PUSH(evalSubtract, b, a);
        break;
      case MULTIPLY:
        RDB_EVAL_PUSH(evalMultiply, a, b);
        break;
      case DIVIDE:
        RDB_EVAL_PUSH(evalDivide, b, a);
        break;
      case POWER:
        RDB_EVAL_PUSH(power, b, a);
        break;
      case NEGATE:
        RDB_EVAL_PUSH(neg, b);
        break;
      case BIT_NOT: {
        RDB_EVAL_PUSH(bit_not, b);
      } break;
      case NOT:
        RDB_EVAL_PUSH(logic_not, b);
        break;
      case CMP_EQUAL: {
        RDB_EVAL_PUSH(is_eq, b, a);
      }; break;
      case CMP_NOT_EQUAL:
        RDB_EVAL_PUSH(is_neq, b, a);
        break;
      case CMP_LT:
        RDB_EVAL_PUSH(is_lt, b, a);
        break;
      case CMP_GT:
        RDB_EVAL_PUSH(is_gt, b, a);
        break;
      case CMP_LE:
        RDB_EVAL_PUSH(is_le, b, a);
        break;
      case CMP_GE:
        RDB_EVAL_PUSH(is_ge, b, a);
        break;
      case OR:
        RDB_EVAL_PUSH(is_logic_or, b, a);
        break;
      case AND:
        RDB_EVAL_PUSH(is_logic_and, b, a);
        break;
      case CALL: {
        // Parser zapisuje do tokena postać KANONICZNĄ z rqlFunctions.hpp ('Sqrt', 'to_integer'),
        // więc dopasowanie po złożeniu wielkości liter jest tu nadmiarowe - i zostaje właśnie
        // dlatego, że jest tanie, a chroni przed rozjazdem, gdyby ktoś dopisał do tabeli nazwę
        // o innej pisowni niż gałąź poniżej.
        const auto original = tk.getStr_();
        const auto tkStr    = lowercased(original);
        // https://learnmoderncpp.com/2020/06/01/strings-as-switch-case-labels/ (?)
        if (tkStr == "floor")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::floor(x); });
        else if (tkStr == "ceil")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::ceil(x); });
        else if (tkStr == "sqrt")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::sqrt(x); });
        else if (tkStr == "round")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::round(x); });
        else if (tkStr == "sin")
          RDB_EVAL_PUSH(callRealFun, b, [](double x) { return std::sin(x); });
        else if (tkStr == "cos")
          RDB_EVAL_PUSH(callRealFun, b, [](double x) { return std::cos(x); });
        else if (tkStr == "exp")
          RDB_EVAL_PUSH(callRealFun, b, [](double x) { return std::exp(x); });
        else if (tkStr == "tan")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::tan(x); });
        else if (tkStr == "log")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::log(x); });
        else if (tkStr == "log2")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::log2(x); });
        else if (tkStr == "trunc")
          RDB_EVAL_PUSH(callFun, b, [](double x) { return std::trunc(x); });
        else if (tkStr == "isnull")
          rStack.push(isnull(b));
        // NULL -> 0, reszta bez zmian. Zeruje wartosc POCHLANIAJACA (dziura w danych, dzielenie
        // przez zero, okno bez ani jednej wartosci), a NIE ogon strumienia: sloty ogona nie sa
        // rekordami, wiec nie ma w nich czego zamienic - patrz query::startupLatency.
        else if (tkStr == "null2zero")
          rStack.push(isNullValue(b) ? rdb::descFldVT{0} : b);
        else if (tkStr == "abs")
          RDB_EVAL_PUSH(absolute, b);
        else if (tkStr == "iszero")
          RDB_EVAL_PUSH(isZeroValue, b, true);
        else if (tkStr == "isnonzero")
          RDB_EVAL_PUSH(isZeroValue, b, false);
        else if (tkStr == "length")
          RDB_EVAL_PUSH(stringLength, b);
        else if (tkStr == "to_integer")
          rStack.push(isNullValue(b) ? rdb::descFldVT{std::monostate{}} : castFldVT(b, rdb::INTEGER));
        else if (tkStr == "to_float")
          rStack.push(isNullValue(b) ? rdb::descFldVT{std::monostate{}} : castFldVT(b, rdb::FLOAT));
        else if (tkStr == "to_double")
          rStack.push(isNullValue(b) ? rdb::descFldVT{std::monostate{}} : castFldVT(b, rdb::DOUBLE));
        else if (tkStr == "to_string")
          rStack.push(isNullValue(b) ? rdb::descFldVT{std::monostate{}} : castFldVT(b, rdb::STRING));
        else
          // Nieosiągalne z RQL od 2026-08-30: compiler::checkFunctionCalls() odrzuca nieznaną
          // nazwę przez `Check result:`, więc plan z taką nazwą nie dochodzi do wykonania.
          // Blad zostaje jako kontrola dla ścieżek omijających kompilator (testy jednostkowe
          // budujące program tokenów wprost).
          return evalError(std::string("Unsupported function call: ") + original);
      } break;
      case CALL2: {
        const auto tkStr = tk.getStr_();
        if (tkStr == "to_string")
          rStack.push(isNullValue(b) ? rdb::descFldVT{std::monostate{}} : castFldVT(b, rdb::STRING));
        else
          return evalError(std::string("Unsupported 2-arg function call: ") + tkStr);
      } break;
      case PUSH_ID: {
        if (payload == nullptr) return evalError("PUSH_ID: payload is null");
        const auto &instancePosition = get<std::pair<std::string, int>>(tk.getVT());
        // P1-E1: odczyt wprost do wariantu (getItemVT) - bez posrednika std::any
        // i any_to_variant_cast. Parytet z getItem potwierdzony w test_payload.
        auto valueOpt = payload->getItemVT(instancePosition.second);
        if (!valueOpt.has_value()) {
          rStack.emplace(std::monostate{});
          break;
        }
        rStack.push(std::move(*valueOpt));
      } break;
      case WINDOW_MIN:
      case WINDOW_MAX:
      case WINDOW_AVG:
      case WINDOW_SUM: {
        // Po compiler::resolveWindowAggregates() token jest LIŚCIEM: nie zdejmuje operandu,
        // tylko kładzie gotowy wynik okna. Samo okno policzył wcześniej
        // dataModel::computeWindowAggregates(), bo sięga po historię źródła, której payload
        // wejściowy nie zawiera.
        if (windowValues == nullptr) return evalError("WINDOW aggregate: window values not supplied");
        const auto groupIndex = std::get<int>(tk.getVT());
        if (groupIndex < 0 || std::cmp_greater_equal(groupIndex, windowValues->size()))
          return evalError("WINDOW aggregate: group index out of range");
        const auto &stats = (*windowValues)[static_cast<size_t>(groupIndex)];
        switch (tk.getCommandID()) {
          case WINDOW_MIN:
            rStack.push(stats.minValue);
            break;
          case WINDOW_MAX:
            rStack.push(stats.maxValue);
            break;
          case WINDOW_AVG:
            rStack.push(stats.avgValue);
            break;
          default:
            rStack.push(stats.sumValue);
            break;
        }
      } break;
      case PUSH_VAR: {
        // Zmienna VAR (#531): wartosc taktu, a nie stala programu. Indeks nadal parser.
        if (variables == nullptr) return evalError("PUSH_VAR: variable values not supplied");
        const auto index = get<std::pair<std::string, int>>(tk.getVT()).second;
        if (index < 0 || std::cmp_greater_equal(index, variables->size()))
          return evalError("PUSH_VAR: variable index out of range");
        rStack.push((*variables)[static_cast<size_t>(index)]);
      } break;
      case PUSH_IDX:
        SPDLOG_ERROR("There should not appear PUSH_IDX here.");
        return evalError("PUSH_IDX should be translated to other PUSH_ before eval");
      case PUSH_ID2: {
        // Kompilator zamienia PUSH_ID2 na PUSH_ID; ta sciezka obsluguje surowe programy.
        static const boost::regex identifier(R"((\w*)\[(\d*)\])");
        if (payload == nullptr) return evalError("PUSH_ID2: payload is null");
        const auto tkStr = tk.getStr_();
        boost::smatch what;
        if (!boost::regex_search(tkStr, what, identifier) || what.size() != 3)  // something[1]
          return evalError("PUSH_ID2: malformed identifier '" + tkStr + "', expected format: name[index]");
        // const std::string schema(what[1]);
        const std::string sOffset1(what[2]);
        const int offset1(atoi(sOffset1.c_str()));

        // P1-E1: odczyt wprost do wariantu (getItemVT) - patrz PUSH_ID wyzej.
        auto valueOpt = payload->getItemVT(offset1);
        if (!valueOpt.has_value()) {
          rStack.emplace(std::monostate{});
          break;
        }

        rStack.push(std::move(*valueOpt));
      } break;
      default:
        return evalError("Unsupported token in expressionEvaluator");
    }
  };

#undef RDB_EVAL_PUSH

  if (rStack.empty()) return evalError("Invalid expression: empty evaluation stack");
  if (rStack.size() != 1) return evalError("Invalid expression: too many values on evaluation stack");

  return std::move(rStack.top());
}  // end fn
