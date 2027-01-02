#include "compiler.hpp"

#include <algorithm>
#include <bit>
#include <charconv>  // std::from_chars
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>  // std::pair, std::cmp_greater_equal
#include <variant>  // std::holds_alternative, std::get_if
#include <vector>

#include <fmt/format.h>
#include <spdlog/spdlog.h>
#include <boost/lexical_cast.hpp>
#include <boost/rational.hpp>
#include <boost/regex.hpp>

#include "checkedArith.hpp"     // arytmetyka indeksu generatora
#include "expressionShape.hpp"  // inferExpressionShape, exprShape
#include "exprSimplify.hpp"     // simplifyExpression
#include "rdb/payload.hpp"      // sizeof(rdb::payload) w wycenie pamieci historii
#include "rdb/probe.hpp"        // sonda E3: rozmiar planu, czas kompilacji
#include "rdb/rationalFormat.hpp"
#include "rdb/sizeLimits.hpp"
#include "rqlFunctions.hpp"  // jedyna lista funkcji skalarnych
#include "SOperations.hpp"   // hashLeftCount, saturatedTail, reguly ogona

using boost::lexical_cast;

// Bledy planu wracaja z compile() STATUSEM ("OK" albo zdanie dla uzytkownika) przez kazdy
// przebieg po kolei - bez wyjatkow. Do 2026-10 przebiegi gleboko w kompilatorze rzucaly
// wewnetrzny PlanError (oraz std::out_of_range i std::invalid_argument, ktorych nie lapal nikt
// po drodze), a compile() zamienial na status tylko pierwszy z nich. Dzis kazdy przebieg zwraca
// status, a pomocnicze funkcje (narrowInterval, firstIndexReaching, buildOutputSchema,
// computeRequiredCapacities) zwracaja wartosc albo powod odmowy.
//
// Zlamany niezmiennik kompilatora NIE jest bledem planu i nie moze wrocic do klienta jako "twoje
// zapytanie jest zle" - dlatego ma wlasny przedrostek (kInternalCompilerError). Engine::compile
// zglasza go jako Errc::Logic (w Pythonie InternalError), a demon traktuje jak blad krytyczny.
std::string internalCompilerError(const std::string &message) {
  SPDLOG_ERROR("{}{}", kInternalCompilerError, message);
  return std::string(kInternalCompilerError) + message;
}

bool isInternalCompilerError(std::string_view status) { return status.starts_with(kInternalCompilerError); }

std::string requireResolvedForEveryNode(const qTree &plan, const std::map<std::string, int> &resolved, std::string_view pass,
                                        std::string_view quantity) {
  // Reguła: kompilator nie wypuszcza planu z węzłem, dla którego nie policzył origin albo ogona.
  //
  // Do 2026-08-07 stało tu SPDLOG_WARN i `continue`. Ponieważ query::logicalOrigin
  // i query::startupLatency mają wartość domyślną 0, węzeł pominięty dostawał ZERO - czyli
  // najgroźniejszą z możliwych wartości: nie ma w niej ani niedefiniowalności, ani oczekiwania.
  // To jest dokładnie reżim ZANIŻAJĄCY, który tabela dokładności ogona wyklucza dla wszystkich
  // dziewięciu klas operatorów. Ostrzeżenie szło przy tym do logu, którego ctest nie czyta,
  // więc plan degradował po cichu.
  //
  // Że to błąd, a nie stan dopuszczalny, wynika z kształtu programu klauzuli FROM: ma on 1, 2
  // albo 3 tokeny i ZAWSZE zaczyna się od PUSH_STREAM - każdy inny kształt zatrzymuje wcześniej
  // compiler::resolveStreamIntervals(). Deklaracje i dyrektywy kompilatora są zaszczepiane
  // zerem przed pętlą. Nie ma więc legalnego planu, który zostawia węzeł nierozwiązany;
  // jeżeli tak się stanie, jest to defekt kompilatora - awaria aparatury, nie wynik.
  for (const auto &q : plan)
    if (!resolved.contains(q.id)) return internalCompilerError(fmt::format("{}: unresolved {} for '{}'", pass, quantity, q.id));
  return {"OK"};
}

namespace {
/// Wyliczanie interwałów w szerszym typie, z kontrolą zakresu.
///
/// Wzory operatorów mnożą licznik przez licznik i mianownik przez mianownik
/// ((D_a*D_b)/(D_a+D_b) dla przeplotu, (D_c*D_b)/(D_b-D_c) dla rozplotu), więc
/// dla interwałów o licznikach rzędu 10^4 iloczyn wychodzi poza int.
/// boost::rational<int> nie wykrywa przepełnienia - wynik jest wtedy cichym
/// śmieciem, który ujawniał się dopiero jako niezwiązany błąd walidacji planu
/// (dawny komunikat "You cannot make faster div from slower source"). Liczymy więc w 64 bitach
/// i sprawdzamy, czy wynik daje się w ogóle zapisać w typie interwału.
using wideRational = boost::rational<std::int64_t>;

wideRational widen(const boost::rational<int> &value) { return wideRational{value.numerator(), value.denominator()}; }

wideRational widen(int value) { return wideRational{value, 1}; }

constexpr const char *kIntervalOutOfRange =
    "Stream interval out of representable range - simplify the plan or use coarser intervals";

/// nullopt, gdy interwalu nie da sie zapisac w boost::rational<int> - wolajacy zwraca wtedy
/// kIntervalOutOfRange jako status planu.
std::optional<boost::rational<int>> narrowInterval(const wideRational &value, const std::string &id, const char *formula) {
  constexpr std::int64_t limit = std::numeric_limits<int>::max();
  if (value.numerator() > limit || value.numerator() < std::numeric_limits<int>::min() || value.denominator() > limit) {
    SPDLOG_ERROR("compiler: interval {} of stream '{}' ({}) is out of representable range", value, id, formula);
    return std::nullopt;
  }
  return boost::rational<int>{static_cast<int>(value.numerator()), static_cast<int>(value.denominator())};
}

/// Czy token jest agregatem okna rekordowego (`MIN(cells:10)` i rodzeństwo).
bool isWindowAggregate(command_id cmd) {
  return cmd == WINDOW_MIN || cmd == WINDOW_MAX || cmd == WINDOW_AVG || cmd == WINDOW_SUM;
}

/// Największa szerokość okna w liście SELECT tego zapytania, albo nic, gdy okien nie ma.
///
/// Czyta token WINDOW_* w OBU jego postaciach, bo przebiegi kompilatora widzą obie: szerokość
/// przed compiler::resolveWindowAggregates(), indeks grupy po nim. Obie są zwykłym `int`,
/// więc etap rozstrzyga tabela grup zapytania - pusta znaczy „jeszcze nierozwiązane".
///
/// Obsługa OBU postaci jest wymogiem poprawności, nie wygodą: ścieżka zapytań ad hoc
/// (executorsm::getAdHoc) kompiluje ŻYWY plan po raz drugi, więc przebiegi widzą wtedy
/// zapytania już rozwiązane. Bez tego indeks grupy uchodziłby za szerokość okna i psuł
/// origin przy pierwszym zapytaniu ad hoc do planu z oknem.
///
/// Różne szerokości w jednej liście SELECT są w porządku - to ten sam takt, inne okna.
/// Największa rozstrzyga origin, bo rekord powstaje dopiero wtedy, gdy definiują się
/// wszystkie jego pola.
std::optional<int> windowWidthOf(const query &q, std::string &error) {
  const bool resolved = !q.windowGroups.empty();
  std::optional<int> widest;
  for (const auto &f : q.lSchema)
    for (const auto &t : f.lProgram) {
      if (!isWindowAggregate(t.getCommandID())) continue;

      int width(0);
      if (resolved) {
        // Rozwiazany token niesie INDEKS GRUPY, a szerokosc stoi w tabeli grup zapytania.
        const auto *groupIndex = std::get_if<int>(&t.getVT());
        if (groupIndex == nullptr) {
          error = "Stream '" + q.id + "' has a malformed window aggregate token";
          return std::nullopt;
        }
        if (*groupIndex < 0 || std::cmp_greater_equal(*groupIndex, q.windowGroups.size())) {
          error = "Stream '" + q.id + "' has a window aggregate pointing outside its own window group table";
          return std::nullopt;
        }
        width = q.windowGroups[static_cast<size_t>(*groupIndex)].width;
      } else {
        // Token prosto z parsera niesie pare (szerokosc, poczatek podprogramu argumentu).
        const auto *shape = std::get_if<std::pair<int, int>>(&t.getVT());
        if (shape == nullptr) {
          error = "Stream '" + q.id + "' has a malformed window aggregate token";
          return std::nullopt;
        }
        width = shape->first;
      }

      if (width <= 0) {
        error = "Stream '" + q.id + "' has a window aggregate of width " + std::to_string(width) + "; width must be > 0";
        return std::nullopt;
      }
      widest = widest.has_value() ? std::max(*widest, width) : width;
    }
  return widest;
}

/// Indeks z nawiasu `strumien[k]` albo nullopt, gdy tekst nie jest liczba mieszczaca sie w int.
///
/// Literal odrzuca juz parser, a indeks generatora - genIndexFolder, wiec z tekstu RQL tu nie
/// dochodzi nic spoza zakresu. Do 2026-09-27 stal tu jednak atoi, ktory przepelnienie zamienia po
/// cichu na inny indeks (`4294967296` na 0, `4294967295` na -1), a tekst tokenu PUSH_ID2 przepisuje
/// takze sam kompilator. Kontrola zostaje wiec przy kazdym odczycie, nie tylko przy pierwszym.
std::optional<int> parseIndex(const std::string &text) {
  int value            = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
  return value;
}

/// Podloga i sufit iloczynu w * deltaOut/deltaSrc dla nieujemnego w, dokladnie w __int128 (#637).
///
/// Przy deltaOut = t1/t2 i deltaSrc = s1/s2 iloczyn to (w*t1*s2) / (t2*s1): dla w < 2^32 licznik
/// < 2^94, mianownik < 2^62. Wzory pojemnosci historii w computeRequiredCapacities liczyly go do
/// 2026-11-23 w boost::rational<int>, ktory nie wykrywa przepelnienia - przeplot 1/48000 # 60
/// dawal zrodlu a pojemnosc 287 zamiast 2880002, czyli odczyt spoza historii.
__int128 floorScaled(const std::int64_t w, const boost::rational<int> &deltaOut, const boost::rational<int> &deltaSrc) {
  const __int128 numerator   = __int128{w} * deltaOut.numerator() * deltaSrc.denominator();
  const __int128 denominator = __int128{deltaOut.denominator()} * deltaSrc.numerator();
  return numerator / denominator;
}

__int128 ceilScaled(const std::int64_t w, const boost::rational<int> &deltaOut, const boost::rational<int> &deltaSrc) {
  const __int128 numerator   = __int128{w} * deltaOut.numerator() * deltaSrc.denominator();
  const __int128 denominator = __int128{deltaOut.denominator()} * deltaSrc.numerator();
  return (numerator + denominator - 1) / denominator;
}
}  // namespace

namespace localContext {
// Klasa `[\w$]` zamiast `\w`: nazwa fizyczna instancji generatora zawiera `$` (`cell$0`),
// a `\w` sie na nim urywa. regex_search bral wtedy dopasowanie ZA `$` i z `cell$0[0]`
// wyciagal nazwe strumienia "0". Do 2026-08-31 nie bylo tego widac, bo nieznana nazwa
// degradowala sie po cichu do offsetu 0 bufora wejsciowego - czyli akurat do wartosci
// poprawnej dla jednozrodlowego konsumenta.
//
// Do #758 dwa ostatnie wzorce mialy `\w`, a pierwszy z nich takze kropke bez ukosnika: `cell$0.v` rozpadalo sie na
// strumien `cell` i pole `0`, a nazwa pola `p$q` czytala po cichu pole `p`.
boost::regex xprFieldId2(R"(([\w$]*)\[(\d*)\])");   // something[1]
boost::regex xprFieldIdX("([\\w$]*)\\[_]");         // something[_]
boost::regex xprFieldId1(R"(([\w$]*)\.([\w$]*))");  // something.in_schema
boost::regex xprFieldId3(R"(([\w$]*))");            // field_of_corn
}  // namespace localContext

using namespace localContext;

/** This procedure computes time delays (delta) for generated streams */
std::string compiler::resolveStreamIntervals() {
  while (true) {
    bool bOnceAgain(false);
    size_t unresolvedCount  = 0;
    size_t resolvedThisPass = 0;
    coreInstance.sort();
    for (auto &q : coreInstance) {
      if (q.lProgram.empty()) {
        continue; /* Declaration */
      }
      // Okno rekordowe w liście SELECT wymaga, żeby FROM było POJEDYNCZYM odwołaniem do
      // strumienia: okno czyta historię konkretnego strumienia po indeksie logicznym,
      // a złączenie takiej historii nie ma (payload wejściowy złączenia powstaje dopiero
      // w takcie konsumenta i nigdzie nie leży).
      std::string windowError;
      const auto windowWidth = windowWidthOf(q, windowError);
      if (!windowError.empty()) return windowError;
      if (windowWidth.has_value() && q.lProgram.size() != 1) {
        return "Stream '" + q.id +
               "' uses a window aggregate, so its FROM clause must be a single stream reference "
               "(a window reads the stored history of one stream)";
      }

      if (q.lProgram.size() == 1) {
        token tInstance(*(q.lProgram.begin()));
        // Źródło nierozwiązane w tym przebiegu daje deltę 0. Bez tej kontroli
        // strumień dostawał interwał 0 na stałe i NIKT nie prosił o kolejny
        // przebieg - o wyniku decydowała kolejność po coreInstance.sort().
        const boost::rational<int> sourceDelta = coreInstance.getDelta(tInstance.getStr_());
        if (sourceDelta == 0) {
          bOnceAgain = true;
          unresolvedCount++;
          continue;
        }
        if (q.rInterval == 0) resolvedThisPass++;
        // Okno rekordowe interwału NIE rusza: wydaje wynik co rekord źródła, tak samo jak
        // czysty przepis. Zmiana taktu należy wyłącznie do klauzuli FROM.
        q.rInterval = sourceDelta;
        continue;  // Just one stream
      }
      if (q.lProgram.size() != 3 && q.lProgram.size() != 2) {
        return internalCompilerError(
            fmt::format("compiler::prepareFields: unexpected program size {} for query '{}'", q.lProgram.size(), q.id));
      }
      // This is shit coded (these size2 i size3) and fast fixed
      bool size3           = (q.lProgram.size() == 3);
      std::list<token> loc = q.lProgram;
      token t1(*loc.begin());
      if (size3) loc.pop_front();
      token t2(*loc.begin());
      loc.pop_front();
      token op(*loc.begin());
      loc.pop_front();
      boost::rational<int> delta(-1);
      switch (op.getCommandID()) {
        case STREAM_HASH: {
          boost::rational<int> delta1 = coreInstance.getDelta(t1.getStr_());
          boost::rational<int> delta2 = coreInstance.getDelta(t2.getStr_());
          if (delta1 == 0 || delta2 == 0) {
            bOnceAgain = true;
            unresolvedCount++;
            continue;
          }
          const auto narrowed = narrowInterval((widen(delta1) * widen(delta2)) / (widen(delta1) + widen(delta2)), q.id,
                                               "(D_a*D_b)/(D_a+D_b)");  // deltaHash(delta1, delta2);
          if (!narrowed) return kIntervalOutOfRange;
          delta = *narrowed;
        } break;
        case STREAM_DEHASH_DIV: {
          boost::rational<int> delta1 = coreInstance.getDelta(t1.getStr_());
          boost::rational<int> delta2 = t2.getRI();  // There is no second stream
          // - just fraction argument
          if (delta2 <= 0) {
            return fmt::format("Stream '{}' has a non-positive interval argument; the '&' argument must be > 0", q.id);
          }
          if (delta1 == 0) {
            bOnceAgain = true;
            unresolvedCount++;
            continue;
          }  //           D_c * D_b
          //   D_a = --------------
          //           D_b - D_c
          if (delta1 == delta2)
            return fmt::format("Stream '{}' has an '&' argument equal to the source interval; the result interval is undefined",
                               q.id);
          // Źródło C = A#B ma interwał D_a*D_b/(D_a+D_b) < D_b, więc argument nie dłuższy od D_c
          // wyklucza przeplot z taką składową. Dotąd przechodził przedział D_c/2 <= D_b < D_c, w którym
          // wynik czytał rekordy źródła, zanim powstały. Przy D_b > D_c wynik jest zawsze wolniejszy od źródła.
          if (delta2 < delta1)
            return fmt::format(
                "Stream '{}' has an '&' argument shorter than the source interval; the source cannot be an interleave with that "
                "component",
                q.id);
          const auto narrowed = narrowInterval((widen(delta1) * widen(delta2)) / (widen(delta2) - widen(delta1)), q.id,
                                               "(D_c*D_b)/(D_b-D_c)");  // deltaDivMod(delta1, delta2);
          if (!narrowed) return kIntervalOutOfRange;
          delta = *narrowed;
        } break;
        case STREAM_DEHASH_MOD: {
          boost::rational<int> delta1 = coreInstance.getDelta(t1.getStr_());
          boost::rational<int> delta2 = t2.getRI();
          if (delta2 <= 0) {
            return fmt::format("Stream '{}' has a non-positive interval argument; the '%' argument must be > 0", q.id);
          }
          if (delta1 == 0) {
            bOnceAgain = true;
            unresolvedCount++;
            continue;
          }  //           D_c * D_a
          //   D_b = --------------
          //           D_a - D_c
          if (delta1 == delta2)
            return fmt::format("Stream '{}' has a '%' argument equal to the source interval; the result interval is undefined",
                               q.id);
          // Ta sama zasada co dla '&': argument to interwał drugiej składowej przeplotu, więc musi
          // być dłuższy od interwału źródła.
          if (delta2 < delta1)
            return fmt::format(
                "Stream '{}' has a '%' argument shorter than the source interval; the source cannot be an interleave with that "
                "component",
                q.id);
          const auto narrowed = narrowInterval((widen(delta2) * widen(delta1)) / (widen(delta2) - widen(delta1)), q.id,
                                               "(D_c*D_a)/(D_a-D_c)");  // deltaDivMod(delta2, delta1);  (NOTICE DIFF SEQ!)
          if (!narrowed) return kIntervalOutOfRange;
          delta = *narrowed;
        } break;
        case STREAM_SUBTRACT: {
          boost::rational<int> delta1 = coreInstance.getDelta(t1.getStr_());
          boost::rational<int> delta2 = op.getRI();
          if (delta1 == 0) {
            bOnceAgain = true;
            unresolvedCount++;
            continue;
          }
          if (delta2 <= 0) {
            return fmt::format("Stream '{}' subtracts to a zero target interval; the '-' argument must be > 0", q.id);
          }
          delta = delta2;
        } break;
        case STREAM_ADD: {
          boost::rational<int> delta1 = coreInstance.getDelta(t1.getStr_());
          boost::rational<int> delta2 = coreInstance.getDelta(t2.getStr_());
          if (delta1 == 0 || delta2 == 0) {
            bOnceAgain = true;
            unresolvedCount++;
            continue;
          }
          delta = std::min(delta1, delta2);  // deltaAdd(delta1, delta2);
        } break;
        case STREAM_AVG:
        case STREAM_MIN:
        case STREAM_MAX:
        case STREAM_SUM:
        // Delta UNCHANGED ! (like time move)
        case STREAM_TIMEMOVE: {
          boost::rational<int> delta1 = coreInstance.getDelta(t1.getStr_());
          if (delta1 == 0) {
            bOnceAgain = true;
            unresolvedCount++;
            continue;
          }
          delta = delta1;
        } break;
        case STREAM_AGSE: {
          // ->>> check need
          // core1@(5,3) ->
          // push_stream core0 -> deltaSrc
          // stream agse <5,3> -> step_of_window,size_of_window
          boost::rational<int> coreDelta = coreInstance.getDelta(t1.getStr_());
          if (coreDelta == 0) {
            bOnceAgain = true;
            unresolvedCount++;
            continue;
          }
          const int coreWindow    = coreInstance.getQuery(t1.getStr_()).descriptorStorage().flatElementCount();
          auto [step, windowSize] = std::get<std::pair<int, int>>(op.getVT());
          if (step <= 0) {
            return fmt::format("Stream '{}' has an AGSE step of {}; the step in @(step,window) must be > 0", q.id, step);
          }
          windowSize = abs(windowSize);
          // if (windowSize < 0) {  // windowSize < 0  (need to double-check and UT cover)
          //   delta = deltaSrc / windowSizeSrc;
          //   delta *= abs(windowSize);
          //   delta /= step;
          // } else
          // delta = (deltaSrc / windowSizeSrc) * step;

          const auto narrowed = narrowInterval((widen(coreDelta) * widen(step)) / widen(coreWindow), q.id, "(D_src*k)/F");
          if (!narrowed) return kIntervalOutOfRange;
          delta = *narrowed;
        } break;
        default:
          SPDLOG_ERROR("Undefined token: command={}", op.getStrCommandID());
          return {"Undefined token/command on list"};
      }  // switch ( op.getCommandID() )
      if (delta == -1) {
        return internalCompilerError(
            fmt::format("compiler::prepareFields: stream interval (delta) not resolved for query '{}'", q.id));
      }
      // Nie wypuszczamy niedodatniej delty do kolejnego wezla ani do rachunku origin/ogona.
      // Wejscie jest juz sprawdzone, wiec taki wynik oznacza defekt wyliczania interwalu.
      if (delta <= 0)
        return internalCompilerError(fmt::format("compiler::resolveStreamIntervals: non-positive interval for '{}'", q.id));
      if (q.rInterval == 0) resolvedThisPass++;
      q.rInterval = delta;  // There is established delta value - return value
    }  // BOOST_FOREACH ( query & q , coreInstance )
    if (!bOnceAgain) break;
    // Cyklem jest dopiero BRAK POSTĘPU: przebieg, w którym nie rozwiązano ani
    // jednego strumienia. Dawny warunek (unresolvedCount >= prevUnresolved)
    // wymagał ŚCISŁEGO spadku licznika w każdym przebiegu, więc był heurystyką
    // postępu, a nie detektorem cykli - i odrzucał plany bezcykliczne zależnie
    // od tego, jak coreInstance.sort() ustawił kolejność oceny.
    if (resolvedThisPass == 0) {
      SPDLOG_ERROR("Circular dependency: stream interval resolution stalled with {} unresolved streams", unresolvedCount);
      return {"Circular dependency in stream definitions"};
    }
    coreInstance.sort();
  }  // while(true)
  coreInstance.sort();
  return {"OK"};
}

namespace {
/// Czy parametr operatora siedzi W TOKENIE operatora.
///
/// Rozstrzyga o tym to samo co w consumesTwoPrecedingTokens(): miejsce parametru.
/// `&`, `%` niosa swoj parametr jako OPERAND (PUSH_VAL), wiec trafia on do nazwy przez
/// argumenty; `#`, `+` i reduktory parametru nie maja w ogole. Pozostale - `@(k,L)`, `>N`,
/// `-r` - trzymaja go w tokenie i tylko one potrzebuja osobnego fragmentu nazwy.
///
/// Lista jest NEGATYWNA celowo, odwrotnie niz w consumesTwoPrecedingTokens(). Tam pomylka
/// w strone "dwuargumentowy" siegala poza poczatek listy tokenow, wiec bezpieczny domysl
/// brzmial "jednoargumentowy". Tutaj pomylka w strone "bez parametru" daje DWA ROZNE wezly
/// o tej samej nazwie, czyli cicha zla odpowiedz; pomylka w druga strone daje tylko brzydsza
/// nazwe z nadmiarowym "_0". Nowy operator jest wiec domyslnie parametryczny.
bool carriesParameterInToken(command_id cmd) {
  switch (cmd) {
    case STREAM_HASH:
    case STREAM_ADD:
    case STREAM_DEHASH_DIV:
    case STREAM_DEHASH_MOD:
    case STREAM_AVG:
    case STREAM_MIN:
    case STREAM_MAX:
    case STREAM_SUM:
      return false;
    default:
      return true;
  }
}

/// Fragment nazwy substratu odpowiadajacy JEDNEJ wartosci tokenu.
///
/// Nazwa substratu jest zarazem nazwa artefaktu na dysku, wiec fragment musi byc
/// identyfikatorem: cyfry, litery i podkreslenie. Stad dwa zabiegi:
///   * kreska ulamkowa liczby wymiernej idzie na podkreslenie (1/4 -> "1_4") - do 2026-08-29
///     nazwa substratu `&`/`%` niosla `/` wprost z token::getStr_(), czyli separator sciezki
///     w nazwie pliku;
///   * minus liczby ujemnej idzie na "N" (-10 -> "N10") - okno `@(1,-10)` jest legalne,
///     a `-` w nazwie strumienia nie jest.
std::string streamNameFragment(const rdb::descFldVT &value) {
  auto number = [](long long v) { return v < 0 ? "N" + std::to_string(-v) : std::to_string(v); };
  return std::visit(
      [&number](const auto &v) -> std::string {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, std::monostate>)
          return {};
        else if constexpr (std::is_same_v<T, std::string>)
          return v;
        else if constexpr (std::is_same_v<T, boost::rational<int>>)
          return number(v.numerator()) + "_" + number(v.denominator());
        else if constexpr (std::is_same_v<T, std::pair<int, int>>)
          return number(v.first) + "_" + number(v.second);
        else if constexpr (std::is_same_v<T, std::pair<std::string, int>>)
          return v.first + "_" + number(v.second);
        else
          // Zadna klauzula FROM nie niesie zmiennoprzecinkowego parametru - wariant istnieje,
          // bo descFldVT sluzy takze wyrazeniom pol. Rationalize() w parserze zamienia ulamek
          // dziesietny na wymierny, zanim token trafi do programu strumienia.
          return number(static_cast<long long>(v));
      },
      value);
}

/// Prog, powyzej ktorego nazwa czytelna ustepuje skrotowi - patrz compiler::composeStreamName().
///
/// Sufit twardy to NAME_MAX (255) MINUS najdluzszy sufiks artefaktu. Sufiksy w drzewie:
/// `.desc`, `.meta`, `.shadow`, `.duration`, `.tmp`, przy czym `.tmp` NAKLADA sie na `.meta`
/// (metaIndexStore.cc: `.tmp.<pid>.<n>` na sciezce pliku meta, razem do 20 B), a dumpManager dokleja
/// `_dump_NNN.tmp` (13 B). 200 zostawia ponad 30 B zapasu pod kazdy z nich.
///
/// Od gory prog lezy POWYZEJ wszystkiego, co dzis istnieje: najdluzsza nazwa substratu
/// w drzewie testow ma 49 B, a w przypadkach uzycia z paper-arXiv 142 B. Galaz skrotu nie
/// odpala sie wiec w zadnym istniejacym planie - zdejmuje sufit, nie przemianowuje dorobku.
constexpr std::size_t substratNameBudget_C = 200;
constexpr std::uint64_t kFnv1aOffsetBasis  = 14'695'981'039'346'656'037ULL;
constexpr std::uint64_t kFnv1aPrime        = 1'099'511'628'211ULL;

/// Skrot FNV-1a 64-bit, 16 znakow szesnastkowych.
///
/// Wlasna implementacja, a nie std::hash: nazwa substratu trafia na dysk jako nazwa pliku
/// i do wzorcow testow integracyjnych, wiec musi byc identyczna miedzy wersjami biblioteki
/// standardowej i miedzy platformami. std::hash<std::string> tego nie gwarantuje.
std::string nameDigest(const std::string &text) {
  std::uint64_t hash = kFnv1aOffsetBasis;
  for (const unsigned char character : text) {
    hash ^= character;
    hash *= kFnv1aPrime;
  }
  return std::format("{:016x}", hash);
}
}  // namespace

/// Nazwa substratu wydzielonego dla jednego operatora klauzuli FROM.
///
/// Ksztalt: OPERATOR [_parametr] [_arg2] _arg1. Parametr wchodzi do nazwy, bo INACZEJ
/// nazwa nie identyfikuje wezla. Do 2026-08-29 skladala sie wylacznie z operatora
/// i operandow, wiec dwa rozne okna nad tym samym zrodlem
///
///     SELECT * STREAM m1 FROM (a@(1,4))>2
///     SELECT * STREAM m2 FROM (a@(2,8))>2
///
/// dawaly JEDEN substrat STREAM_AGSE_a, a m2 po cichu liczylo okno z m1. To samo dotyczylo
/// `>N` i `-r`. Defekt byl osiagalny juz wczesniej, ale forma funkcyjna SUMC(x@(k,L)) czyni
/// go typowym: dwa rozne okna nad jednym zrodlem to zwykly zapis, nie przypadek brzegowy.
///
/// Po tej zmianie nazwa niesie CALA trojke (operator, parametr, operandy), wiec rowna nazwa
/// oznacza rowny program: deduplicateSubstrats() scala duplikaty, a rozne wezly sie nie zderza.
///
/// POSTAC HYBRYDOWA (2026-08-29). Nazwa rosnie LINIOWO z arnoscia klauzuli FROM: kazdy poziom
/// zagniezdzenia dokleja operator, podkreslenie i nazwe operandu. Przy nazwach 7-znakowych
/// `STREAM_HASH` konczy sie okolo 13. operandu, bo nazwa substratu jest zarazem nazwa pliku,
/// a ta ma sufit NAME_MAX. Plaski przeplot kilkunastu strumieni jest wiec dzis niezapisywalny
/// i wymaga recznego rozbicia na pomocnicze zapytania - obejscie widoczne w RQL i psujace
/// teze, ze program odzwierciedla strukture zadania.
///
/// Skracanie prefiksow (`H_` zamiast `STREAM_HASH_`) przesuwa ten prog, ale go nie usuwa:
/// wzrost pozostaje liniowy, a krotszy prefiks czesciej zderza sie z przestrzenia nazw
/// uzytkownika. Dlatego po przekroczeniu progu nazwa czytelna ustepuje skrotowi:
///
///     STREAM_HASH_a_b_c            (ponizej progu - jak dotad)
///     STREAM_HASH_x7f3a91c48d20e6b5 (powyzej progu - sufit staly)
///
/// Skrot liczy sie z CALEJ nazwy czytelnej, wiec nazwa pozostaje czysta funkcja tej samej
/// trojki co dotad. To utrzymuje oba niezmienniki: „rowna nazwa oznacza rowny program" oraz
/// odtwarzanie nazwy wezla przeplotu w factorMatchedHashTimeMoves(), ktore sklada ja od nowa
/// z nazw zrodel i szuka po niej istniejacego wezla. Prefiks operatora zostaje czytelny, bo
/// `xretractor -c` ma nadal pokazywac RODZAJ wezla; ginie wylacznie lista operandow, ktora
/// przy kilkunastu ogniwach i tak jest nieczytelna.
///
/// Jednoznacznosci pilnuje validateSubstratNameUniqueness().
std::string compiler::composeStreamName(const std::string &sName1, const std::string &sName2, const token &cmd) {
  const std::string operatorName(GetStringcommand_id(cmd.getCommandID()));
  std::string retVal(operatorName);
  if (carriesParameterInToken(cmd.getCommandID())) {
    const auto parameter = streamNameFragment(cmd.getVT());
    if (!parameter.empty()) retVal += "_" + parameter;
  }
  if (!sName2.empty()) retVal += "_" + sName2;
  retVal += "_" + sName1;

  if (retVal.size() <= substratNameBudget_C) return retVal;
  return operatorName + "_x" + nameDigest(retVal);
}

namespace {
/// Zapis podwyrazenia `operator(arg2,arg1)` dla query::fromExpression. Ta sama trojka co w composeStreamName(), ale
/// z nawiasami, ktorych nazwa strumienia miec nie moze - dlatego `A_B + C` i `A + B_C` maja rozne zapisy (#474).
std::string composeFromExpression(const std::string &arg1, const std::string &arg2, const token &cmd) {
  std::string parameter;
  if (carriesParameterInToken(cmd.getCommandID())) parameter = streamNameFragment(cmd.getVT());
  return std::format("{}[{}]({},{})", GetStringcommand_id(cmd.getCommandID()), parameter, arg2, arg1);
}

/// Zapis operandu: dla substratu jego podwyrazenie, dla kazdego innego strumienia sama nazwa.
std::string fromExpressionOf(qTree &plan, const std::string &stream) {
  const std::string &expression = plan.getQuery(stream).fromExpression;
  return expression.empty() ? stream : expression;
}

/// Czy operator klauzuli FROM zjada DWA poprzedzające tokeny, czy jeden.
///
/// Rozstrzyga o tym miejsce parametru, nie „dwuargumentowość" w potocznym sensie:
///   * `#`, `+` - dwa strumienie, więc dwa tokeny PUSH_STREAM;
///   * `&`, `%` - strumień i liczba wymierna, więc PUSH_STREAM + PUSH_VAL;
///   * `>N`, `-r`, `@(k,L)` - parametr siedzi W SAMYM TOKENIE operatora
///     (patrz RQLParser: `recpToken(STREAM_TIMEMOVE, int)`, `recpToken(STREAM_SUBTRACT, rational)`,
///     `program.emplace_back(STREAM_AGSE, pair)`), więc poprzedza je JEDEN token.
///
/// Lista jest POZYTYWNA celowo. Do 2026-08-09 stała tu czarna lista
/// (`cmd != STREAM_TIMEMOVE && cmd != STREAM_SUBTRACT`), przez którą `@` uchodziło za
/// dwutokenowe. Dla `(A@(1,4))>1` po zdjęciu jedynego argumentu `@` lista programu miała
/// już tylko `[STREAM_TIMEMOVE]`, a kod sięgał po drugi argument: dereferencjonował
/// WARTOWNIKA listy i go kasował. Skutkiem było uszkodzenie sterty ujawniane dopiero
/// w qTree::topologicalSort() jako odczyt zwolnionej pamięci. Czarna lista milczy przy
/// każdym nowym operatorze; pozytywna zawodzi w stronę bezpieczną - nowy operator jest
/// domyślnie jednotokenowy i nie sięga poza początek listy.
bool consumesTwoPrecedingTokens(command_id cmd) {
  switch (cmd) {
    case STREAM_HASH:
    case STREAM_ADD:
    case STREAM_DEHASH_DIV:
    case STREAM_DEHASH_MOD:
      return true;
    default:
      return false;
  }
}

/// Wpis schematu o zadanej nazwie: (indeks PLASKI pierwszego slotu, liczba slotow).
/// nullopt = w tym schemacie nie ma wpisu o tej nazwie.
///
/// Numeracja jest ta sama, ktora widzi WYKONANIE: payload::getItemVT() adresuje sloty plaskie,
/// wiec `T[N]` zajmuje N pozycji, a pole konfiguracyjne deskryptora (TYPE, REF, RETENTION,
/// RETMEMORY) nie zajmuje zadnej. compiler::sourceFieldAt() chodzi po tej samej numeracji
/// w druga strone.
///
/// Do 2026-08-31 nazwa rozwiazywala sie na NUMER WPISU schematu, a `strumien[k]` na indeks
/// plaski. Dopoki zaden wpis nie byl tablica, obie liczby byly rowne i roznicy nie bylo widac;
/// przy `DECLARE a INTEGER[3], b INTEGER` zapis `SELECT b` czytal `a[1]`.
///
/// `legacy` szuka wedlug nazw, ktore polom dawalo wydanie 0.1.18 (field::legacyName).
std::optional<std::pair<int, int>> namedEntrySlots(const query &q, const std::string &name, bool legacy = false) {
  int flatIndex(0);
  for (const auto &f : q.lSchema) {
    const auto type = f.field_.rtype;
    if (type == rdb::TYPE || type == rdb::REF || type == rdb::RETENTION || type == rdb::RETMEMORY) continue;
    const int slots = rdb::flatElementCount(f.field_);
    if ((legacy && !f.legacyName.empty() ? f.legacyName : f.field_.rname) == name) return std::make_pair(flatIndex, slots);
    flatIndex += slots;
  }
  return std::nullopt;
}

/// Slot pola wskazanego GOLA NAZWA - czyli wpisu, ktory MUSI byc pojedynczy.
///
/// Nazwa tablicy nie jest nazwa pola: `DECLARE a INTEGER[3]` deklaruje trzy pola `a[0]`,
/// `a[1]`, `a[2]`, a `a` jest nazwa calego wpisu. Do 2026-08-31 goła nazwa tablicy czytala
/// po cichu element zerowy, a w oknie znaczyla jeszcze co innego - redukcje po WSZYSTKICH
/// elementach rekordu naraz, czyli po rownoleglych kanalach zamiast po czasie.
/// @param error wypelniany, gdy nazwa wskazuje wpis TABLICOWY; pusty, gdy wpisu po prostu nie ma
std::optional<int> singleFieldSlot(const query &q, const std::string &name, const std::string &streamId, std::string &error) {
  const auto entry = namedEntrySlots(q, name);
  if (!entry.has_value()) return std::nullopt;
  const auto [firstSlot, slots] = *entry;
  if (slots > 1) {
    error = "'" + name + "' names an array of " + std::to_string(slots) + " fields in stream '" + streamId +
            "', not a single field - index one element: " + name + "[0] .. " + name + "[" + std::to_string(slots - 1) + "]";
    return std::nullopt;
  }
  return firstSlot;
}

/// Schemat strumienia POCHODNEGO rozwinięty na sloty płaskie.
///
/// Schemat węzła pochodnego jest indeksowany POZYCJĄ PŁASKĄ: buildOutputSchema() numeruje
/// `źródło[offset]` po jednym slocie na wpis, PUSH_ID niesie indeks płaski (patrz
/// sourceFieldAt()), payload::setItemVT() przyjmuje indeks płaski, a
/// streamInstance::constructOutputPayload() zapisuje jedną wartość na wpis schematu.
/// Wpis z `rarray > 1` łamie tę zgodność: zajmuje N slotów rekordu, ale przesuwa licznik
/// o jeden. Elementy 1..N-1 nie zostają wtedy nigdy zapisane, a dalsza numeracja rozjeżdża
/// się z układem rekordu - stąd zera w oknie nad `(cells>1)` i jednopolowy wynik `SELECT *`
/// nad `INTEGER[24]`.
///
/// Rozwinięcie dotyczy WYŁĄCZNIE schematów pochodnych. Deklaracja zachowuje `T[N]`: to jest
/// jej zapis w `.desc` i umowa polecenia DECLARE. Układ bajtów się nie zmienia - N pól
/// skalarnych `T` zajmuje tyle samo miejsca co `T[N]`.
std::list<field> flattenArrayFields(const std::list<field> &schema) {
  std::list<field> result;
  for (const auto &f : schema) {
    const int slots = rdb::flatElementCount(f.field_);
    if (slots == 1) {
      result.push_back(f);
      continue;
    }
    for (int slot = 0; slot < slots; ++slot)
      result.emplace_back(rdb::rField(f.field_.rname + "_" + std::to_string(slot), f.field_.rlen, 1, f.field_.rtype),
                          f.lProgram);
  }
  return result;
}
}  // namespace

/* Goal of this procedure is to provide stream to canonical form
TODO: Stream_MAX,MIN,AVG...
*/
std::string compiler::extractIntermediateStreams() {
  runningPrograms_.clear();
  coreInstance.sort();

  auto substratType_C = std::string(coreInstance.exists(":DEFAULT") ? "MEMORY" : "DEFAULT");
  auto substratTypeIt = std::ranges::find_if(coreInstance,  //
                                             [](const auto &qry) { return qry.id == ":SUBSTRAT"; });
  if (substratTypeIt != std::end(coreInstance)) substratType_C = substratTypeIt->filename;
  std::ranges::transform(substratType_C, substratType_C.begin(), ::toupper);

  // NOLINTNEXTLINE(modernize-loop-convert): extractIntermediateStreams() może powiększyć qTree i unieważnić iteratory.
  for (size_t queryIndex = 0; queryIndex < coreInstance.size(); ++queryIndex) {
    // Optimization phase 2. Redukuj jedno zapytanie do punktu stałego;
    // push_back() może unieważnić iteratory qTree, dlatego zapytanie jest
    // pobierane ponownie po indeksie w każdej rundzie.
    while (coreInstance.at(queryIndex).isReductionRequired()) {
      bool extracted     = false;
      auto &currentQuery = coreInstance.at(queryIndex);
      for (auto it2 = currentQuery.lProgram.begin(); it2 != currentQuery.lProgram.end(); ++it2) {
        if (                                              //
            (*it2).getStrCommandID() != "PUSH_STREAM" &&  //
            (*it2).getStrCommandID() != "PUSH_VAL") {
          query newQuery;
          std::string arg1;
          std::string arg2;

          const command_id cmd = (*it2).getCommandID();
          const int argCount   = consumesTwoPrecedingTokens(cmd) ? 2 : 1;

          // Operator poprzedza w programie DOKŁADNIE argCount tokenów; cofamy się na pierwszy
          // z nich i wycinamy cały podciąg [argumenty..., operator] jednym erase().
          //
          // Dawniej robiło to erase() przeplatane z `--it2`. Gdy kasowany token stał na początku
          // listy, dekrementacja schodziła PRZED begin() - formalnie zachowanie niezdefiniowane,
          // działające wyłącznie dlatego, że std::list w libstdc++ jest cyklem z wartownikiem
          // i `++` wracało na begin(). Ta sama konstrukcja o jeden krok dalej (sięgnięcie po
          // nieistniejący drugi argument `@`) kasowała wartownika i psuła stertę.
          if (std::distance(currentQuery.lProgram.begin(), it2) < argCount) {
            return internalCompilerError(fmt::format(
                "compiler::extractIntermediateStreams: operator '{}' in query '{}' has {} "
                "preceding tokens, needs {}",
                GetStringcommand_id(cmd), currentQuery.id, std::distance(currentQuery.lProgram.begin(), it2), argCount));
          }
          auto firstArg = it2;
          std::advance(firstArg, -argCount);
          const auto afterOperator = std::next(it2);

          // Kolejność w substracie zostaje taka jak w programie źródłowym.
          newQuery.lProgram.assign(firstArg, afterOperator);

          // arg1 to token STOJĄCY BEZPOŚREDNIO PRZED operatorem, arg2 - ten przed nim.
          //
          // Fragment nazwy, nie token::getStr_(): dla PUSH_STREAM oba dają tę samą nazwę
          // strumienia, ale dla PUSH_VAL `&`/`%` getStr_() renderuje liczbę wymierną z kreską
          // ułamkową, czyli wstawia separator ścieżki w nazwę artefaktu na dysku.
          auto argIt = firstArg;
          if (argCount == 2) {
            arg2 = streamNameFragment((*argIt).getVT());
            ++argIt;
          }
          arg1 = streamNameFragment((*argIt).getVT());

          std::list<token> lTempProgram;
          lTempProgram.emplace_back(PUSH_TSCAN);
          newQuery.lSchema.emplace_back(rdb::rField("*", 1, 1, rdb::BYTE), lTempProgram);
          newQuery.policy     = std::make_pair(substratType_C, 1);
          newQuery.id         = composeStreamName(arg1, arg2, *it2);
          newQuery.isSubstrat = true;
          const auto operand  = [this](const token &t) {
            return t.getCommandID() == PUSH_STREAM ? fromExpressionOf(coreInstance, t.getStr_()) : streamNameFragment(t.getVT());
          };
          newQuery.fromExpression = composeFromExpression(operand(*argIt), argCount == 2 ? operand(*firstArg) : "", *it2);
          it2                     = currentQuery.lProgram.erase(firstArg, afterOperator);
          currentQuery.lProgram.insert(it2, token(PUSH_STREAM, newQuery.id));
          // Zapytanie ad hoc powtarza podwyrazenie dzialajacego substratu: czyta z niego, drugi wezel nie powstaje. Jego
          // program mogl zostac przepisany (`m>1` zamiast `(src>1)>1`), a przez `m` nie widac nazwy `src`, wiec do
          // returnRunningPrograms() wezel dostaje program pierwotny (#748).
          const auto running = std::ranges::find_if(coreInstance, [&newQuery](const query &q) {
            return q.isCompiled && q.id == newQuery.id && q.fromExpression == newQuery.fromExpression;
          });
          if (running == std::end(coreInstance)) {
            coreInstance.push_back(newQuery);
          } else {
            runningPrograms_.try_emplace(running->id, running->lProgram);
            running->lProgram = newQuery.lProgram;
          }
          extracted = true;
          break;
        }  // Endif PUSH_STREAM, PUSH_VAL
      }  // Endfor
      if (!extracted) {
        return internalCompilerError(
            fmt::format("compiler::extractIntermediateStreams: query '{}' requires reduction but no operator "
                        "was extracted",
                        coreInstance.at(queryIndex).id));
      }
    }  // Endwhile
  }  // Endfor
  return {"OK"};
}

/// Oddaje dzialajacym substratom programy sprzed extractIntermediateStreams() (#748).
///
/// MUSI stac ZA localizeFieldOffsets(): tam odwolania po nazwach staja sie numerami slotow, wiec dalej nikt nie szuka
/// zrodel przez substraty. Musi tez stac PRZED computeLogicalOrigin(), bo poczatek, ogon i pojemnosc historii maja
/// wyjsc dla programu, ktory naprawde dziala. Nowe substraty potrzebne tylko pierwotnemu programowi znikaja.
void compiler::returnRunningPrograms() {
  if (runningPrograms_.empty()) return;
  for (auto &[id, program] : runningPrograms_)
    coreInstance.getQuery(id).lProgram = std::move(program);
  runningPrograms_.clear();
  eraseUnreferencedSubstrats();
}

/// Usuwa substraty, z ktorych nikt nie czyta. Wezel skompilowany wczesniej zostaje: dziala, a program, ktory go czyta,
/// moze czekac w runningPrograms_.
void compiler::eraseUnreferencedSubstrats() {
  bool removed = true;
  while (removed) {
    std::set<std::string> referenced;
    for (const auto &qry : coreInstance)
      for (const auto &item : qry.lProgram)
        if (item.getCommandID() == PUSH_STREAM) referenced.insert(item.getStr_());

    auto newEnd = std::ranges::remove_if(
        coreInstance, [&](const query &qry) { return qry.isSubstrat && !qry.isCompiled && !referenced.contains(qry.id); });
    removed = newEnd.begin() != coreInstance.end();
    coreInstance.erase(newEnd.begin(), newEnd.end());
  }
}

// Goal of this procedure is to unroll schema based of given command
std::string compiler::buildOutputSchema(const std::string &sName1, const std::string &sName2, token &cmd_token,
                                        std::list<field> &schemaOut) {
  std::list<field> lRetVal;
  const command_id cmd = cmd_token.getCommandID();
  // Merge of schemas for junction of hash type
  if (cmd == STREAM_HASH) {
    const auto lhs = coreInstance.getQuery(sName1).descriptorStorage();
    const auto rhs = coreInstance.getQuery(sName2).descriptorStorage();
    // Nazwy i programy pol z lewego skladnika, ksztalt ze slotu wejscia (query::descriptorFrom):
    // na kazdej pozycji dluzszy z dwoch elementow, w obu kolejnosciach skladnikow. Do 2026-09-27
    // ksztalt tez szedl za lewym skladnikiem.
    rdb::Descriptor slots;
    slots.composeHashDescriptorFrom(sName1, lhs, rhs);
    lRetVal = flattenArrayFields(coreInstance.getQuery(sName1).lSchema);
    for (auto &&[f, slot] : std::views::zip(lRetVal, slots)) {
      f.field_.rtype  = slot.rtype;
      f.field_.rlen   = slot.rlen;
      f.field_.rarray = slot.rarray;
    }
  } else if (cmd == STREAM_DEHASH_DIV || cmd == STREAM_DEHASH_MOD)
    lRetVal = flattenArrayFields(coreInstance.getQuery(sName1).lSchema);  // NOLINT(bugprone-branch-clone)
  else if (cmd == STREAM_ADD) {
    int fieldCountSh = 0;
    // Indeks w PUSH_ID jest liczony od PIERWSZEGO wystapienia nazwy w FROM - na nie
    // localizeFieldOffsets() przepisuje odwolanie. Przy sumie strumienia z samym soba (`a+a`)
    // prawa strona nie zaczyna wiec od zera, tylko liczy dalej za lewa: inaczej jej pola
    // czytalyby sloty lewej polowy rekordu wejsciowego.
    int i = 0;
    for (const auto &side : {sName1, sName2}) {
      if (side != sName1) i = 0;
      for (const auto &f : flattenArrayFields(coreInstance.getQuery(side).lSchema)) {
        field intf(rdb::rField(side + "_" + boost::lexical_cast<std::string>(fieldCountSh++), f.field_.rlen, f.field_.rarray,
                               f.field_.rtype),
                   token(PUSH_ID, std::make_pair(side, i++)));
        lRetVal.push_back(intf);
      }
    }
    schemaOut = std::move(lRetVal);
    return "OK";
  } else if (cmd == STREAM_SUBTRACT)
    lRetVal = flattenArrayFields(coreInstance.getQuery(sName1).lSchema);
  else if (cmd == STREAM_TIMEMOVE)
    lRetVal = flattenArrayFields(coreInstance.getQuery(sName1).lSchema);
  else if (cmd == STREAM_AVG || cmd == STREAM_MIN || cmd == STREAM_MAX || cmd == STREAM_SUM) {
    // Typ pola ten sam co slotu rekordu wejsciowego (query::descriptorFrom). Do 2026-09-14 stal tu
    // RATIONAL na sztywno, wiec `SELECT * FROM x.max` nad DOUBLE 3000000000.5 zapisywalo
    // przepelniony `rational<int>`, a nad 0.333333333333 - 1/3.
    const char *name = "sum";
    if (cmd == STREAM_AVG)
      name = "avg";
    else if (cmd == STREAM_MIN)
      name = "min";
    else if (cmd == STREAM_MAX)
      name = "max";
    auto [sourceType, sourceLen]   = coreInstance[sName1].descriptorStorage().widestFieldType();
    auto [reducedType, reducedLen] = reductionResultField(sourceType, sourceLen);
    field intf(rdb::rField(name, reducedLen, 1, reducedType), token(PUSH_ID, std::make_pair(sName1, 0)));
    lRetVal.push_back(intf);
    schemaOut = std::move(lRetVal);
    return "OK";
  } else if (cmd == STREAM_AGSE) {
    // Unrolling schema for agse - discussion needed if we need do that this way
    auto [step, windowSize] = std::get<std::pair<int, int>>(cmd_token.getVT());
    auto [maxType, maxLen]  = coreInstance[sName1].descriptorStorage().widestFieldType();
    std::list<field> schema;
    for (int i = 0; i < abs(windowSize); i++) {
      field intf(rdb::flatSlotField(sName1 + "_" + lexical_cast<std::string>(i), maxType, maxLen),
                 token(PUSH_ID, std::make_pair(sName1, 0)));
      schema.push_back(intf);
    }

    lRetVal = schema;
  } else {
    return internalCompilerError(fmt::format("compiler: undefined stream token command in combine function: str={} cmd={}",
                                             cmd_token.getStr_(), cmd_token.getStrCommandID()));
  }
  // Pole wezla pochodnego jest ODWOLANIEM do slotu operandu, a nie kopia jego rachunku:
  // operand jest zmaterializowany, wiec wartosc juz policzyl i lezy ona w jego rekordzie.
  // Stad program pola jest ZAWSZE jednotokenowy.
  //
  // Do 2026-08-31 stalo tu `pop_front()` + `emplace_front()`, czyli podmiana PIERWSZEGO
  // tokena. Dla galezi kopiujacych schemat operandu (HASH, DEHASH, SUBTRACT, TIMEMOVE -
  // przez flattenArrayFields) program operandu wchodzil w calosci, a podmiana zdejmowala
  // tylko jego pierwszy token. Pole `a+b` producenta dawalo wiec w konsumencie program
  // `PUSH_ID2(s[0]); PUSH_ID(b); ADD` i `SELECT * STREAM t FROM s>1` konczylo sie
  // komunikatem `No field of given name in stream schema ID3`; pole `MIN(a:2)` przenosilo
  // do konsumenta token WINDOW_*, przez ktory straznik okna w resolveStreamIntervals()
  // odrzucal kazdy wezel fullscan nad strumieniem z oknem - lacznie z substratami, ktore
  // kompilator wystawia sam. Jednotokenowe programy dzialaly, bo dla nich podmiana
  // pierwszego tokena i wyczyszczenie listy znacza to samo.
  int offset(0);
  for (auto &f : lRetVal) {
    std::stringstream s;
    s << sName1;  // generateStreamName( sName2, sName1, cmd )
    s << "[";
    s << offset++;
    s << "]";
    f.lProgram.clear();
    f.lProgram.emplace_back(PUSH_ID2, std::make_pair(s.str(), 0));
  }
  schemaOut = std::move(lRetVal);
  return "OK";
}

/// Wymiary rekordu WYJSCIOWEGO jednego wezla (A2 M11): dlugosc kazdego pola, rozmiar rekordu i -
/// gdy `planElements` nie jest nullptr - narastajaca suma elementow plaskich planu.
///
/// Liczy z lSchema w int64, bez rdb::Descriptor: budowa deskryptora (offsety w int, mapowanie 12 B na
/// element) i payloadu jest wlasnie tym, przed czym kontrola ma zdazyc. Dlatego wezel sprawdza sie,
/// ZANIM ktorykolwiek konsument zbuduje z niego deskryptor.
std::string compiler::checkRecordShape(const query &q, std::int64_t *planElements) const {
  std::int64_t bytes{0};
  std::int64_t elements{0};
  for (const auto &f : q.lSchema) {
    const rdb::rField &fld = f.field_;
    // Iloczyn dwoch int miesci sie w int64. Dlugosc w rozumieniu `TYP[N]` i `STRING[N]` z .desc:
    // napis to jeden element o dlugosci rlen * rarray (jedno z nich jest 1), liczba - rarray elementow.
    const std::int64_t fieldBytes = std::int64_t{fld.rlen} * fld.rarray;
    const std::int64_t length     = (fld.rtype == rdb::STRING) ? fieldBytes : fld.rarray;
    if (length > rdb::limits::kMaxFieldLength)
      return std::format("Stream '{}' field '{}' has length {}; the limit is {}", q.id, fld.rname, length,
                         rdb::limits::kMaxFieldLength);
    if (__builtin_add_overflow(bytes, fieldBytes, &bytes)) bytes = std::numeric_limits<std::int64_t>::max();
    elements += rdb::flatElementCount(fld);
  }
  if (bytes > rdb::limits::kMaxRecordBytes)
    return std::format("Stream '{}' needs a record of {} bytes; the limit is {}", q.id, bytes, rdb::limits::kMaxRecordBytes);
  if (planElements == nullptr) return {"OK"};
  *planElements += elements;
  if (*planElements > rdb::limits::kMaxPlanElements)
    // Wezel, na ktorym suma przekracza granice, zalezy od porzadku topologicznego - nie musi byc
    // najwiekszy, stad "reached at", a nie "caused by".
    return std::format("Plan needs {} record elements; the limit is {} (reached at stream '{}')", *planElements,
                       rdb::limits::kMaxPlanElements, q.id);
  return {"OK"};
}

namespace {
/// Czy strumienie planu czytaja sie nawzajem. Wynik nie zalezy od kolejnosci wezlow w planie.
bool hasCircularDependency(qTree &plan) {
  std::set<std::string> resolved;
  size_t before{0};
  do {
    before = resolved.size();
    for (auto &q : plan)
      if (std::ranges::all_of(q.getDepStream(), [&resolved](const auto &source) { return resolved.contains(source); }))
        resolved.insert(q.id);
  } while (resolved.size() != before);
  return std::ranges::any_of(plan, [&resolved](const query &q) { return !resolved.contains(q.id); });
}

/// Zapytanie uzytkownika, z ktorego FROM pochodzi wezel: substrat ma nazwe nadana przez kompilator, a odmowa ma wskazac
/// zapytanie, ktore trzeba poprawic. Wolac dla planu bez petli, bo tylko w nim droga do konsumenta sie konczy.
std::string userQueryOf(qTree &plan, const query &node) {
  const query *current = &node;
  while (current->isSubstrat) {
    const auto consumer = std::ranges::find_if(
        plan, [current](query &candidate) { return std::ranges::contains(candidate.getDepStream(), current->id); });
    if (consumer == plan.end()) break;
    current = &*consumer;
  }
  return current->id;
}
}  // namespace

/// Rekord WEJSCIOWY wezla (query::descriptorFrom), ktory streamInstance alokuje obok wyjsciowego.
///
/// Bywa wiekszy od wyjscia: `SELECT txt[0] STREAM w FROM txt@(1,65536)` nad `STRING[65536]` ma jedno
/// pole wyjscia i 4 GiB wejscia (A2 M11). Wolane PRZED kazdym descriptorFrom() w przebiegach, ktore go
/// buduja, bo juz sam deskryptor takiego rekordu przepelnia int w offsetach.
///
/// Wejscie przerasta sprawdzone juz zrodla tylko przy trzech operatorach: oknie AGSE (|window| slotow
/// NAJSZERSZEGO elementu zrodla), sumie strumieni (oba rekordy) i przeplocie (na kazdej pozycji
/// dluzszy z dwoch elementow, wiec skladniki o ukladach lustrzanych daja rekord wiekszy od kazdego
/// z nich). Pozostale czytaja rekord zrodla bez zmian albo jeden slot reduktora.
/// Zrodla nieznanego nie oceniamy: nazwe raportuje dalszy przebieg, tak jak dotad.
///
/// Tu tez zapada odmowa przeplotu skladowych o roznej liczbie pol: descriptorFrom() ma ja za niezmiennik i konczy
/// proces, wiec do #754 zapytanie z jawna lista pol zatrzymywalo dzialajacy serwer.
std::string compiler::checkInputRecord(query &q) {
  if (q.isDeclaration() || q.isCompilerDirective()) return {"OK"};
  auto [arg1, arg2, cmd]{GetArgs(q.lProgram)};
  std::int64_t bytes{0};
  switch (cmd.getCommandID()) {
    case STREAM_AGSE: {
      if (!coreInstance.exists(arg1)) return {"OK"};
      const int window         = std::get<std::pair<int, int>>(cmd.getVT()).second;
      const auto widestElement = coreInstance.getQuery(arg1).descriptorStorage().widestFieldType().second;
      bytes                    = std::int64_t{std::abs(window)} * widestElement;
    } break;
    case STREAM_ADD:
      if (!coreInstance.exists(arg1) || !coreInstance.exists(arg2)) return {"OK"};
      bytes = static_cast<std::int64_t>(coreInstance.getQuery(arg1).descriptorStorage().getSizeInBytes()) +
              static_cast<std::int64_t>(coreInstance.getQuery(arg2).descriptorStorage().getSizeInBytes());
      break;
    case STREAM_HASH: {
      if (!coreInstance.exists(arg1) || !coreInstance.exists(arg2)) return {"OK"};
      const auto lhs = coreInstance.getQuery(arg1).descriptorStorage();
      const auto rhs = coreInstance.getQuery(arg2).descriptorStorage();
      if (lhs.flatElementCount() != rhs.flatElementCount()) {
        // W petli skladowa moze miec jeszcze nierozwiniete `*`, wiec jej liczba pol nic nie znaczy.
        if (hasCircularDependency(coreInstance)) return {"Circular dependency in stream definitions"};
        return std::format(
            "Stream '{}' interleaves (#) '{}' with {} field(s) and '{}' with {}; both sides of # must have the same number of "
            "fields (every array element counts as one).",
            userQueryOf(coreInstance, q), arg1, lhs.flatElementCount(), arg2, rhs.flatElementCount());
      }
      // Deskryptor mozna tu zbudowac: kazdy skladnik jest juz sprawdzony, wiec slotow jest tyle, ile
      // elementow plaskich ma kazdy z nich, a rekord ma najwyzej sume obu - 2 MiB.
      rdb::Descriptor slots;
      slots.composeHashDescriptorFrom(q.id, lhs, rhs);
      bytes = static_cast<std::int64_t>(slots.getSizeInBytes());
    } break;
    default:
      return {"OK"};
  }
  if (bytes > rdb::limits::kMaxRecordBytes)
    return std::format("Stream '{}' reads an input record of {} bytes; the limit is {}", q.id, bytes,
                       rdb::limits::kMaxRecordBytes);
  return {"OK"};
}

namespace {
/// Nazwa `X` z listy `SELECT X.*`; pusta dla samego `*` i dla kazdego innego tokenu.
std::string scannedStream(const token &t) {
  if (t.getCommandID() != PUSH_TSCAN) return {};
  const std::string text(t.getStr_());
  return text.ends_with(".*") ? text.substr(0, text.size() - 2) : std::string{};
}
}  // namespace

// goal of this procedure is setup of all possible fields name and unroll *
// unfortunately algorithm if broken - because does not search backward but next
// by next and some * can be process which have arguments appear as two asterisk
// In such case unroll does not appear and algorithm gets shitin-shitout
std::string compiler::expandSchemaWildcards() {
  // Numeracja wydania 0.1.18, wspolna dla calego planu. Nazw juz nie nadaje: zostaje w field::legacyName
  // do porownania w checkFieldNames() (#738).
  int legacyNumber = 0;
  // Suma elementow plaskich wezlow juz rozwinietych. Wezly ida w porzadku topologicznym, wiec kazdy
  // producent jest sprawdzony, zanim konsument zbuduje z niego deskryptor albo skopiuje schemat.
  std::int64_t planElements{0};
  coreInstance.topologicalSort();
  for (auto &q : coreInstance) {
    // PRZED rozwinieciem: [_] siega po descriptorFrom() tego wezla (sourceBlocksInFrom).
    if (const std::string input = checkInputRecord(q); input != "OK") return input;
    // Rozwiniecie nizej zdejmuje token `X.*` razem z nazwa, wiec trzeba ja odczytac wczesniej.
    // Pole deklaracji nie ma programu.
    std::string scanned;
    if (!q.lProgram.empty() && !q.lSchema.empty()) scanned = scannedStream(q.lSchema.front().getFirstFieldToken());
    for (auto &t : q.lProgram) {
      if (q.lProgram.size() >= 4) {
        return internalCompilerError(
            fmt::format("compiler::expandSchemaWildcards: program not optimized - {} tokens for "
                        "query '{}', expected < 4",
                        q.lProgram.size(), q.id));
      }
      // fail of above check means that all streams are
      // after optimization already
      std::vector<std::list<field>::iterator> eraseList;
      auto it = q.lSchema.begin();
      for (auto &f : q.lSchema) {
        if (f.getFirstFieldToken().getCommandID() == PUSH_TSCAN) {
          // found! - and now unroll
          if (q.lProgram.size() == 1) {
            // we assure that on and only token is push_stream
            if ((*q.lProgram.begin()).getCommandID() != PUSH_STREAM) {
              return internalCompilerError(
                  fmt::format("compiler::expandSchemaWildcards: first token must be PUSH_STREAM for "
                              "single-token program, got cmd={} for query '{}'",
                              (*q.lProgram.begin()).getStrCommandID(), q.id));
            }
            auto nameOfscanningTable = (*q.lProgram.begin()).getStr_();
            // Strumien czytajacy SIEBIE odrzucamy TUTAJ, przed rozwinieciem schematu.
            //
            // Petla ponizej idzie po `getQuery(zrodlo).lSchema`, a dopisuje do `q.lSchema`.
            // Przy samoodwolaniu obie nazwy wskazuja TE SAMA liste, a `std::list` nie
            // uniewaznia iteratorow przy dopisaniu - petla widzi wiec wlasne dopiski i nie
            // ma konca. Objawem bylo `xretractor -c`, ktore nie wracalo w 120 s i roslo
            // w pamieci do wyczerpania; pod `ulimit -v` konczylo sie `std::bad_alloc`.
            //
            // Cyklu NIE zostawiamy detektorowi w resolveStreamIntervals(), bo ten przebieg
            // stoi PO tym miejscu i nie zostaje osiagniety. Detektor lapie za to kazdy inny
            // ksztalt samoodwolania (`x>1`, `x-2`, `x&2`, `x%2`, `x#x`, `x+x`, `x@(1,2)`,
            // `x.sumc` - zmierzone), bo tam program ma wiecej niz jeden token i ta galaz
            // sie nie wykonuje. Dlatego bramka jest tutaj, a nie przed przebiegiem: szerzej
            // nie ma czego domykac.
            if (nameOfscanningTable == q.id) {
              return "Stream '" + q.id + "' reads itself in its FROM clause; a stream cannot be its own producer";
            }
            // Remove of TSCAN
            eraseList.push_back(it);
            // q.lSchema =  getQuery(t.getStr()).lSchema;
            // copy list of fields from one to another
            //
            // Pętla idzie po SLOTACH PŁASKICH źródła, nie po jego wpisach schematu - indeks
            // w PUSH_ID jest indeksem płaskim (patrz flattenArrayFields() i sourceFieldAt()).
            // Licząc wpisy, `SELECT * FROM x` nad `INTEGER[24]` dawało JEDNO pole zamiast
            // dwudziestu czterech i po cichu gubiło 23 wartości z rekordu.
            //
            // Ksztalt slotu bierze sie z PRODUCENTA, a nie z wpisu `INTEGER` na sztywno.
            // Do 2026-09-11 stalo tu `rField(name, 4, 1, rdb::INTEGER)`, wiec `SELECT *`
            // nad `DOUBLE` dawalo w artefakcie `INTEGER` - a razem z nim przesuniete
            // offsety kolejnych pol rekordu (8 B kontra 4 B). To jest ta sama kopia pola,
            // ktora ponizej liczy inferFieldShapes(); zapisana juz tutaj, zeby przebiegi
            // stojace pomiedzy (rozwiazanie interwalow, deduplikacja substratow,
            // rozwiazanie odwolan) nie czytaly ksztaltu, ktory jest po prostu nieprawdziwy.
            //
            // Wpis wieloslotowy wchodzi do kopii SLOTEM: zostaje typ i dlugosc, a krotnosc
            // spada do jednego - ta sama regula co we flattenArrayFields(). `STRING[N]` jest
            // jednym slotem i zachowuje `rarray = N`.
            //
            // Numer w nazwie to ta sama pozycja plaska, liczona od zera w kazdym zapytaniu. Do 0.1.18
            // bral sie z licznika wspolnego dla planu, wiec niezwiazane zapytanie przesuwalo nazwy
            // i `SELECT src_1 FROM z` czytalo po cichu inna kolumne `z` (#738).
            int filedPosition = 0;
            for (const auto &s : coreInstance.getQuery(t.getStr_()).lSchema) {
              const int slots = rdb::flatElementCount(s.field_);
              const int arity = (slots == 1) ? s.field_.rarray : 1;
              for (int slot = 0; slot < slots; ++slot) {
                const std::string name       = nameOfscanningTable + "_" + std::to_string(filedPosition);
                const std::string legacyName = nameOfscanningTable + "_" + std::to_string(legacyNumber++);
                auto &added                  = q.lSchema.emplace_back(rdb::rField(name, s.field_.rlen, arity, s.field_.rtype),
                                                                      token(PUSH_ID, std::make_pair(nameOfscanningTable, filedPosition++)));
                if (legacyName != name) added.legacyName = legacyName;
              }
            }
            break;
          }
          if (q.lProgram.size() == 3 || q.lProgram.size() == 2) {
            auto [sName1, sName2, cmd]{GetArgs(q.lProgram)};
            std::list<field> schema;
            if (auto status = buildOutputSchema(sName1, sName2, cmd, schema); status != "OK") return status;
            q.lSchema = std::move(schema);
            break;
          }
        }
        ++it;
      }
      for (auto eraseIt : eraseList)
        q.lSchema.erase(eraseIt);
    }
    if (!scanned.empty())
      if (const std::string status = keepFieldsOfStream(q, scanned); status != "OK") return status;
    // Rozwinięcie [_] musi się dziać TUTAJ, w tej samej pętli topologicznej, zaraz po
    // rozwinięciu `*` dla tego zapytania - nie w osobnym, późniejszym przebiegu.
    // buildOutputSchema() materializuje schemat węzła pochodnego kopiując listy pól
    // operandów, więc konsument złączenia zobaczyłby strumień z nierozwiniętym [_]
    // jako jednopolowy i schemat rozjechałby się z układem rekordu.
    std::string resultIdx{expandIndexWildcards(q)};
    if (resultIdx != "OK") return resultIdx;

    // A2 M11: wymiary wezla PO rozwinieciu `*` i [_], ktore skopiowaly lub zlozyly schemat.
    if (const std::string shape = checkRecordShape(q, &planElements); shape != "OK") return shape;
  }
  coreInstance.sort();
  return {"OK"};
}

namespace {
/// Odmowa odwolania `text` do strumienia `stream`, ktorego nie ma w planie. Rodzina generatora ma osobny tekst, bo jej
/// nazwa stoi w planie uzytkownika, a strumieniami sa tylko instancje.
std::string missingStreamRefusal(qTree &plan, const std::string &id, const std::string &text, const std::string &stream) {
  if (const std::string instance = query::instanceName(stream, 0); plan.exists(instance))
    return std::format(
        "Stream '{}' refers to '{}', but '{}' is a stream generator family, not a stream. Use the name of one "
        "instance, for example '{}'.",
        id, text, stream, instance);
  return std::format("Stream '{}' refers to '{}', but there is no stream '{}'", id, text, stream);
}
}  // namespace

namespace {
/// Odmowa odwolania `text`, gdy pola strumienia `stream` nie tworza bloku w rekordzie FROM (fromBlock::width).
std::string noContiguousBlockRefusal(const std::string &id, const std::string &text, const std::string &stream) {
  return std::format(
      "Stream '{}' uses '{}', but '{}' contributes no contiguous block of fields to its FROM "
      "clause. Refer to a stream that stands in FROM, or give the sub-expression a query of its own.",
      id, text, stream);
}
}  // namespace

/* If in query plan is PUSH_IDX it means that we need to duplicate [_] */
/// Wywoływane per zapytanie z pętli topologicznej expandSchemaWildcards(). Samo przestawienie
/// kolejności przebiegów by nie wystarczyło: źródłem [_] bywa `SELECT *`, a źródłem `*` bywa
/// strumień z [_], więc zależność idzie w obie strony i rozstrzyga ją dopiero porządek
/// topologiczny. Na tym etapie PUSH_IDX niesie jeszcze tekst `strumien[_]` prosto z parsera,
/// nie parę - stąd regex i normalizacja tokenu na miejscu. descriptorStorage() liczy się
/// wyłącznie z lSchema, więc szerokość źródła jest tu już dostępna.
std::string compiler::expandIndexWildcards(query &q) {
  std::list<field> expanded;
  bool anyWildcard(false);
  std::map<std::string, fromBlock> blocks;

  for (auto &f : q.lSchema) {              // for each field in query
    std::vector<std::string> usedSchemaX;  //
    for (auto &t : f.lProgram) {           // for each token in query field
      if (t.getCommandID() != PUSH_IDX) continue;
      boost::cmatch what;
      const std::string text(t.getStr_());
      if (!regex_search(text.c_str(), what, xprFieldIdX)) return {"No mach on type conversion IDX"};
      if (what.size() != 2) return internalCompilerError("compiler: PUSH_IDX regex match has unexpected capture count");
      const std::string schema(what[1]);
      t = token(PUSH_IDX, std::make_pair(schema, 0));  // .second arg is always 0
      usedSchemaX.push_back(schema);
    }

    // Pozycja bez dzikiego indeksu przechodzi nietknieta i NA SWOJE MIEJSCE. Do 2026-08-31
    // ta petla po napotkaniu `[_]` zastepowala CALA liste pol rozwinieciem pierwszego z nich
    // i konczyla sie `break`, wiec `x[_]` obok czegokolwiek innego bylo obslugiwane przez
    // asercje `lSchema.size() != 1`, czyli przerwaniem procesu. Wyrazenie takie jest zwyklym
    // RQL-em (`SELECT to_integer(sredniej[_]), zrodlo.h1 ...`), a nie stanem nieosiagalnym.
    if (usedSchemaX.empty()) {
      expanded.push_back(f);
      continue;
    }
    anyWildcard = true;

    if (blocks.empty()) blocks = sourceBlocksInFrom(q);
    int minSizeFlat{std::numeric_limits<int>::max()};
    for (const auto &schema : usedSchemaX) {
      const auto block               = blocks.find(schema);
      const std::optional<int> width = block != blocks.end() ? block->second.width : std::nullopt;
      if (!width) {
        SPDLOG_ERROR("Wildcard index '{}[_]' in stream '{}' does not resolve against its FROM clause", schema, q.id);
        return noContiguousBlockRefusal(q.id, schema + "[_]", schema);
      }
      minSizeFlat = std::min(minSizeFlat, *width);
    }

    if (minSizeFlat == std::numeric_limits<int>::max()) {
      return internalCompilerError(fmt::format("compiler::expandIndexWildcards: flat size not resolved for query '{}'", q.id));
    }
    if (minSizeFlat <= 0) {
      // Zrodlo bez pol to zlamany niezmiennik, a nie blad planu: deklaracja ma co najmniej jedno
      // pole, lista SELECT nie jest pusta, a okno `@(k,0)` - dawniej jedyna droga do pustego
      // deskryptora - parser odrzuca od #308/#440 (`|window| >= 1`, takze `-0` i stala LET).
      // Straz zostaje, bo bez niej petla nizej rozwinelaby `[_]` po cichu do zera pol (#647).
      return internalCompilerError(
          fmt::format("compiler::expandIndexWildcards: '[_]' source of query '{}' has no fields", q.id));
    }

    for (int i = 0; i < minSizeFlat; i++) {
      std::list<token> lTempProgram;
      for (auto &t : f.lProgram) {
        if (t.getCommandID() == PUSH_IDX)
          lTempProgram.emplace_back(PUSH_ID, std::make_pair(t.getStr_(), i));
        else
          lTempProgram.emplace_back(t.getCommandID(), t.getVT());
      }
      // Krotnosc spada do jednego - ta sama regula co we flattenArrayFields(). `STRING[N]` jest
      // jednym slotem i zachowuje `rarray = N`; do 2026-09-27 dostawal tu 1, czyli napis 1 B, a
      // pelna dlugosc przywracal dopiero inferFieldShapes().
      expanded.emplace_back(rdb::rField("",             // nazwa po przenumerowaniu, nizej
                                        f.field_.rlen,  //
                                        (rdb::flatElementCount(f.field_) == 1) ? f.field_.rarray : 1,  // (expanded)
                                        f.field_.rtype),                                               //
                            lTempProgram);
    }
  }

  if (!anyWildcard) return {"OK"};

  // Przenumerowanie CALEJ listy, bo rozwiniecie przesuwa pozycje pol stojacych za nim.
  // Konwencja jest ta sama, ktora nadaje nazwy parser (RQLParser::exitSelect: `_N` z
  // przedrostkiem nazwy strumienia), wiec dla listy jednopozycyjnej - jedynej, ktora ten
  // przebieg obslugiwal do 2026-08-31 - nazwy wychodza identyczne jak dawniej i zaden
  // istniejacy `.desc` sie nie zmienia.
  int position(0);
  for (auto &f : expanded)
    f.field_.rname = q.id + "_" + lexical_cast<std::string>(position++);
  q.lSchema = std::move(expanded);

  return {"OK"};
}

/// Błędy odwołań idą kanałem `Check result:`, a nie wyjątkiem.
///
/// Do 2026-08-31 ta funkcja rzucała `std::logic_error` / `std::out_of_range` na każdą nieznaną
/// nazwę pola. Kanał był przez to niespójny: `-c` raportowało jedne błędy planu komunikatem
/// kompilatora, a inne wywróceniem procesu z tekstem wyjątku - mimo że jedne i drugie są
/// zwyczajną pomyłką w zapisie zapytania, a nie awarią silnika. FatalError zostaje tam, gdzie
/// był: sygnalizuje niezgodność gramatyki z kompilatorem, czyli błąd WEWNĘTRZNY.
///
/// `ruleName` pusty - program pola; niepusty - warunek tej reguly.
std::string compiler::resolveTokenReferences(std::list<token> &lProgram, query &q, const std::string &ruleName) {
  for (auto &t : lProgram) {  // for each token in query field
    const command_id cmd(t.getCommandID());
    const std::string text(t.getStr_());
    boost::cmatch what;
    std::string arrayError;
    switch (cmd) {
      case PUSH_ID1:
        if (regex_search(text.c_str(), what, xprFieldId1)) {
          if (what.size() != 3) return internalCompilerError("compiler: PUSH_ID1 regex match has unexpected capture count");
          const std::string schema(what[1]);
          const std::string field(what[2]);
          // Do #758 nazwa spoza planu zostawala tu bez bledu, a proces konczyl sie dopiero przy pierwszym rekordzie -
          // takze serwer, ktory przyjal takie zapytanie ad hoc.
          if (!coreInstance.exists(schema)) return missingStreamRefusal(coreInstance, q.id, text, schema);
          // aim of this procedure is found schema, next field in schema
          // and then insert
          for (auto &q1 : coreInstance) {
            if (q1.id == schema) {
              const auto flatIndex = singleFieldSlot(q1, field, schema, arrayError);
              if (!arrayError.empty()) return "Stream '" + q.id + "': " + arrayError;
              if (!flatIndex.has_value())
                return std::format("Stream '{}' refers to '{}', but stream '{}' has no field '{}'", q.id, text, schema, field);
              t = token(PUSH_ID, std::make_pair(schema, *flatIndex));
              break;
            }
          }
        } else
          return "Stream '" + q.id + "' has a malformed field reference '" + text + "'";
        break;
      case PUSH_ID2:
        if (regex_search(text.c_str(), what, xprFieldId2)) {
          if (what.size() != 3) return internalCompilerError("compiler: PUSH_ID2 regex match has unexpected capture count");
          const std::string name(what[1]);
          const auto parsedOffset = parseIndex(what[2]);
          if (!parsedOffset) return "Stream '" + q.id + "' has a malformed field reference '" + text + "'";
          const int offset1 = *parsedOffset;

          // `strumien[k]` - pozycja PŁASKA w rekordzie źródła. W tej postaci buildOutputSchema()
          // wystawia też schematy substratów i rozwinięcie `SELECT *`.
          //
          // W warunku reguły własna nazwa znaczy rekord WYJŚCIOWY, na którym liczy ewaluator. Obcej nazwy w regule nie
          // ograniczamy, bo odrzuca ją resolveFieldReferences(). Na liście pól granicę sprawdza checkInputSlot().
          if (coreInstance.exists(name)) {
            if (!ruleName.empty() && name == q.id) {
              const int width = q.descriptorStorage().flatElementCount();
              if (offset1 >= width)
                return std::format(
                    "Stream '{}': rule '{}' reads the record of '{}', which has {} element(s), so '{}' is out of range", q.id,
                    ruleName, q.id, width, text);
            }
            t = token(PUSH_ID, std::make_pair(name, offset1));
            break;
          }

          // `pole[k]` - ELEMENT pola tablicowego ze schematu z FROM. Nazwa tablicy nie jest
          // nazwą pola, więc dopiero ten zapis wskazuje wartość.
          //
          // Do 2026-08-31 tej gałęzi nie było: nieznana nazwa szła dalej jako nazwa strumienia,
          // a localizeFieldOffsets() zamieniało ją po cichu na offset 0 bufora wejściowego.
          // `a[1]` trafiało wtedy we właściwy element wyłącznie wtedy, gdy `a` było pierwszym
          // polem jedynego strumienia z FROM; przy dwóch źródłach czytało cudzą wartość, a przy
          // indeksie spoza tablicy - sąsiednie pole. Nikt tego nie zgłaszał.
          auto [schema1, schema2, cmdFrom]{GetArgs(q.lProgram)};
          bool bFieldFound(false);
          for (const auto &schema : {schema1, schema2}) {
            if (bFieldFound || schema.empty() || !coreInstance.exists(schema)) continue;
            const auto entry = namedEntrySlots(coreInstance.getQuery(schema), name);
            if (!entry.has_value()) continue;
            const auto [firstSlot, slots] = *entry;
            if (offset1 < 0 || offset1 >= slots)
              return std::format("Stream '{}': field '{}' of stream '{}' has {} element(s), so '{}' is out of range", q.id, name,
                                 schema, slots, text);
            t = token(PUSH_ID, std::make_pair(schema, firstSlot + offset1));
            namedSourceRefs_[q.id].insert(schema);
            bFieldFound = true;
          }
          // Rodzina generatora po expandStreamGenerators() nie istnieje juz pod wlasna nazwa -
          // sa tylko jej instancje `nazwa$0`, `nazwa$1`, ... Zapis `nazwa[k]` na LISCIE POL
          // znaczy „slot k strumienia nazwa", tak samo jak wszedzie indziej w tym jezyku, wiec
          // instancji nie wskazuje i wskazywac nie moze; instancje wskazuje `nazwa[k]` wylacznie
          // w klauzuli FROM, gdzie `[]` jest indeksem rodziny, a nie pola. Rozne znaczenie tego
          // samego nawiasu w dwoch miejscach jest wlasnoscia jezyka, ale komunikat „nie ma
          // takiego strumienia" o strumieniu, ktory autor przed chwila zadeklarowal, nie mowil
          // o tym nic. Nazwa fizyczna jest zwyklym ID (lekser dopuszcza `$`), wiec droga do pola
          // instancji istnieje i wystarczy ja podac.
          if (!bFieldFound && coreInstance.exists(query::instanceName(name, 0)))
            return std::format(
                "Stream '{}' refers to '{}', but '{}' is a stream generator family, not a stream. "
                "'{}[i]' names an instance only in a FROM clause. In a SELECT list use the instance's own "
                "name, for example '{}[0]'.",
                q.id, text, name, name, query::instanceName(name, 0));
          if (!bFieldFound)
            return std::format("Stream '{}' refers to '{}', but there is no stream or field '{}'", q.id, text, name);
        } else {
          return "Stream '" + q.id + "' has a malformed field reference '" + text + "'";
        }
        break;
      case PUSH_ID3:
        if (regex_search(text.c_str(), what, xprFieldId3)) {
          if (what.size() != 2) return internalCompilerError("compiler: PUSH_ID3 regex match has unexpected capture count");
          const std::string field(what[1]);
          query *pQ1(nullptr);
          query *pQ2(nullptr);
          auto [schema1, schema2, cmdFrom]{GetArgs(q.lProgram)};
          pQ1 = &coreInstance.getQuery(schema1);
          if (q.lProgram.size() == 3) pQ2 = &coreInstance.getQuery(schema2);
          bool bFieldFound(false);
          if (pQ1 != nullptr) {
            const auto flatIndex = singleFieldSlot(*pQ1, field, schema1, arrayError);
            if (!arrayError.empty()) return "Stream '" + q.id + "': " + arrayError;
            if (flatIndex.has_value()) {
              t = token(PUSH_ID, std::make_pair(schema1, *flatIndex));
              // Goła nazwa pola też wskazuje składową - `v-w` nad `A#B` znosi tożsamość
              // dokładnie tak jak `A[0]-B[0]`. PUSH_ID3 wystawia wyłącznie parser, więc
              // zapis tutaj nie łapie tokenów kompilatora; migawka wejściowa nie da rady,
              // bo nazwa strumienia powstaje dopiero z tego wyszukiwania.
              namedSourceRefs_[q.id].insert(schema1);
              bFieldFound = true;
            }
          }
          if (pQ2 != nullptr && !bFieldFound) {
            const auto flatIndex = singleFieldSlot(*pQ2, field, schema2, arrayError);
            if (!arrayError.empty()) return "Stream '" + q.id + "': " + arrayError;
            if (flatIndex.has_value()) {
              t = token(PUSH_ID, std::make_pair(schema2, *flatIndex));
              namedSourceRefs_[q.id].insert(schema2);
              bFieldFound = true;
            }
          }
          if (!bFieldFound) return "Stream '" + q.id + "' has no field '" + field + "' in the schema of its FROM clause";
        } else
          return "Stream '" + q.id + "' has a malformed field reference '" + text + "'";
        break;
      default:
        break;
    }
    // Kazdy z czterech zapisow - `X[k]`, `X.pole`, `pole`, `pole[k]` - jest tu juz para (strumien, slot).
    if (ruleName.empty() && (cmd == PUSH_ID1 || cmd == PUSH_ID2 || cmd == PUSH_ID3)) {
      const auto [stream, slot] = std::get<std::pair<std::string, int>>(t.getVT());
      if (std::string status = checkInputSlot(q, stream, slot, text); status != "OK") return status;
    }
  }
  return {"OK"};
}

namespace {
/// Odmowa odwolania do strumienia spoza FROM: gola pozycja listy pol i argument okna (#757) maja jeden tekst.
std::string outsideFromRefusal(const std::string &id, const std::string &stream) {
  return std::format(
      "Stream '{}' refers to '{}', which is not in its FROM clause. A field list reads only the streams "
      "named in FROM: refer to the field by its position in the record of a stream in FROM, or move the "
      "reference to a query whose FROM names '{}'.",
      id, stream, stream);
}
}  // namespace

/// Czy odwolanie `text` z listy pol zapytania `q`, rozwiazane do slotu `slot` strumienia `stream`, czyta w rekordzie FROM
/// pole tego strumienia.
///
/// Granica NIE jest wlasna szerokosc strumienia: schemat okna `core@(1,3)` wystawia `core[2]` nad jednopolowym `core`, a
/// przy `FROM SUMC(acc)` zostaje jeden slot, choc `acc` ma ich piec. Jest nia liczba slotow, ktore odwolanie moze przeczytac:
/// dla obcego strumienia jego blok w FROM, a dla wlasnej nazwy caly rekord FROM, bo localizeFieldOffsets() jej nie przesuwa.
///
/// W instancji generatora `ten[$]` jest tu juz zwyklym `ten[2]`, wiec komunikat jest taki jak dla zapisu recznego.
///
/// Do #764 granice mial tylko zapis `X[k]`, a pola zmieszane oknem albo reduktorem nie mialy jej wcale: odwolanie czytalo
/// cudze pole albo konczylo proces przy pierwszym rekordzie, takze serwer po `xqry -a`.
///
/// Strumien spoza FROM dostaje odmowe tutaj, PRZED przebiegami za RDB_OPT_*. shareEquivalentSelectComputations() przenosi
/// rowne listy pol do wspolnego strumienia, wiec pomylka z dwoch zapytan wracala jako blad wewnetrzny, a w drugim z nich
/// znikala, gdy pierwsze mialo te nazwe w FROM (#765).
std::string compiler::checkInputSlot(query &q, const std::string &stream, int slot, const std::string &text) {
  if (stream == q.id) {
    auto memo = fromWidthMemo_.find(q.id);
    if (memo == fromWidthMemo_.end())
      memo = fromWidthMemo_.emplace(q.id, q.descriptorFrom(coreInstance).flatElementCount()).first;
    if (slot < memo->second) return {"OK"};
    return std::format("Stream '{}': the FROM record of '{}' has {} element(s), so '{}' is out of range", q.id, q.id,
                       memo->second, text);
  }
  auto memo = fromBlocksMemo_.find(q.id);
  if (memo == fromBlocksMemo_.end()) memo = fromBlocksMemo_.emplace(q.id, sourceBlocksInFrom(q)).first;
  const auto block = memo->second.find(stream);
  if (block == memo->second.end()) {
    // Nazwa, ktorej uzytkownik nie napisal, to blad kompilatora: zglasza go localizeFieldOffsets().
    const auto refs = namedSourceRefs_.find(q.id);
    if (refs == namedSourceRefs_.end() || !refs->second.contains(stream)) return {"OK"};
    return outsideFromRefusal(q.id, stream);
  }
  const auto &[offset, width, viaInterleave] = block->second;
  if (!width) {
    if (viaInterleave) return {"OK"};  // odmawia checkInterleaveReferences()
    return noContiguousBlockRefusal(q.id, text, stream);
  }
  if (slot < *width) return {"OK"};
  return std::format("Stream '{}': stream '{}' has {} element(s) in its FROM clause, so '{}' is out of range", q.id, stream,
                     *width, text);
}

/* Purpose of this function is to translate all references to fields
to form schema_name[postion, time_offset]
Command method of presentation aims simple data processing
Aim of this procedure is change all of push_idXXX to push_id
note that push_id is closest to push_id4
push_idXXX is searched in all stream program after reduction */
std::string compiler::resolveFieldReferences() {
  // Pamiec wazna wylacznie w tym przebiegu - patrz fromWidthMemo_. Poza nim nikt jej nie czyta.
  fromWidthMemo_.clear();
  fromBlocksMemo_.clear();
  for (auto &q : coreInstance) {  // for each query
    if (q.isReductionRequired()) {
      return internalCompilerError(
          fmt::format("compiler: query '{}' requires reduction at this stage - pipeline invariant violated", q.id));
    }
    for (auto &f : q.lSchema) {  // for each field in query
      std::string result{resolveTokenReferences(f.lProgram, q, "")};
      if (result != "OK") return result;
    }  // end for each field in query
    for (auto &r : q.lRules) {  // for each rule in query
      std::string result{resolveTokenReferences(r.condition, q, r.name)};
      if (result != "OK") return result;
      // Prawa strona SET (#531) liczy sie na tym samym rekordzie co warunek i podlega tej samej regule.
      result = resolveTokenReferences(r.setValue, q, r.name);
      if (result != "OK") return result;
      // Warunek reguly ewaluator liczy na payloadzie WYJSCIOWYM tego strumienia
      // (streamInstance::constructRulesAndUpdate) i bierze z tokenu wylacznie indeks - nazwa
      // schematu jest tam ignorowana. Odwolanie do cudzego strumienia czytaloby wiec pod tym
      // indeksem wlasny rekord: cicho i zawsze zle, bo localizeFieldOffsets() warunkow regul
      // nie tyka i nazwa dotrwa do wykonania bez zmian. Jedyne poprawne odwolanie to wlasne.
      for (const auto *program : {&r.condition, &r.setValue})
        for (const auto &t : *program) {
          // `x[_]` i `$` rozwija sie tylko na liscie pol (expandIndexWildcards(), substituteOrdinal()). Do #758 z reguly
          // dochodzily do ewaluatora, ktory konczyl na nich proces.
          if (t.getCommandID() == PUSH_IDX)
            return std::format(
                "Stream '{}': rule '{}' uses '{}', but '[_]' expands only in a SELECT list. Refer to one element, for example "
                "'{}[0]'.",
                q.id, r.name, t.getStr_(), q.id);
          if (t.getCommandID() == PUSH_GENIDX)
            return std::format(
                "Stream '{}': rule '{}' uses '$', but '$' has a value only in the SELECT list and FROM clause of a stream "
                "generator.",
                q.id, r.name);
          if (t.getCommandID() != PUSH_ID) continue;
          const auto [schema, index] = std::get<std::pair<std::string, int>>(t.getVT());
          if (schema == q.id) continue;
          return std::format(
              "Stream '{}': rule '{}' refers to stream '{}', but a rule condition reads only the record of the stream "
              "it is attached to. Refer to it by its own name, for example '{}[{}]'.",
              q.id, r.name, schema, q.id, index);
        }
    }  // end for each rule in query
  }
  return {"OK"};
}

/// Odwolania po nazwie w jednym programie: listy SELECT (`ruleName` pusty) albo reguly (#738).
///
/// Trzy zapisy niosa nazwe pola: `pole`, `pole[k]` i `strumien.pole`. Dwa pierwsze szukaja jej we
/// wszystkich zrodlach z FROM, a resolveTokenReferences() bierze pierwsze trafienie - nazwa obecna w obu
/// zrodlach sumy wybieralaby wiec po cichu jedno z nich. W regule nazwa bez strumienia konczy sie tam
/// odmowa, wiec tutaj jej nie oceniamy.
std::string compiler::checkFieldNames(const std::list<token> &program, query &q, const std::string &ruleName) {
  for (const auto &t : program) {
    const std::string text(t.getStr_());
    boost::cmatch what;
    std::string name;
    int element = 0;
    std::vector<std::string> sources;
    if (t.getCommandID() == PUSH_ID1 && regex_search(text.c_str(), what, xprFieldId1)) {
      if (!coreInstance.exists(what[1])) continue;
      sources.emplace_back(what[1]);
      name = what[2];
    } else if (ruleName.empty() && t.getCommandID() == PUSH_ID2 && regex_search(text.c_str(), what, xprFieldId2)) {
      name = what[1];
      if (coreInstance.exists(name)) continue;  // `strumien[k]` nie niesie nazwy pola
      element = parseIndex(what[2]).value_or(0);
    } else if (ruleName.empty() && t.getCommandID() == PUSH_ID3 && regex_search(text.c_str(), what, xprFieldId3)) {
      name = what[1];
    } else {
      continue;
    }
    // Nazwa, ktorej szukalo 0.1.18. Zapisy `pole` i `strumien.pole` urywalo na pierwszym `$` (#758): `p$q` czytalo pole
    // `p`, a `cell$1.x` nie czytalo zadnego.
    std::string legacyName = name;
    if (t.getCommandID() != PUSH_ID2) legacyName = name.substr(0, name.find('$'));
    if (!sources.empty() && sources.front().contains('$')) legacyName.clear();
    if (sources.empty()) {
      const auto [source1, source2, cmd]{GetArgs(q.lProgram)};
      sources.push_back(source1);
      // Strumien dodany do siebie to jedno zrodlo: obie polowy rekordu sa rowne. Przeplot odrzuca
      // takie odwolanie w checkInterleaveReferences().
      if (cmd.getCommandID() == STREAM_ADD && source2 != source1) sources.push_back(source2);
    }

    std::vector<std::string> current;  // zapis przez indeks kazdego pola o tej nazwie
    std::string legacy;                // pole, ktore pod ta nazwa czytalo 0.1.18
    int base = 0;                      // poczatek zrodla w rekordzie FROM
    for (const auto &source : sources) {
      query &node        = coreInstance.getQuery(source);
      const auto indexed = [&](const std::optional<std::pair<int, int>> &entry) {
        if (!entry || element >= entry->second) return std::string{};
        // Nazwy substratu uzytkownik nie napisal: wskazujemy pozycje w rekordzie FROM pod nazwa zapytania.
        if (node.isSubstrat) return std::format("{}[{}]", q.id, base + entry->first + element);
        return std::format("{}[{}]", source, entry->first + element);
      };
      if (std::string found = indexed(namedEntrySlots(node, name)); !found.empty()) current.push_back(std::move(found));
      if (legacy.empty() && !legacyName.empty()) legacy = indexed(namedEntrySlots(node, legacyName, true));
      if (sources.size() > 1) base += node.descriptorStorage().flatElementCount();
    }

    if (current.size() > 1)
      return std::format("Stream '{}': field '{}' exists in both '{}' and '{}'; use '{}' or '{}'", q.id, name, sources[0],
                         sources[1], current[0], current[1]);
    if (legacy.empty()) continue;
    if (current.empty())
      return std::format("Stream '{}' refers to '{}', which names no field; release 0.1.18 read {} under this name", q.id, text,
                         legacy);
    if (current.front() == legacy) continue;
    std::string warning = std::format(
        "stream '{}'{}: '{}' reads {}; release 0.1.18 read {}; write the index to state which "
        "field is meant",
        q.id, ruleName.empty() ? "" : std::format(", rule '{}'", ruleName), text, current.front(), legacy);
    if (!std::ranges::contains(fieldNameWarnings_, warning)) fieldNameWarnings_.push_back(std::move(warning));
  }
  return {"OK"};
}

/// Kontrola odwolan po nazwie w calym planie. Stoi PRZED przebiegami za RDB_OPT_*: deduplikacja zastepuje
/// substrat strumieniem uzytkownika o tym samym programie, wiec dwa zrodla sumy bywaja po niej jednym
/// i odmowa zalezalaby od przelacznika.
std::string compiler::checkFieldNameReferences() {
  fieldNameWarnings_.clear();
  for (auto &q : coreInstance) {
    for (const auto &f : q.lSchema)
      if (std::string status = checkFieldNames(f.lProgram, q, ""); status != "OK") return status;
    for (const auto &r : q.lRules)
      for (const auto *program : {&r.condition, &r.setValue})
        if (std::string status = checkFieldNames(*program, q, r.name); status != "OK") return status;
  }
  return {"OK"};
}

/// Migawka odwołań, które NAPISAŁ użytkownik - `A[0]`, `A.pole`, `A[_]` i `A.*`.
///
/// Zdejmowana z planu prosto po parsowaniu, przed jakimkolwiek przebiegiem, bo później takiej
/// informacji już nie ma: buildOutputSchema() sam syntetyzuje PUSH_ID2 o tekście `lewy[offset]`
/// (rozwinięcie `SELECT *` i schematy substratów), więc typ tokenu przestaje odróżniać
/// użytkownika od kompilatora. Nazwy w migawce są stabilne: przemianowania planu
/// (retargetSchemaReferences) dotykają wyłącznie nazw substratów, nigdy strumieni z DECLARE.
void compiler::snapshotNamedSourceRefs() {
  namedSourceRefs_.clear();
  auto record = [this](const std::list<token> &program, const std::string &id) {
    for (const auto &t : program) {
      const std::string text(t.getStr_());
      boost::cmatch what;
      const boost::regex *pattern = nullptr;
      switch (t.getCommandID()) {
        case PUSH_ID1:
          pattern = &xprFieldId1;
          break;
        case PUSH_ID2:
          pattern = &xprFieldId2;
          break;
        case PUSH_IDX:
          pattern = &xprFieldIdX;
          break;
        case PUSH_TSCAN:
          if (std::string name = scannedStream(t); !name.empty()) namedSourceRefs_[id].insert(std::move(name));
          continue;
        default:
          continue;
      }
      if (regex_search(text.c_str(), what, *pattern)) namedSourceRefs_[id].insert(std::string(what[1]));
    }
  };
  for (const auto &q : coreInstance) {
    for (const auto &f : q.lSchema)
      record(f.lProgram, q.id);
    for (const auto &r : q.lRules) {
      record(r.condition, q.id);
      record(r.setValue, q.id);
    }
  }
}

namespace {
bool synthesizesOperandSchema(const query &q);
}  // namespace

/// Bloki strumieni, z ktorych czyta wezel `node`, gdy jego rekord zajmuje w rekordzie FROM blok `record`.
///
/// Nazwa moze pojawic sie w klauzuli FROM wiecej niz raz: `bar + MAX(bar)`, `src + src>1`,
/// `src@(1,5) + src@(2,3)`. Blok wyznacza wtedy PIERWSZE wystapienie, a kolejnosc jest na
/// kazdym wezle ta sama: najpierw jego bezposrednie operandy w kolejnosci zapisu, dopiero potem
/// ich poddrzewa. Dzieki temu operand stojacy wprost w FROM wskazuje zawsze wlasna pozycje -
/// na tym opiera sie `SELECT *`, ktore odwoluje sie do operandow po nazwie. Do 2026-09-18
/// wygrywalo wystapienie OSTATNIE (a operandy szczytu szly alfabetycznie): `bar + MAX(bar)`
/// czytalo `bar` spod reduktora i wywracalo proces na slocie spoza rekordu, a `src + src>1`
/// dawalo po cichu dwie kopie przesunietego strumienia.
///
/// Przezroczyste sa WYLACZNIE substraty kompilatora. Strumien nazwany przez uzytkownika jest lisciem: ma wlasny takt i
/// bufor, wiec jego zrodel nie widac w rekordzie czytanym przez zapytanie.
///
/// Operator jednoargumentowy oddaje swojemu zrodlu caly blok, a suma dzieli go miedzy skladniki. `reshaped` znaczy, ze nad
/// wezlem stoi okno albo reduktor: rekord sumy jest wtedy pociety na okna albo zwiniety, wiec pola skladnikow sa zmieszane,
/// takze gdy okno ma tyle samo pozycji co suma (#764). Skladowe przeplotu dziela jeden blok i jedna pozycje, a ich
/// tozsamosc nie wraca: nizej wszystko jest `viaInterleave`.
void compiler::collectSourceBlocks(const query &node, fromBlock record, bool reshaped,
                                   std::map<std::string, fromBlock> &result) {
  const auto uses = [&node](command_id id) {
    return std::ranges::any_of(node.lProgram, [id](const token &t) { return t.getCommandID() == id; });
  };
  const bool isSum = uses(STREAM_ADD);
  if (uses(STREAM_HASH)) record.viaInterleave = true;
  if (synthesizesOperandSchema(node)) reshaped = true;

  std::vector<std::pair<std::string, fromBlock>> operands;
  for (const auto &t : node.lProgram) {
    if (t.getCommandID() != PUSH_STREAM) continue;
    fromBlock block = record;
    if (isSum) {
      const int width = coreInstance.getQuery(t.getStr_()).descriptorStorage().flatElementCount();
      block.width     = (record.width && !reshaped) ? std::optional{width} : std::nullopt;
      record.offset += width;
    }
    operands.emplace_back(t.getStr_(), block);
  }
  for (const auto &[name, block] : operands)
    result.try_emplace(name, block);
  for (const auto &[name, block] : operands)
    if (const query &source = coreInstance.getQuery(name); source.isSubstrat)
      collectSourceBlocks(source, block, reshaped, result);
}

/// Blok kazdego strumienia osiagalnego z FROM zapytania `q` w jego rekordzie wejsciowym:
/// zrodla bezposrednie i zrodla schowane za substratami kompilatora.
///
/// Jedno zrodlo prawdy dla localizeFieldOffsets(), ktore wedlug tej mapy przepisuje odwolania na
/// sloty payloadu wejsciowego, dla typowania odwolan (inferFieldShapes(), R3) - typ ma pochodzic
/// z TEGO slotu, ktory odwolanie przeczyta w wykonaniu - oraz dla szerokosci `x[_]` i `x.*` i kontroli zakresu
/// (checkInputSlot()). Do #764 szerokosc liczylo osobne przejscie po FROM i potrafila dotyczyc innego wystapienia niz pozycja.
///
/// Szerokosc calego rekordu bierze sie z descriptorFrom(), bo wlasny operator zapytania nie ma
/// substratu, w ktorym moglaby byc juz policzona: `FROM SUMC(a@(1,5))` czyta JEDEN slot,
/// mimo ze stojacy w FROM substrat okna ma ich piec.
std::map<std::string, fromBlock> compiler::sourceBlocksInFrom(query &q) {
  std::map<std::string, fromBlock> result;
  if (std::ranges::none_of(q.lProgram, [](const token &t) { return t.getCommandID() == PUSH_STREAM; })) return result;
  const int width = q.descriptorFrom(coreInstance).flatElementCount();
  collectSourceBlocks(q, fromBlock{.offset = 0, .width = width, .viaInterleave = false}, false, result);
  return result;
}

/// Odmowa odwolania do skladowej przeplotu.
///
/// MUSI stac PRZED przebiegami za RDB_OPT_*: factorMatchedHashTimeMoves() zamienia `(A>i)#(B>j)` na `(A#B)>k`, wiec
/// `v` wskazywaloby po niej caly przeplot zamiast skladowej i plan przechodzilby tylko przy wlaczonym przelaczniku (#749).
std::string compiler::checkInterleaveReferences() {
  // Bramka F9 (D-F1 = S3, 2026-08-09). `A[0]` na liście pól nie znaczy „bieżąca wartość
  // strumienia A" - znaczy pozycję w schemacie strumienia z FROM, liczoną od miejsca wejścia
  // A do złączenia. Przeplot wymaga IDENTYCZNYCH schematów obu argumentów i wydaje jeden
  // strumień o tym samym schemacie, więc pozycja k lewej składowej i pozycja k prawej to TA
  // SAMA pozycja - sourceBlocksInFrom() daje obu ten sam blok. Skutkiem było, że `A[0]-B[0]` nad `A#B`
  // kompilowało się po cichu do `roznica[0]-roznica[0]`, czyli tożsamościowego zera: dwa
  // syntaktycznie różne odwołania dawały tożsamy wynik, a kompilator o tym nie mówił.
  //
  // Odzyskanie składowej ma w algebrze własny operator - rozplot Theta / ~Theta (`&`, `%`).
  // Sięgania po składową nazwą PRZEZ węzeł `#` algebra nie przewiduje wcale, więc nie ma tu
  // poprawnej wartości do wyliczenia i jedynym uczciwym wyjściem jest odmowa planu.
  //
  // Sprawdzamy WYŁĄCZNIE odwołania napisane przez użytkownika (namedSourceRefs_). PUSH_ID
  // wygenerowane przez buildOutputSchema() dla `SELECT *` i dla substratów wskazują ten jedyny
  // schemat, jaki po `#` istnieje, i dwuznaczne nie są.
  for (auto &q : coreInstance) {
    const auto refs = namedSourceRefs_.find(q.id);
    if (refs == namedSourceRefs_.end()) continue;
    const auto blocks = sourceBlocksInFrom(q);
    for (const auto &name : refs->second) {
      if (name == q.id) continue;
      const auto block = blocks.find(name);
      if (block == blocks.end() || !block->second.viaInterleave) continue;
      SPDLOG_ERROR("Reference to '{}' in stream '{}' reaches a constituent of an interleave (#). q.id={}", name, q.id, q.id);
      return std::string("Stream '" + q.id + "' refers to '" + name +
                         "', which is a constituent of an interleave (#). After # the constituents share one schema, so "
                         "this reference cannot be told apart from the other constituent's. Refer to '" +
                         q.id + "' by its own name, or recover the constituent with de-interleave (& / %).");
    }
  }
  return {"OK"};
}

/// `SELECT X.*`: z rekordu FROM rozwinietego jak `*` zostaja pola strumienia `X` (#756). Do 0.1.18 nazwy nikt nie czytal,
/// wiec `aux.*` nad `src` oddawalo dane `src`.
///
/// Nazwa wlasna zapytania znaczy caly rekord. Tak samo `X`, ktore wypelnia go samo (`FROM X`, `FROM X>1`), i wtedy pola
/// nazywaja sie jak w `SELECT *`. Pola czesci rekordu dostaja nazwy `X_0`, `X_1`, ... - numer jest pozycja w rekordzie
/// wyniku, tak jak w `SELECT * FROM X`.
///
/// Stoi przed przebiegami za RDB_OPT_*, wiec ani wynik, ani odmowa od nich nie zalezy.
std::string compiler::keepFieldsOfStream(query &q, const std::string &name) {
  if (name == q.id) return {"OK"};
  if (!coreInstance.exists(name)) return missingStreamRefusal(coreInstance, q.id, name + ".*", name);

  const auto blocks = sourceBlocksInFrom(q);
  const auto block  = blocks.find(name);
  if (block == blocks.end()) return outsideFromRefusal(q.id, name);
  const auto &[offset, width, viaInterleave] = block->second;
  if (viaInterleave) return {"OK"};  // odmawia checkInterleaveReferences()
  if (!width || std::cmp_greater(offset + *width, q.lSchema.size())) {
    // W petli substrat moze miec jeszcze nierozwiniete `*`, wiec jego szerokosc nic nie znaczy.
    if (hasCircularDependency(coreInstance)) return {"Circular dependency in stream definitions"};
    return noContiguousBlockRefusal(q.id, name + ".*", name);
  }
  if (std::cmp_equal(*width, q.lSchema.size())) return {"OK"};

  const auto first = std::next(q.lSchema.begin(), offset);
  std::list<field> kept(first, std::next(first, *width));
  int position = 0;
  for (auto &f : kept) {
    const std::string previous = f.legacyName.empty() ? f.field_.rname : f.legacyName;
    f.field_.rname             = name + "_" + std::to_string(position++);
    f.legacyName               = (previous == f.field_.rname) ? std::string{} : previous;
  }
  q.lSchema = std::move(kept);
  return {"OK"};
}

std::string compiler::localizeFieldOffsets() {
  std::map<std::string, std::map<std::string, fromBlock>> blockMap;

  // This loop fill&create blockMap structure.
  for (auto &q : coreInstance) {  // for each query
    if (q.isReductionRequired()) {
      return internalCompilerError(
          fmt::format("compiler: query '{}' requires reduction at this stage - pipeline invariant violated", q.id));
    }  // that has at least two arguments
    blockMap[q.id] = sourceBlocksInFrom(q);
  }

  // This loop converts with help of blockMap
  for (auto &q : coreInstance) {  // for each query
    if (q.isReductionRequired()) {
      return internalCompilerError(
          fmt::format("compiler: query '{}' requires reduction at this stage - pipeline invariant violated", q.id));
    }  // that has at least two arguments and
    for (auto &f : q.lSchema) {             // for each field in query and
      for (auto &t : f.lProgram) {          // for each token in query field - do:
        if (t.getCommandID() == PUSH_ID) {  // fix only PUSH_ID tokens
          auto [schema, offset] = std::get<std::pair<std::string, int>>(t.getVT());
          if (schema == q.id) continue;
          // Offset znamy tylko dla zrodel z FROM i zrodel osiagalnych przez substraty. Do
          // 2026-09-14 brakujacy klucz operator[] wstawial z zerem: `core1[0]` przy `FROM merged`
          // (merged = core0 + core1) czytalo po cichu `core0.a`. Zapytanie uzytkownika ma wlasny
          // takt i bufor, wiec pozycji jego zrodel w buforze wejsciowym nie ma czym wyznaczyc.
          // Pomylke uzytkownika odrzuca wczesniej checkInputSlot() (#765), wiec tu zostaje blad kompilatora.
          const auto &blocks = blockMap[q.id];
          const auto block   = blocks.find(schema);
          if (block == blocks.end())
            return internalCompilerError(
                fmt::format("compiler: stream '{}' holds a compiler-generated reference to '{}' outside its "
                            "FROM clause",
                            q.id, schema));
          t = token(PUSH_ID, std::make_pair(q.id, block->second.offset + offset));
        }
      }
    }
  }
  return {"OK"};
}

std::string compiler::validateConstraints() {
  for (auto &q : coreInstance) {      // for each query
    if (q.isDeclaration()) continue;  // do not check declaration in constraints.
    if (q.isReductionRequired()) {
      return internalCompilerError(
          fmt::format("compiler: query '{}' requires reduction at this stage - pipeline invariant violated", q.id));
    }  // process data only with two or less arguments
    auto [arg1, arg2, cmd]{GetArgs(q.lProgram)};
    switch (cmd.getCommandID()) {
      case STREAM_HASH: {
        if (coreInstance.getQuery(arg1).descriptorStorage().flatElementCount() !=
            coreInstance.getQuery(arg2).descriptorStorage().flatElementCount()) {
          // Plan uzytkownika odrzuca checkInputRecord(), wiec roznice mogl tu wniesc tylko przebieg przepisujacy.
          return internalCompilerError(
              fmt::format("compiler::validateConstraints: constituents of # differ in width in query '{}'", q.id));
        }
      } break;
      case STREAM_SUBTRACT: {
        const auto deltaSource = coreInstance.getQuery(arg1).rInterval;
        const auto deltaTarget = cmd.getRI();
        if (deltaTarget < deltaSource) {
          SPDLOG_ERROR("SUBTRACT target interval must not be faster than its source. q.id={} source={} target={}", q.id,
                       boost::lexical_cast<std::string>(deltaSource), boost::lexical_cast<std::string>(deltaTarget));
          return std::string("SUBTRACT interval constraint failed on " + q.id);
        }
      } break;
      case PUSH_STREAM:
      case STREAM_DEHASH_DIV:
      case STREAM_DEHASH_MOD:
      case STREAM_ADD:
      case STREAM_TIMEMOVE:
      case STREAM_AGSE:
      case STREAM_AVG:
      case STREAM_MIN:
      case STREAM_MAX:
      case STREAM_SUM:
        // No additional constraints for these commands in this phase.
        break;
      default:
        return internalCompilerError(fmt::format("compiler::validateConstraints: unsupported command '{}' for query '{}'",
                                                 GetStringcommand_id(cmd.getCommandID()), q.id));
    }
  }
  return {"OK"};
}

std::string compiler::applyCapacitiesToStreams(const std::map<std::string, int> &capMap) {
  for (const auto &q : capMap) {                             // for each query
    if (coreInstance[q.first].policy.second == 0) continue;  // do not check declaration in constraints.
    if (coreInstance[q.first].isReductionRequired()) {
      return internalCompilerError(fmt::format("compiler: query '{}' requires reduction at applyCapacities stage", q.first));
    }
    // Pierscien MEMORY bierze wieksza z dwoch liczb: RETENTION zapisane przy `STORAGE MEMORY` i potrzebe
    // planu. VOLATILE startuje od 1, wiec dla niego wynik jest taki jak dotad - sama potrzeba planu.
    auto &policy  = coreInstance[q.first].policy;
    policy.second = (policy.first == "MEMORY") ? std::max(policy.second, static_cast<size_t>(q.second)) : q.second;
  }
  return {"OK"};
}

/// Pamiec historii planu wobec budzetu `[limits] history_memory_mib` (A2 M11).
///
/// Historie w RAM trzymaja dwa magazyny: pierscien zrodla deklarowanego (SourceBuffer - set_capacity
/// alokuje sloty z gory, pojemnosc 0 staje sie 1) i magazyn MEMORY (memoryFile, pierscien o rozmiarze
/// policy.second po applyCapacitiesToStreams). Magazyn plikowy trzyma historie na dysku.
/// Slot kosztuje sizeof(rdb::payload) plus bajty rekordu; dla memoryFile narzut jest mniejszy, wiec
/// wycena jest zachowawcza. Pojemnosc, ktorej budzet nie miesci, byla dotad std::bad_alloc albo
/// OOM killerem w dzialajacym serwerze: `>65536` nad rekordem 1 MiB to 64 GiB.
std::string compiler::checkHistoryMemory() {
  const std::int64_t budget = std::int64_t{historyMemoryMib_} * 1024 * 1024;
  std::int64_t total{0};
  std::int64_t largestShare{0};
  std::int64_t largestRecords{0};
  std::int64_t largestBytes{0};
  std::string largestId;
  for (auto &q : coreInstance) {
    if (q.isCompilerDirective()) continue;
    std::int64_t records{0};
    if (q.isDeclaration()) {
      const auto capacity = coreInstance.maxCapacity.find(q.id);
      records             = std::max(1, capacity == coreInstance.maxCapacity.end() ? 1 : capacity->second);
    } else if (q.policy.first == "MEMORY" && q.policy.second != 0) {
      records = static_cast<std::int64_t>(q.policy.second);
    }
    if (records == 0) continue;
    // Rekord kazdego wezla jest juz sprawdzony (<= 1 MiB), a pojemnosc to int: iloczyn i suma
    // po co najwyzej kilkuset wezlach mieszcza sie w int64 z duzym zapasem.
    const auto bytes         = static_cast<std::int64_t>(q.descriptorStorage().getSizeInBytes());
    const std::int64_t share = records * (static_cast<std::int64_t>(sizeof(rdb::payload)) + bytes);
    total += share;
    if (share > largestShare) {
      largestShare   = share;
      largestRecords = records;
      largestBytes   = bytes;
      largestId      = q.id;
    }
  }
  if (total <= budget) return {"OK"};
  return std::format(
      "Plan keeps {} bytes of stream history in memory; the budget [limits] history_memory_mib = {} allows {} "
      "(largest share: stream '{}', {} records of {} bytes)",
      total, historyMemoryMib_, budget, largestId, largestRecords, largestBytes);
}

namespace {
/// Magazyny plikowe z retencja (groupFile). POSIX, POSIXSHD i GENERIC retencji nie maja wcale.
bool isSegmentedDiskStorage(const std::string &type) { return type == "DEFAULT" || type == "DIRECT"; }

/// Rekordy, ktore zostaja tuz po rotacji segmentu (patrz applyDiskRetention()); max() oznacza brak granicy.
std::size_t recordsKeptByRetention(const std::string &type, const rdb::retention_t &retention) {
  if (!isSegmentedDiskStorage(type) || retention.segments == 0) return std::numeric_limits<std::size_t>::max();
  return ((retention.segments - 1) * retention.capacity) + 1;
}
}  // namespace

/// Retencja magazynow plikowych: `[storage] default_retention` dla strumieni bez RETENTION (D8)
/// i kontrola, czy retencja - z planu albo z konfiguracji - miesci historie, ktora plan czyta.
///
/// groupFile trzyma `segments` segmentow po `capacity` rekordow, a nowy segment powstaje przy
/// zapisie, ktory nie miesci sie w biezacym - tuz po rotacji zostaje wiec tylko (segments-1) *
/// capacity + 1 rekordow. Konsument siegajacy glebiej czytal skasowany segment: do 2026-09-27
/// konczylo sie to FatalError w storage::read w dzialajacym serwerze (`RETENTION 2 2` pod `>6`).
/// Segmenty 0 znacza brak limitu, wiec kontroli nie podlegaja.
std::string compiler::applyDiskRetention() {
  for (auto &q : coreInstance) {
    if (q.isDeclaration() || q.isCompilerDirective() || !isSegmentedDiskStorage(q.storageType())) continue;
    const bool fromConfig = q.retention.noRetention() && !defaultRetention_.noRetention();
    if (fromConfig) q.retention = defaultRetention_;
    if (q.retention.segments == 0) continue;

    const auto need = coreInstance.maxCapacity.find(q.id);
    if (need == coreInstance.maxCapacity.end()) continue;
    const std::size_t kept = recordsKeptByRetention(q.storageType(), q.retention);
    if (std::cmp_greater_equal(kept, need->second)) continue;
    const std::string origin =
        fromConfig ? std::format("[storage] default_retention = [{}, {}]", q.retention.capacity, q.retention.segments)
                   : std::format("RETENTION {} {}", q.retention.capacity, q.retention.segments);
    return std::format("Stream '{}' keeps only {} record(s) on disk under {}, but the plan reads {} record(s) back from it",
                       q.id, kept, origin, need->second);
  }
  return {"OK"};
}

std::vector<std::pair<std::string, std::string>> compiler::unboundedDiskStreams() const {
  std::vector<std::pair<std::string, std::string>> retVal;
  for (const auto &q : coreInstance) {
    if (q.isDeclaration() || q.isCompilerDirective()) continue;
    const std::string type = q.storageType();
    std::string reason;
    if (isSegmentedDiskStorage(type)) {
      if (q.retention.noRetention())
        reason = "no RETENTION";
      else if (q.retention.segments == 0)
        reason = std::format("RETENTION {} 0 keeps every segment", q.retention.capacity);
    } else if (type == "POSIX" || type == "POSIXSHD" || type == "GENERIC") {
      reason = std::format("STORAGE {} has no retention", type);
    }
    if (reason.empty()) continue;
    if (q.isSubstrat) reason.insert(0, "intermediate stream, ");
    retVal.emplace_back(q.id, reason);
  }
  return retVal;
}

std::expected<std::map<std::string, int>, std::string> compiler::computeRequiredCapacities() {
  // Głębokość historii dla źródeł przeplotu (#) i rozplotu (&, %) - stała
  // w jednostkach rekordów, patrz komentarz przy STREAM_HASH poniżej.
  constexpr int kJunctionHistory = 4;
  // Deklaracja wyprzedza konsumenta o rekord uzbrojony przy otwarciu storage
  // i o zerowy prefetch, wiec jej czolo jest dalej, niz wynika z czasu.
  constexpr int kDeclarationPrefetch = 2;

  std::map<std::string, int> capMap;  // <- This var goes to qTree class instance

  // Pojemność spoza int to błąd planu (#637), jak ogon spoza int (#635). Wzory `#`, `&`, `%`, `+`
  // i `-` liczą w __int128 (floorScaled, ceilScaled), więc wartość dochodzi tu dokładna, nie zawinięta.
  std::string rangeError;
  const auto raiseCapacity = [&capMap, &rangeError](const std::string &source, const std::string &consumer,
                                                    const __int128 required, const int lowerBound) {
    if (required > std::numeric_limits<int>::max()) {
      constexpr __int128 printable = std::numeric_limits<std::int64_t>::max();
      rangeError =
          std::format("Stream '{}' needs a history of {} records for stream '{}'; the limit is {}", source,
                      static_cast<std::int64_t>(std::min(required, printable)), consumer, std::numeric_limits<int>::max());
      return false;
    }
    capMap[source] = std::max({capMap[source], lowerBound, static_cast<int>(required)});
    return true;
  };

  for (auto &q : coreInstance) {       // for each declaration
    if (!q.isDeclaration()) continue;  // that is declaration
    capMap[q.id] = 1;
  }

  for (auto &q : coreInstance) {      // for each query
    if (q.isDeclaration()) continue;  // that is not declaration
    if (q.isReductionRequired()) {
      return std::unexpected(internalCompilerError(
          fmt::format("compiler: query '{}' requires reduction at this stage - pipeline invariant violated", q.id)));
    }  // process data only with two or less arguments
    auto [arg1, arg2, cmd]{GetArgs(q.lProgram)};
    switch (cmd.getCommandID()) {
      case PUSH_STREAM:
      case STREAM_TIMEMOVE: {
        // 	:- PUSH_STREAM(core0)
        //  :- STREAM_TIMEMOVE(1)
        //
        if (cmd.getCommandID() == STREAM_TIMEMOVE && q.lProgram.size() != 2) {
          return std::unexpected(
              internalCompilerError(fmt::format("compiler: unexpected program size in computeRequiredCapacities: {} tokens for "
                                                "query '{}', expected 2",
                                                q.lProgram.size(), q.id)));
        }

        if (cmd.getCommandID() == PUSH_STREAM) {
          // Okno rekordowe sięga wstecz o całą swoją szerokość, więc historia źródła musi ją
          // pomieścić. W chwili emisji rekordu n dostępny jest najnowszy rekord źródła
          //   j_max = n + W_out - W_src,
          // a najstarszy potrzebny to n - (width-1). Różnica NIE zależy od n:
          //   dystans = W_out - W_src + width - 1,
          // więc - inaczej niż w AGSE, gdzie fazy elementów płaskich wymuszają przegląd okresu -
          // postać zamknięta jest tu dokładna, a nie oszacowaniem.
          std::string windowError;
          if (const auto width = windowWidthOf(q, windowError); width.has_value()) {
            const auto &source = coreInstance[arg1];
            const int distance = q.startupLatency - source.startupLatency + *width - 1;
            const int required = distance + (source.isDeclaration() ? kDeclarationPrefetch : 1);
            capMap[arg1]       = std::max({capMap[arg1], required, 1});
          }
          // Poza oknem strumień przepisujący nie zwiększa wymagań wobec historii źródła.
          break;
        }

        const auto nameSrc    = arg1;
        const auto timeOffset = std::get<int>(cmd.getVT());
        // Rekord n czyta INDEKS LOGICZNY n-N. W chwili odczytu źródło ma wyemitowanych
        //   count = (n + W_out - W_src) - O_src + 1   rekordów fizycznych,
        // a żądany rekord leży na pozycji (n - N) - O_src, więc
        //   rev = count - 1 - pozycja = W_out - W_src + N = N - min(N, W_src)  <=  N.
        // Origin skraca się: przesuwa i czoło, i żądaną pozycję o tyle samo. Pojemność musi
        // pomieścić oba końce zakresu, stąd +1. Ogon producenta ODEJMUJE się od żądania:
        // im dłużej producent każe czekać, tym bliżej czoła leży rekord sprzed N slotów.
        //
        // Człon prefetchu jest tu NOWY i konieczny dla deklaracji. Dopóki przesunięcie szło
        // przez fetchBack z offsetem WZGLĘDNYM, wyprzedzenie czoła deklaracji skracało się samo
        // i N+1 wystarczało. Adresowanie bezwzględne tej własności nie ma: czoło deklaracji
        // biegnie o dwa rekordy przed rachunkiem czasowym (rekord uzbrojony przy otwarciu
        // storage oraz zerowy prefetch), więc bez tego członu odczyt wypadałby poza historię.
        const auto &source = coreInstance[nameSrc];
        const int rev      = q.startupLatency - source.startupLatency + timeOffset;
        const int required = rev + 1 + (source.isDeclaration() ? kDeclarationPrefetch : 0);
        capMap[nameSrc]    = std::max({capMap[nameSrc], required, 1});
      } break;
      case STREAM_AGSE: {
        // 	:- PUSH_STREAM core -> delta_source (arg[0]) - operation
        //  :- STREAM_AGSE 2,3 -> window_length, window_step (arg[1])
        //
        if (q.lProgram.size() != 2) {
          return std::unexpected(
              internalCompilerError(fmt::format("compiler: unexpected program size in computeRequiredCapacities: {} tokens for "
                                                "query '{}', expected 2",
                                                q.lProgram.size(), q.id)));
        }

        const auto nameSrc = arg1;
        const auto step    = get<std::pair<int, int>>(cmd.getVT()).first;
        if (step <= 0) {
          return std::unexpected(
              internalCompilerError(fmt::format("compiler: AGSE step must be > 0, got {} for query '{}' in "
                                                "computeRequiredCapacities",
                                                step, q.id)));
        }
        auto &source          = coreInstance[nameSrc];
        const int sourceWidth = source.descriptorStorage().flatElementCount();
        const int length      = get<std::pair<int, int>>(cmd.getVT()).second;
        // Okno stemplowane końcem przedziału (rekord n obejmuje pozycje n*step-(|L|-1) ... n*step)
        // czyta wstecz o całą rozpiętość okna, więc pojemność źródła musi ją pomieścić.
        //
        // Odległość wsteczna w chwili emisji rekordu n:
        //   j_max(n) = floor((n+1+Wout)*step/F) - Wsrc - 1   - najnowszy rekord źródła,
        //   r_old(n) = floor((n*step-|L|+1)/F)               - najstarsze pole okna,
        //   dystans  = j_max(n) - r_old(n).
        // Obie części zmieniają się o step/gcd(step,F) przy wzroście n o F/gcd(step,F), więc
        // dystans jest okresowy i maksimum liczymy DOKŁADNIE, przeglądając jeden pełny okres
        // od origin. Postać zamknięta byłaby tu domysłem - a to jest wzór, którego zaniżenie
        // oznacza odczyt poza historią (defekt D1 z K24), nie tylko slot opóźnienia.
        //
        // Rachunek w int64: n*step przekraczal int juz przy okresie 2^16 i kroku 2^16, czyli
        // w granicach wymiarow planu (A2 M11). Sama odleglosc to ok. (1+Wsrc) + |L|/F, wiec
        // wraca do int; przyciecie jest tylko straza - taka pojemnosc odrzuci budzet historii.
        const auto floorDiv64 = [](const std::int64_t numerator, const std::int64_t denominator) {
          const std::int64_t quotient = numerator / denominator;
          return (numerator % denominator != 0 && ((numerator < 0) != (denominator < 0))) ? quotient - 1 : quotient;
        };
        const std::int64_t period     = sourceWidth / std::gcd(sourceWidth, step);
        std::int64_t maxDistance      = 0;
        const std::int64_t firstIndex = q.logicalOrigin;
        for (std::int64_t n = firstIndex; n < firstIndex + period; ++n) {
          const std::int64_t newest = floorDiv64((n + 1 + q.startupLatency) * step, sourceWidth) - source.startupLatency - 1;
          const std::int64_t oldest = floorDiv64((n * step) - std::abs(length) + 1, sourceWidth);
          maxDistance               = std::max(maxDistance, newest - oldest);
        }
        // Bufor musi pomieścić oba końce zakresu, więc pojemność to odległość + 1.
        // Deklaracja ma dodatkowo dwa rekordy przed pierwszym wykonaniem konsumenta:
        // rekord uzbrojony przy otwarciu storage oraz zerowy prefetch.
        const int distance = static_cast<int>(std::min<std::int64_t>(maxDistance, std::numeric_limits<int>::max() - 2));
        const int required = distance + (source.isDeclaration() ? kDeclarationPrefetch : 1);
        capMap[nameSrc]    = std::max({capMap[nameSrc], required, 1});
      } break;
      case STREAM_HASH:
        // Przeplot/rozplot czytają elementy składowych po indeksie
        // postępującym (fetchForward), konsumując je w tempie produkcji
        // źródła - offset wsteczny nie zależy od proporcji delt (inaczej niż
        // w AGSE, gdzie lookback rośnie z długością okna): najstarszy
        // potrzebny rekord to bieżący element składowej, cofnięty najwyżej
        // o jeden okres źródła (<=1) + prefetch źródła deklarowanego (+1);
        // kJunctionHistory = bound 2 + margines 2.
        for (const auto &nameSrc : {arg1, arg2}) {
          const auto &source     = coreInstance[nameSrc];
          const __int128 delayed = ceilScaled(q.startupLatency, q.rInterval, source.rInterval) - source.startupLatency + 2;
          if (!raiseCapacity(nameSrc, q.id, delayed, kJunctionHistory)) return std::unexpected(rangeError);
        }
        break;
      case STREAM_DEHASH_DIV:
      case STREAM_DEHASH_MOD:
        // Rozplot: jak wyżej, historia tylko dla strumienia rozplatanego
        // (arg2 to argument wymierny, nie strumień).
        {
          const auto &source     = coreInstance[arg1];
          const __int128 delayed = ceilScaled(q.startupLatency, q.rInterval, source.rInterval) - source.startupLatency + 2;
          if (!raiseCapacity(arg1, q.id, delayed, kJunctionHistory)) return std::unexpected(rangeError);
        }
        break;
      case STREAM_ADD: {
        // K24/P2 wariant A: suma strumieni czyta składową po indeksie postępującym
        // ⌊n·Δout/Δsrc⌋ (Definicja sumy strumieni), więc - inaczej niż przed poprawką,
        // gdy brała bieżący payload - wchodzi do modelu pojemności.
        // Odległość wsteczna w chwili slotu n wynosi
        //   count_src(t_n) - 1 - ⌊n·ratio⌋,  ratio = Δout/Δsrc <= 1,
        // a potrzebna pojemność to maksimum po n z count_src(t_n) - ⌊n·ratio⌋, czyli
        //   max_n [ ⌊(n+1+Wout)·ratio⌋ - ⌊n·ratio⌋ ] - Wsrc = ⌈(1+Wout)·ratio⌉ - Wsrc.
        // Dla deklaracji dochodzi wyprzedzenie czoła (uzbrojenie storage i zerowy
        // prefetch) - ten sam człon co w STREAM_SUBTRACT i STREAM_AGSE.
        for (const auto &nameSrc : {arg1, arg2}) {
          const auto &source = coreInstance[nameSrc];
          __int128 required =
              ceilScaled(std::int64_t{1} + q.startupLatency, q.rInterval, source.rInterval) - source.startupLatency;
          if (source.isDeclaration()) required += kDeclarationPrefetch;
          if (!raiseCapacity(nameSrc, q.id, required, 1)) return std::unexpected(rangeError);
        }
      } break;
      case STREAM_AVG:
      case STREAM_MIN:
      case STREAM_MAX:
      case STREAM_SUM:
        // These commands do not increase source history requirement here.
        break;
      case STREAM_SUBTRACT: {
        const auto &source = coreInstance[arg1];
        // ratio = Delta_out/Delta_src. Rekord n czyta c_{ceil(n*ratio)}, a w chwili jego emisji źródło ma
        // floor((n+1+Wout)*ratio) - Wsrc rekordów. Potrzebna pojemność to maksimum różnicy, z fazy całkowitej:
        //   max_n [ floor((n+1+Wout)*ratio) - ceil(n*ratio) ] - Wsrc = floor((1+Wout)*ratio) - Wsrc.
        // Dla deklaracji (Wsrc=0) potwierdzono to wyczerpująco na 2070 parach (ratio, Wout) (K24/P1); dochodzi
        // wyprzedzenie czoła, ten sam człon co w STREAM_ADD i STREAM_AGSE. Do 0.1.18 źródło niebędące
        // deklaracją dostawało ceil(Wout*ratio) - Wsrc, czyli bez rekordów z bieżącego slotu konsumenta:
        // `m-1/10` nad strumieniem w pamięci co 1/20 kończyło serwer odczytem spoza pierścienia (#752).
        __int128 required =
            floorScaled(std::int64_t{1} + q.startupLatency, q.rInterval, source.rInterval) - source.startupLatency;
        if (source.isDeclaration()) required += kDeclarationPrefetch;
        if (!raiseCapacity(arg1, q.id, required, 1)) return std::unexpected(rangeError);
      } break;
      default:
        return std::unexpected(
            internalCompilerError(fmt::format("compiler::computeRequiredCapacities: unsupported command '{}' for query '{}'",
                                              GetStringcommand_id(cmd.getCommandID()), q.id)));
    }

    // Ujemna czesc zakresu DUMP siega historii strumienia, NA KTORYM wisi regula: dumpManager
    // czyta ja przez getPayload(q.id, k), a nie przez zrodlo z klauzuli FROM. Do 2026-09-05
    // podbicie trafialo w arg1 programu strumienia, czyli w zrodlo - glebokosc historii
    // dostawal ktos inny niz ten, kto z niej korzysta. Znaczenie ma to dla magazynu MEMORY,
    // gdzie policy.second jest rozmiarem pierscienia. H rekordow historii i rekord biezacy
    // potrzebuja H+1 slotow, inaczej najstarszy odczyt trafia w slot biezacy (#419).
    // Tej samej potrzeby uzywa applyDiskRetention do kontroli retencji magazynu plikowego.
    for (const auto &rule : q.lRules) {
      if (rule.action != rule::DUMP) continue;
      auto [l, r] = rule.dumpRange;
      if (l >= r) {
        return std::unexpected(
            internalCompilerError(fmt::format("compiler: dump range invalid [{}..{}] for query '{}'", l, r, q.id)));
      }
      if (l < 0) capMap[q.id] = std::max(capMap[q.id], static_cast<int>(abs(l)) + 1);
    }
  }
  return capMap;
}

void compiler::retargetSchemaReferences(query &q, const std::string &oldName, const std::string &newName) {
  for (auto &f : q.lSchema)
    for (auto &tok : f.lProgram) {
      if (tok.getCommandID() == PUSH_ID) {
        auto [schema, idx] = std::get<std::pair<std::string, int>>(tok.getVT());
        if (schema == oldName) tok = token(PUSH_ID, std::make_pair(newName, idx));
      }
      if (tok.getCommandID() == PUSH_ID2) {
        const std::string str = tok.getStr_();  // copy before tok may be replaced
        if (str.starts_with(oldName + "[")) {
          const std::string updated = newName + str.substr(oldName.size());
          if (std::holds_alternative<std::pair<std::string, int>>(tok.getVT()))
            tok = token(PUSH_ID2, std::make_pair(updated, 0));
          else
            tok = token(PUSH_ID2, updated);
        }
      }
    }
}

void compiler::replaceStreamReferences(const std::string &oldName, const std::string &newName) {
  for (auto &q : coreInstance)
    for (auto &tok : q.lProgram)
      if (tok.getCommandID() == PUSH_STREAM && tok.getStr_() == oldName) tok = token(PUSH_STREAM, newName);

  for (auto &q : coreInstance)
    retargetSchemaReferences(q, oldName, newName);
}

std::map<std::string, std::vector<std::string>> compiler::snapshotUserFieldNames() const {
  // Nazwy pól nazwanych strumieni użytkownika - to one trafiają do pliku .desc, więc są
  // obserwowalne. Substraty i deklaracje pomijamy: substrat nie ma odrębnej tożsamości
  // obserwowalnej (na tym opiera się deduplikacja), a deklaracja nie jest wynikiem planu.
  std::map<std::string, std::vector<std::string>> snapshot;
  for (const auto &q : coreInstance) {
    if (q.isSubstrat || q.isDeclaration() || q.isCompilerDirective()) continue;
    auto &names = snapshot[q.id];
    for (const auto &f : q.lSchema)
      names.push_back(f.field_.rname);
  }
  return snapshot;
}

std::string compiler::verifyUserFieldNamesPreserved(const std::map<std::string, std::vector<std::string>> &before) const {
  // Niezmiennik D3: przepisania planu (faktoryzacja, deduplikacja, współdzielenie SELECT) nie mogą
  // zmienić deskryptora żadnego nazwanego strumienia użytkownika.
  //
  // Predykaty scalania celowo porównują schematy BEZ nazw - scalają węzły wewnętrzne, więc mają do
  // tego prawo, a zawężenie ich o nazwy zmniejszyłoby liczbę scaleń, czyli sam mierzony wynik.
  // Nazwy są jednak obserwowalne (plik .desc), więc zamiast osłabiać scalanie, pilnujemy skutku:
  // to, co widzi użytkownik, ma być takie samo przed optymalizacją i po niej.
  const auto after = snapshotUserFieldNames();

  for (const auto &[id, names] : before) {
    const auto it = after.find(id);
    if (it == after.end()) {
      return "Optimization removed user-named stream '" + id + "'";
    }
    if (it->second != names) {
      const auto asText = [](const std::vector<std::string> &list) {
        std::string out;
        for (const auto &name : list)
          out += (out.empty() ? "" : ", ") + name;
        return out;
      };
      SPDLOG_ERROR("compiler: optimization changed observable field names of '{}': [{}] -> [{}]", id, asText(names),
                   asText(it->second));
      return "Optimization changed observable field names of stream '" + id + "'";
    }
  }
  return {"OK"};
}

namespace {

// Origin jest ograniczony rozpiętością okien w planie, więc realnie jest małą liczbą.
// Limit chroni wyłącznie przed odwzorowaniem, które wbrew założeniu nie rośnie -
// bez niego pętla podwajania byłaby nieskończona.
constexpr int kOriginSearchLimit = 1 << 24;

// Najmniejsze n >= 0, dla którego niemalejące odwzorowanie indeksu osiąga próg.
// Wszystkie odwzorowania rekord->rekord w SOperations.hpp są niemalejące, więc
// zbiór n spełniających warunek jest półprostą i wystarczy znaleźć jej początek.
/// nullopt, gdy poszukiwanie przekroczy kOriginSearchLimit - wolajacy zwraca wtedy
/// originSearchTooExtreme() jako status planu.
template <typename Mapping>
std::optional<int> firstIndexReaching(const Mapping &mapping, const int threshold) {
  if (threshold <= 0) return 0;
  // Podwajanie w poszukiwaniu górnego ograniczenia, potem połowienie. Odwzorowania
  // rozplotu rosną szybciej niż liniowo, więc podwajanie kończy się po kilku krokach.
  int hi = 1;
  while (mapping(hi) < threshold) {
    if (hi > kOriginSearchLimit) {
      // Osiagalne zwyklym planem: oba wejscia sa uzytkownika - threshold to origin producenta,
      // a tempo wzrostu mapping() to stosunek interwalow. Przy dosc skrajnym stosunku (rzedu
      // 10^6) poszukiwanie przekracza limit, zanim mapping() dosiegnie progu. Kontrola
      // deltaTarget < deltaSource, ktora zwrocilaby czytelny komunikat, mieszka w
      // validateConstraints() - a ten przebieg biegnie PO tym miejscu.
      return std::nullopt;
    }
    hi *= 2;
  }
  int lo = 0;
  while (lo < hi) {
    const int mid = lo + ((hi - lo) / 2);
    if (mapping(mid) < threshold)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}

std::string originSearchTooExtreme(const std::string &nodeId, const int threshold) {
  return fmt::format(
      "Stream '{}' has an interval ratio too extreme to resolve its logical origin "
      "(origin search passed {} steps looking for {})",
      nodeId, kOriginSearchLimit, threshold);
}

// Origin poza int to blad planu, a nie przypadek brzegowy (A2 M11, #647) - wspolny komunikat
// wszystkich galezi, ktore origin zwiekszaja.
std::string originBeyondInt(const std::string &nodeId, const std::int64_t origin) {
  return fmt::format("Stream '{}' has a logical origin of {} slots; the limit is {}", nodeId, origin,
                     std::numeric_limits<int>::max());
}

}  // namespace

std::string compiler::computeLogicalOrigin() {
  // Początek logiczny (query::logicalOrigin) - indeks pierwszego rekordu, który W OGÓLE istnieje.
  // Różnica wobec ogona: ogon mówi „jeszcze nie teraz", origin mówi „ten rekord nie ma definicji".
  // Źródłem origin jest wyłącznie okno `@` stemplowane końcem przedziału: jego wczesne rekordy
  // sięgałyby przed początek strumienia źródłowego. Reszta planu origin tylko przenosi, przez
  // to samo odwzorowanie indeksu, którym czyta dane w dataModel::constructInputPayload().
  //
  // Wszystkie te odwzorowania są niemalejące, więc „brakujące" rekordy tworzą prefiks, a nie dziury.

  std::map<std::string, int> origin;
  for (const auto &q : coreInstance)
    if (q.isDeclaration() || q.isCompilerDirective()) origin[q.id] = 0;  // źródło istnieje od rekordu 0

  auto deltaOf  = [this](const std::string &id) { return coreInstance.getQuery(id).rInterval; };
  auto originOf = [&origin](const std::string &id, int &out) {
    auto it = origin.find(id);
    if (it == origin.end()) return false;
    out = it->second;
    return true;
  };

  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto &q : coreInstance) {
      if (origin.contains(q.id)) continue;
      if (q.lProgram.empty()) continue;

      auto it = q.lProgram.begin();
      if (it->getCommandID() != PUSH_STREAM) continue;
      const std::string src1 = it->getStr_();
      int o1                 = 0;
      if (!originOf(src1, o1)) continue;  // producent jeszcze nierozwiązany

      const auto op     = q.lProgram.back().getCommandID();
      const auto delta1 = deltaOf(src1);
      int result        = o1;

      if (q.lProgram.size() == 1) {
        // Czysty PUSH_STREAM czyta bieżący payload producenta - ten sam rekord, ten sam origin.
        //
        // Okno rekordowe w liście SELECT to wyjątek: rekord n obejmuje rekordy źródła
        // n-(width-1) ... n, więc pierwszy definiowalny rekord wypada tam, gdzie całe okno
        // mieści się w istniejącej części źródła:
        //   n - (width-1) >= O_src  =>  O = O_src + width - 1.
        //
        // Suma liczona w int64: o1 bliskie INT_MAX plus szerokość do 65536 przepełniała int (#647).
        std::string windowError;
        if (const auto width = windowWidthOf(q, windowError); width.has_value()) {
          const std::int64_t widened = std::int64_t{o1} + *width - 1;
          if (widened > std::numeric_limits<int>::max()) return originBeyondInt(q.id, widened);
          result = static_cast<int>(widened);
        }
      } else if (op == STREAM_TIMEMOVE) {
        // tau_N jest OPÓŹNIENIEM: rekord n ma treść rekordu n-N producenta. Rekordy o indeksie
        // mniejszym od N nie mają definicji - sięgałyby przed początek producenta - więc
        // niedefiniowalność jest tu origin, a nie ogon.
        //
        // Dotąd `N` siedziało w ogonie, przez co przesunięcie było w złączeniach NIEWIDOCZNE:
        // rekord n brał rekord n i operator zmieniał tylko liczbę rekordów na starcie. To ta sama
        // precesja co w oknie stemplowanym początkiem przedziału.
        //
        // Suma slotów milczenia (origin + ogon) zostaje bez zmian, więc ciąg wydanych rekordów
        // jest identyczny - przesuwa się wyłącznie ich adres w czasie.
        //
        // Suma liczona w int64, jak w gałęzi AGSE: o1 bliskie INT_MAX plus N do 65536 przepełniało int (#647).
        const std::int64_t shifted = std::int64_t{o1} + std::get<int>(q.lProgram.back().getVT());
        if (shifted > std::numeric_limits<int>::max()) return originBeyondInt(q.id, shifted);
        result = static_cast<int>(shifted);
      } else if (op == STREAM_AVG || op == STREAM_MIN || op == STREAM_MAX || op == STREAM_SUM) {
        // Redukcje działają na bieżącej krotce producenta.
      } else if (op == STREAM_AGSE) {
        const auto [step, length] = std::get<std::pair<int, int>>(q.lProgram.back().getVT());
        const int sourceWidth     = coreInstance[src1].descriptorStorage().flatElementCount();
        // Dwa okna `@(1,65536)` w lancuchu daja origin ok. 2^32, czyli pierwszy rekord po czterech
        // miliardach slotow - blad planu, a nie przypadek brzegowy (A2 M11). Do tej pory int sie przepelnial.
        const std::int64_t origin = AgseLogicalOrigin(sourceWidth, step, length, o1);
        if (origin > std::numeric_limits<int>::max()) return originBeyondInt(q.id, origin);
        result = static_cast<int>(origin);
      } else if (op == STREAM_SUBTRACT) {
        const auto delta   = q.rInterval;
        const auto reached = firstIndexReaching([&](int n) { return Subtract(delta1, delta, n); }, o1);
        if (!reached) return originSearchTooExtreme(q.id, o1);
        result = *reached;
      } else if (op == STREAM_DEHASH_DIV) {
        const auto delta   = q.rInterval;
        const auto param   = std::next(q.lProgram.begin())->getRI();
        const auto reached = firstIndexReaching([&](int n) { return Div(delta, param, n); }, o1);
        if (!reached) return originSearchTooExtreme(q.id, o1);
        result = *reached;
      } else if (op == STREAM_DEHASH_MOD) {
        const auto delta   = q.rInterval;
        const auto param   = std::next(q.lProgram.begin())->getRI();
        const auto reached = firstIndexReaching([&](int n) { return Mod(param, delta, n); }, o1);
        if (!reached) return originSearchTooExtreme(q.id, o1);
        result = *reached;
      } else if (op == STREAM_ADD || op == STREAM_HASH) {
        auto second = std::next(q.lProgram.begin());
        int o2      = 0;
        if (second->getCommandID() != PUSH_STREAM || !originOf(second->getStr_(), o2)) continue;
        const auto delta2 = deltaOf(second->getStr_());

        if (op == STREAM_ADD) {
          const auto delta = q.rInterval;
          const auto first = firstIndexReaching([&](int n) { return Add(delta, delta1, n); }, o1);
          if (!first) return originSearchTooExtreme(q.id, o1);
          const auto second = firstIndexReaching([&](int n) { return Add(delta, delta2, n); }, o2);
          if (!second) return originSearchTooExtreme(q.id, o2);
          result = std::max(*first, *second);
        } else {
          // Przeplot czyta w slocie n tylko JEDNĄ składową, ale obie pozycje - floor(z*n) dla
          // pierwszej i n-floor(z*n) dla drugiej - są niemalejące. Najmniejsze n, od którego
          // KAŻDY dalszy slot trafia w istniejący rekord swojej składowej, to maksimum progów.
          // Rachunek dokladny jak w Hash() (#636): z*n w rational<int> przepelnial sie dla n do 2^25.
          const auto first = firstIndexReaching([&](int n) { return hashLeftCount(delta1, delta2, n); }, o1);
          if (!first) return originSearchTooExtreme(q.id, o1);
          const auto second = firstIndexReaching([&](int n) { return n - hashLeftCount(delta1, delta2, n); }, o2);
          if (!second) return originSearchTooExtreme(q.id, o2);
          result = std::max(*first, *second);
        }
      }

      origin[q.id] = result;
      changed      = true;
    }
  }

  if (auto status = requireResolvedForEveryNode(coreInstance, origin, "compiler::computeLogicalOrigin", "logical origin");
      status != "OK")
    return status;
  for (auto &q : coreInstance)
    q.logicalOrigin = origin.at(q.id);
  return {"OK"};
}

std::string compiler::computeStartupLatency() {
  // Ogon strumienia (query::startupLatency) - liczba początkowych slotów własnego interwału, w których
  // wynik nie jest jeszcze zdefiniowany. Zasada brzegu: te sloty nie są rekordami. NULL zostaje wyłącznie
  // wartością pochłaniającą (dane oczekiwane a nieobecne, wynik nieistniejący w zbiorze wartości), nigdy
  // rezerwacją miejsca na dane.
  //
  // Ten przebieg WYLICZA ogon i zapisuje go w query::startupLatency. Emisję doprowadza do zgodności
  // z nim dataModel::processRows() - przez pierwsze startupLatency slotów strumień nie emituje niczego
  // (porównanie z streamInstance::elapsedSlots). Wartość jest raportowana jako 'tail' przez presenter.

  // Ogon źródła przeliczony na sloty konsumenta: w slotów źródła to w*dSrc sekund, czyli ceil(w*dSrc/dDst)
  // slotów konsumenta. Zaokrąglamy w górę - pół slotu opóźnienia to wciąż slot, w którym nie ma czego wydać.
  // Rachunek w __int128 jak w regułach ogona (#635): przy dSrc = s1/s2 i dDst = t1/t2 licznik w*s1*t2 < 2^93.
  // Do 2026-11-23 liczył go rational<int>, który przepełniał się po cichu także przy dSrc == dDst - redukcja
  // MIN nad strumieniem o interwale 42000/288000007 i ogonie 41142858 dostawała ogon 33886.
  // ceil(n/d) = max(0, ceil((n+d)/d) - 1), więc wystarcza saturatedTail z SOperations.hpp.
  auto toSlots = [](int w, const boost::rational<int> &dSrc, const boost::rational<int> &dDst) -> std::int64_t {
    if (w <= 0) return 0;
    const __int128 numerator   = __int128{w} * dSrc.numerator() * dDst.denominator();
    const __int128 denominator = __int128{dSrc.denominator()} * dDst.numerator();
    return saturatedTail(numerator + denominator, denominator);
  };

  std::map<std::string, int> latency;
  for (const auto &q : coreInstance)
    if (q.isDeclaration() || q.isCompilerDirective()) latency[q.id] = 0;  // źródło emituje od pierwszego slotu

  auto deltaOf   = [this](const std::string &id) { return coreInstance.getQuery(id).rInterval; };
  auto latencyOf = [&latency](const std::string &id, int &out) {
    auto it = latency.find(id);
    if (it == latency.end()) return false;
    out = it->second;
    return true;
  };

  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto &q : coreInstance) {
      if (latency.contains(q.id)) continue;
      if (q.lProgram.empty()) continue;

      auto it = q.lProgram.begin();
      if (it->getCommandID() != PUSH_STREAM) continue;
      const std::string src1 = it->getStr_();
      int w1                 = 0;
      if (!latencyOf(src1, w1)) continue;  // producent jeszcze nierozwiązany

      const auto op       = q.lProgram.back().getCommandID();
      const auto delta1   = deltaOf(src1);
      std::int64_t result = toSlots(w1, delta1, q.rInterval);

      if (q.lProgram.size() == 1) {
        // Czysty PUSH_STREAM - ten sam interwał, ten sam ogon. Okno rekordowe niczego tu nie
        // zmienia: rekord n czyta najświeższy rekord źródła o TYM SAMYM indeksie, więc czeka
        // dokładnie tyle co przepis, a niedefiniowalność całego okna niesie origin.
        result = w1;
      } else if (op == STREAM_TIMEMOVE) {
        // Rekord n czyta rekord n-N producenta, czyli STARSZY od bieżącego. Przesunięcie o N
        // slotów siedzi w origin (patrz computeLogicalOrigin), bo to niedefiniowalność, nie
        // oczekiwanie. Sam ogon wynika z warunku dostępności: rekord n-N jest określony
        // w chwili (n-N+1+W_src)*Delta, a slot n kończy się w (n+1+W)*Delta, więc
        //   W >= W_src - N,  deficyt jest STAŁY,  stąd  W = max(0, W_src - N).
        //
        // Do 2026-08-07 stało tu W = W_src, wymuszone adresowaniem WZGLĘDNYM w fetchBack:
        // w slocie n+W dostawał rekord (n + W - W_src) - N i tylko przy W = W_src trafiał
        // w żądany. Kampania K24p zmierzyła tamto zawyżenie na 6,6% węzłów `>N` o dokładnie
        // min(W_src, N) slotów; dataModel adresuje teraz indeksem logicznym, więc związek zniknął.
        result = std::max(0, w1 - std::get<int>(q.lProgram.back().getVT()));
      } else if (op == STREAM_HASH) {
        auto second = std::next(q.lProgram.begin());
        int w2      = 0;
        if (second->getCommandID() != PUSH_STREAM || !latencyOf(second->getStr_(), w2)) continue;
        const auto delta2 = deltaOf(second->getStr_());
        // Ogon przeplotu liczy się DOKŁADNIE, postacią zamkniętą maksimum po okresie fazowym -
        // patrz HashStartupLatency() w SOperations.hpp. Do 2026-08-07 stała tu postać O(1)
        // max(conv(W_A), conv(W_B) + ceil((p+q-1)/p)); kampania K24 zmierzyła jej zgodność
        // z granicą zdarzeniową na 92,1% węzłów `#`, z zawyżeniem o slot w pozostałych.
        result = HashStartupLatency(delta1, delta2, w1, w2);
      } else if (op == STREAM_ADD) {
        auto second = std::next(q.lProgram.begin());
        int w2      = 0;
        if (second->getCommandID() != PUSH_STREAM || !latencyOf(second->getStr_(), w2)) continue;
        // Ogon musi zabezpieczyć dostępność rekordu KAŻDEJ składowej pod indeksem
        // z Definicji sumy strumieni, a nie tylko przeliczyć ogon składowej przez takt -
        // patrz AddStartupLatency() w SOperations.hpp.
        result =
            std::max(AddStartupLatency(delta1, q.rInterval, w1), AddStartupLatency(deltaOf(second->getStr_()), q.rInterval, w2));
      } else if (op == STREAM_DEHASH_DIV) {
        // Ogon Θ liczy się DOKŁADNIE z kresu fazy odczytu - patrz ThetaStartupLatency()
        // w SOperations.hpp. Do 2026-08-18 stało tu bezwarunkowe ++result z uzasadnieniem
        // "jeden slot jest dokładnym własnym ogonem operatora"; kampania K24 zmierzyła
        // zgodność tej reguły z granicą zdarzeniową na 59,7% węzłów `Θ`, a przy ilorazie
        // całkowitym własny ogon wynosi zero w 100% węzłów korpusu.
        result = ThetaStartupLatency(delta1, q.rInterval, std::next(q.lProgram.begin())->getRI(), w1);
      } else if (op == STREAM_DEHASH_MOD) {
        // ~Θ wybiera pozycję floor(n*DeltaOut/DeltaSource), dostępną najpóźniej w bieżącym
        // slocie, więc kres fazy wynosi zero - ale ogon składowej wchodzi do rachunku bez
        // zaokrąglania w górę, które zawyżało wynik w 0,8% węzłów korpusu (K24d).
        result = NThetaStartupLatency(delta1, q.rInterval, w1);
      } else if (op == STREAM_SUBTRACT) {
        // Rachunek nie zależy już od isDeclaration(): dawna gałąź deklaracyjna dokładała
        // slot ZAWSZE (2669/2669 i 2670/2670 węzłów obu ziaren), stawiając `-` w konwencji
        // dostępności innej niż siedem pozostałych klas silnika.
        result = SubtractStartupLatency(delta1, q.rInterval, w1);
      } else if (op == STREAM_AGSE) {
        const auto step       = std::get<std::pair<int, int>>(q.lProgram.back().getVT()).first;
        const int sourceWidth = coreInstance[src1].descriptorStorage().flatElementCount();
        result                = AgseStartupLatency(sourceWidth, step, w1);
      } else if (op == STREAM_AVG || op == STREAM_MIN || op == STREAM_MAX || op == STREAM_SUM) {
        // Redukcje działają wyłącznie na bieżącej krotce producenta.
      }

      // Ogon spoza int to błąd planu, jedna straż dla wszystkich reguł: `#` (#616), AGSE (ta sama
      // co przy origin, A2 M11) oraz `+`, `-`, `Θ` i `~Θ` (#635). Reguły liczą dokładnie i zwracają
      // int64; do 2026-11-23 cztery ostatnie liczyły w rational<int> i zaniżały ogon po cichu.
      if (result > std::numeric_limits<int>::max())
        return std::format("Stream '{}' has a startup latency of {} slots; the limit is {}", q.id, result,
                           std::numeric_limits<int>::max());
      latency[q.id] = static_cast<int>(result);
      changed       = true;
    }
  }

  if (auto status = requireResolvedForEveryNode(coreInstance, latency, "compiler::computeStartupLatency", "startup latency");
      status != "OK")
    return status;
  for (auto &q : coreInstance)
    q.startupLatency = latency.at(q.id);
  return {"OK"};
}

std::string compiler::factorMatchedHashTimeMoves() {
  // Strażnik #626. R1 zachowuje interwał i origin, ale może skrócić ogon, a rekord n powstaje
  // w slocie (n+1+W)*Delta. Odczyt ?VAR zwraca wartość zatwierdzoną na końcu poprzedniego slotu
  // (#531, D1), więc krótszy ogon zmienia WARTOŚĆ rekordu, nie tylko opóźnienie - a przełącznik
  // RDB_OPT_* wolno zmieniać tylko to drugie. Tak samo przesuwa się chwila reguły DO SET na
  // przepisanym strumieniu lub za nim. Plan bez SET nie wystarcza jako warunek: ad hoc dołącza
  // RULE ... DO SET do strumienia planu w locie (D7), choć nowej VAR nie zadeklaruje. Dlatego
  // każda zadeklarowana VAR wyłącza regułę w całym planie.
  if (!coreInstance.variables.empty()) return {"OK"};

  auto findUniqueQueryIndex = [this](const std::string &id) {
    size_t found = coreInstance.size();
    for (size_t i = 0; i < coreInstance.size(); ++i) {
      if (coreInstance.at(i).id != id) continue;
      if (found != coreInstance.size()) return coreInstance.size();
      found = i;
    }
    return found;
  };

  auto matchTimeMove = [](const query &q, std::string &source, int &offset) {
    if (!q.isSubstrat || q.lProgram.size() != 2) return false;
    auto it = q.lProgram.begin();
    if (it->getCommandID() != PUSH_STREAM) return false;
    source = it->getStr_();
    ++it;
    if (it->getCommandID() != STREAM_TIMEMOVE || !std::holds_alternative<int>(it->getVT())) return false;
    offset = std::get<int>(it->getVT());
    return offset >= 0;
  };

  auto matchesHash = [](const query &q, const std::string &left, const std::string &right) {
    if (q.lProgram.size() != 3) return false;
    auto it = q.lProgram.begin();
    if (it->getCommandID() != PUSH_STREAM || it->getStr_() != left) return false;
    ++it;
    if (it->getCommandID() != PUSH_STREAM || it->getStr_() != right) return false;
    ++it;
    return it->getCommandID() == STREAM_HASH;
  };

  // Liczba OBCYCH odwołań do strumienia. Musi obejmować programy pól, bo
  // przekierowanie odwołań jest punktowe (zmienia się wyłącznie dopasowane
  // zapytanie), więc substrat wolno usunąć dopiero, gdy nie używa go już nikt -
  // a odwołanie potrafi siedzieć wyłącznie w PUSH_ID/PUSH_ID2 programu pola.
  // Odwołania własne są pomijane: każdy substrat czyta sam siebie w programie
  // pola i bez tego wyłączenia żaden nie zostałby nigdy uznany za osierocony.
  auto countConsumers = [this](const std::string &name) {
    size_t count = 0;
    for (const auto &q : coreInstance) {
      if (q.id == name) continue;
      for (const auto &tok : q.lProgram)
        if (tok.getCommandID() == PUSH_STREAM && tok.getStr_() == name) ++count;
      for (const auto &f : q.lSchema)
        for (const auto &tok : f.lProgram) {
          if (tok.getCommandID() == PUSH_ID && std::get<std::pair<std::string, int>>(tok.getVT()).first == name) ++count;
          if (tok.getCommandID() == PUSH_ID2 && tok.getStr_().starts_with(name + "[")) ++count;
        }
    }
    return count;
  };

  auto schemasMatch = [](const query &a, const query &b) {
    if (a.lSchema.size() != b.lSchema.size()) return false;
    return std::equal(a.lSchema.begin(), a.lSchema.end(), b.lSchema.begin(), [](const field &left, const field &right) {
      return left.field_.rtype == right.field_.rtype && left.field_.rlen == right.field_.rlen &&
             left.field_.rarray == right.field_.rarray;
    });
  };

  bool optimized = false;
  bool changed   = true;
  while (changed) {
    changed = false;
    for (size_t queryIndex = 0; queryIndex < coreInstance.size(); ++queryIndex) {
      auto &q = coreInstance.at(queryIndex);
      // Wezel dzialajacego planu ma juz instancje, ktora czyta ze swoich zrodel. Warunki reguly potrafia zajsc dopiero
      // w drugiej kompilacji, bo namedSourceRefs_ nie zna odwolan zamienionych w pierwszej na numery slotow.
      if (q.isCompiled) continue;
      if (q.lProgram.size() != 3) continue;

      auto programIt = q.lProgram.begin();
      if (programIt->getCommandID() != PUSH_STREAM) continue;
      const std::string leftShiftName = programIt->getStr_();
      ++programIt;
      if (programIt->getCommandID() != PUSH_STREAM) continue;
      const std::string rightShiftName = programIt->getStr_();
      ++programIt;
      if (programIt->getCommandID() != STREAM_HASH || leftShiftName == rightShiftName) continue;

      const size_t leftShiftIndex  = findUniqueQueryIndex(leftShiftName);
      const size_t rightShiftIndex = findUniqueQueryIndex(rightShiftName);
      if (leftShiftIndex == coreInstance.size() || rightShiftIndex == coreInstance.size()) continue;

      std::string leftSource;
      std::string rightSource;
      int leftOffset  = 0;
      int rightOffset = 0;
      if (!matchTimeMove(coreInstance.at(leftShiftIndex), leftSource, leftOffset) ||
          !matchTimeMove(coreInstance.at(rightShiftIndex), rightSource, rightOffset))
        continue;

      const auto leftDeltaRaw  = coreInstance.getQuery(leftSource).rInterval;
      const auto rightDeltaRaw = coreInstance.getQuery(rightSource).rInterval;
      if (leftDeltaRaw <= 0 || rightDeltaRaw <= 0) continue;
      const boost::rational<std::int64_t> leftDelta(leftDeltaRaw.numerator(), leftDeltaRaw.denominator());
      const boost::rational<std::int64_t> rightDelta(rightDeltaRaw.numerator(), rightDeltaRaw.denominator());
      if (leftDelta * static_cast<std::int64_t>(leftOffset) != rightDelta * static_cast<std::int64_t>(rightOffset)) continue;

      const std::int64_t combinedOffset = static_cast<std::int64_t>(leftOffset) + rightOffset;
      if (combinedOffset > std::numeric_limits<int>::max()) continue;

      // Kopia przed ewentualnym push_back: dopisanie węzła unieważnia referencję q.
      const auto queryInterval = q.rInterval;

      const std::string hashName = composeStreamName(rightSource, leftSource, token(STREAM_HASH));
      // Uzytkownik nazwal ten wezel, choc bez reguly nie musi go byc w FROM - przepisanie wstawiloby go tam
      // i odwolanie, ktore ma dostac odmowe, przechodziloby tylko przy wlaczonym przelaczniku (#749).
      if (std::ranges::any_of(namedSourceRefs_ | std::views::values,
                              [&hashName](const auto &names) { return names.contains(hashName); }))
        continue;
      const bool hashNameExists =
          std::ranges::any_of(coreInstance, [&hashName](const query &candidate) { return candidate.id == hashName; });
      const size_t hashIndex = findUniqueQueryIndex(hashName);
      if (hashNameExists && hashIndex == coreInstance.size()) continue;
      if (hashNameExists) {
        // Ponownie użyć wolno wyłącznie substratu. Konwencja nazewnicza kompilatora
        // nie jest zarezerwowana dla nazw użytkownika, więc zapytanie publiczne może
        // nazywać się jak węzeł przeplotu i mieć program {PUSH X, PUSH Y, STREAM_HASH}.
        // Jego wyjściem jest wtedy projekcja, a nie surowy przeplot - a schemasMatch
        // porównuje tylko typy, długości i liczności pól, więc projekcja zgodna
        // typowo, lecz o innej kolejności pól przechodzi tę kontrolę.
        if (!coreInstance.at(hashIndex).isSubstrat || !matchesHash(coreInstance.at(hashIndex), leftSource, rightSource) ||
            coreInstance.at(hashIndex).rInterval != queryInterval ||
            !schemasMatch(coreInstance.at(hashIndex), coreInstance.at(leftShiftIndex)))
          continue;
      } else {
        // Węzeł przeplotu powstaje jako NOWY element planu. Dawniej reguła
        // przemianowywała substrat A>i w miejscu i przekierowywała wszystkie
        // odwołania globalnie - poprawne wyłącznie dlatego, że wcześniejszy
        // strażnik dopuszczał dokładnie jednego konsumenta. Ten strażnik był
        // zarazem warunkiem "brak współdzielenia", więc wyłączał regułę dokładnie
        // w planach wielozapytaniowych. Mutacja w miejscu bez niego psuje plan,
        // w którym A>i karmi także konsumenta niepasującego do wzorca reguły.
        query hashQuery          = coreInstance.at(leftShiftIndex);
        hashQuery.id             = hashName;
        hashQuery.rInterval      = queryInterval;
        hashQuery.isSubstrat     = true;
        hashQuery.isCompiled     = false;
        hashQuery.fromExpression = composeFromExpression(fromExpressionOf(coreInstance, rightSource),
                                                         fromExpressionOf(coreInstance, leftSource), token(STREAM_HASH));
        hashQuery.lProgram       = {
            token(PUSH_STREAM, leftSource),
            token(PUSH_STREAM, rightSource),
            token(STREAM_HASH),
        };
        // Kopia niesie odwołanie programu pola do starej nazwy - przenieść je na nową.
        retargetSchemaReferences(hashQuery, leftShiftName, hashName);
        coreInstance.push_back(hashQuery);  // unieważnia referencje do elementów qTree
      }

      // Przekierowanie jest punktowe: zmienia się wyłącznie dopasowane zapytanie.
      // Pozostali konsumenci substratów przesunięć zachowują swoje odwołania.
      // Obok drzewa FROM trzeba przenieść także schemat - przy SELECT * pola
      // dopasowanego zapytania odwołują się do substratów przesunięć przez
      // PUSH_ID2, a po przepisaniu ich źródłem jest węzeł przeplotu.
      auto &matched = coreInstance.at(queryIndex);
      if (combinedOffset == 0)
        matched.lProgram = {token(PUSH_STREAM, hashName)};
      else
        matched.lProgram = {
            token(PUSH_STREAM, hashName),
            token(STREAM_TIMEMOVE, static_cast<int>(combinedOffset)),
        };
      retargetSchemaReferences(matched, leftShiftName, hashName);
      retargetSchemaReferences(matched, rightShiftName, hashName);

      // Substrat przesunięcia znika dopiero, gdy stracił ostatniego konsumenta.
      const bool leftOrphaned  = countConsumers(leftShiftName) == 0;
      const bool rightOrphaned = countConsumers(rightShiftName) == 0;
      if (leftOrphaned || rightOrphaned) {
        auto removed = std::ranges::remove_if(coreInstance, [&](const query &candidate) {
          return !candidate.isCompiled &&
                 ((leftOrphaned && candidate.id == leftShiftName) || (rightOrphaned && candidate.id == rightShiftName));
        });
        coreInstance.erase(removed.begin(), removed.end());
      }
      rdb::probe::onRewriteR1();
      optimized = true;
      changed   = true;
      break;
    }
  }
  if (optimized) coreInstance.topologicalSort();
  return {"OK"};
}

namespace {
std::optional<int> inputSlotOfReference(const query &q, const std::map<std::string, fromBlock> &fromBlocks,
                                        const std::string &streamId, int flatIndex);
}  // namespace

/// Slot rekordu wejsciowego dla kazdego odwolania z listy SELECT, w kolejnosci zapisu; nullopt, gdy nazwy nie ma
/// w FROM.
std::vector<std::optional<int>> compiler::referencedInputSlots(query &q) {
  const auto blocks = sourceBlocksInFrom(q);
  std::vector<std::optional<int>> slots;
  for (const auto &f : q.lSchema)
    for (const auto &t : f.lProgram) {
      if (t.getCommandID() != PUSH_ID) continue;
      const auto &[stream, index] = std::get<std::pair<std::string, int>>(t.getVT());
      slots.push_back(inputSlotOfReference(q, blocks, stream, index));
    }
  return slots;
}

/// Czy strumien uzytkownika moze zajac miejsce substratu o tym samym programie FROM (#745).
///
/// Rowne FROM i rowne typy pol nie wystarczaja: substrat oddaje rekord FROM bez zmian, a strumien uzytkownika to,
/// co stoi na jego liscie SELECT. Musi wiec byc kopia pole w pole. Nie moze tez trzymac krotszej historii, bo
/// konsument substratu siegalby po rekordy skasowane przez RETENTION, o ktorym jego zapytanie nic nie mowi.
///
/// Kopia takze nie wystarcza, bo zastapienie zmienia zasieg nazw: przez substrat widac jego zrodla
/// (collectSourceBlocks()), a przez strumien uzytkownika nie. `src[0]` przy `FROM (src>1)+(src>2)` przeszloby
/// na drugi skladnik sumy, a `m[0]` przy `FROM (src>1)+(m>2)` na pierwszy. Zastapienie jest wiec probowane na kopii
/// planu i odpada, gdy choc jedno odwolanie czytaloby inny slot.
bool compiler::canReplaceSubstrat(const query &substrat, query &user) {
  const auto kept = [this](const query &q) {
    return recordsKeptByRetention(q.storageType(), q.retention.noRetention() ? defaultRetention_ : q.retention);
  };
  if (kept(user) < kept(substrat)) return false;

  const bool readsOnly = std::ranges::all_of(
      user.lSchema, [](const field &f) { return f.lProgram.size() == 1 && f.lProgram.front().getCommandID() == PUSH_ID; });
  if (!readsOnly) return false;
  int position = 0;
  for (const auto &slot : referencedInputSlots(user))
    if (slot != position++) return false;

  qTree replaced = coreInstance;
  compiler trial(replaced);
  trial.replaceStreamReferences(substrat.id, user.id);
  return std::ranges::equal(coreInstance, replaced, [&](query &before, query &after) {
    return referencedInputSlots(before) == trial.referencedInputSlots(after);
  });
}

std::string compiler::deduplicateSubstrats() {
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto it = coreInstance.begin(); it != coreInstance.end(); ++it) {
      if (!it->isSubstrat) continue;

      for (auto it2 = coreInstance.begin(); it2 != coreInstance.end(); ++it2) {
        if (it2 == it) continue;
        // Wezel skompilowany wczesniej liczy juz w dzialajacym planie. Zastapiony - zabralby konsumentom historie;
        // podstawiony pod nowe zapytanie - moze miec za krotki pierscien albo niesc wyrazenia zamiast rekordu FROM
        // (substrat z shareEquivalentSelectComputations()). Powtorzonego podwyrazenia tu nie ma: nie powstaje dla niego
        // drugi wezel (extractIntermediateStreams()).
        if (it->isCompiled || it2->isCompiled) continue;
        if (it2->rInterval != it->rInterval) continue;
        if (it2->lProgram.size() != it->lProgram.size()) continue;
        if (it2->lSchema.size() != it->lSchema.size()) continue;

        bool progMatch = std::equal(it->lProgram.begin(), it->lProgram.end(), it2->lProgram.begin(), [](token &a, token &b) {
          return a.getCommandID() == b.getCommandID() && a.getVT() == b.getVT();
        });
        if (!progMatch) continue;

        bool schemaMatch =
            std::equal(it->lSchema.begin(), it->lSchema.end(), it2->lSchema.begin(), [](const field &a, const field &b) {
              return a.field_.rtype == b.field_.rtype && a.field_.rlen == b.field_.rlen && a.field_.rarray == b.field_.rarray;
            });
        if (!schemaMatch) continue;
        if (!it2->isSubstrat && !canReplaceSubstrat(*it, *it2)) continue;

        const std::string oldName = it->id;
        const std::string newName = it2->id;
        replaceStreamReferences(oldName, newName);

        coreInstance.erase(it);
        changed = true;
        break;
      }
      if (changed) break;
    }
  }
  return {"OK"};
}

/// Dwa substraty o rownej nazwie musza miec rowny program - inaczej plan ma niejednoznaczne
/// odwolanie.
///
/// Duplikat nazwy jest tu stanem NORMALNYM i przejsciowym: extractIntermediateStreams()
/// wydziela wezel osobno dla kazdego zapytania, wiec dwa identyczne okna nad tym samym
/// zrodlem daja dwa wezly o tej samej nazwie, a scala je dopiero deduplicateSubstrats().
/// Przy RDB_OPT_DEDUP_SUBSTRATES=OFF zostaja rozdzielone do konca kompilacji. Dlatego
/// sprawdzenie pyta o ROWNOSC PROGRAMU, nie o unikalnosc nazwy, i stoi POZA `#if` - jest
/// kontrola poprawnosci, a nie optymalizacja.
///
/// Nazwy substratu nie moze tez nosic strumien uzytkownika ani deklaracja: wyszukanie po nazwie
/// trafia wtedy w jeden z dwoch wezlow i cudze zapytanie czyta nie te dane (#747). Konwencja
/// nazewnicza kompilatora nie jest jednak zarezerwowana. Zapytanie publiczne WOLNO nazwac
/// `STREAM_HASH_CA_CB`, dopoki w tym planie nie powstaje taki substrat, a
/// factorMatchedHashTimeMoves() z zajeta nazwa po prostu nie sklada faktoryzacji (przypadek
/// `collide_user` w macierzy ablacyjnej).
///
/// Dwie definicje uzytkownika o jednej nazwie sa bledem takze przy rownych programach (#763): dalsze przebiegi
/// znajduja po nazwie tylko jedna z nich, wiec druga po cichu nie dzialala. Dyrektywy strumieniami nie sa.
///
/// Nazwy z podkresleniami tez koliduja: A_B + C oraz A + B_C tworza STREAM_ADD_A_B_C.
/// To blad planu, osiagalny rowniez przez ad hoc. Kontrola musi stac przed pierwszym
/// topologicalSort(), ktory identyfikuje wezly po id i zgubilby drugi program (#474).
std::string compiler::validateSubstratNameUniqueness() {
  std::map<std::string, const query *> seen;
  for (const auto &candidate : coreInstance) {
    if (candidate.isCompilerDirective()) continue;
    const auto [it, inserted] = seen.emplace(candidate.id, &candidate);
    if (inserted) continue;

    const query &first = *it->second;
    if (first.isSubstrat != candidate.isSubstrat)
      return std::format("Stream name '{}' is also the name of an intermediate stream of this plan; rename the stream",
                         candidate.id);
    if (!candidate.isSubstrat)
      return std::format("Stream '{}' is defined more than once in this plan; rename one of the definitions", candidate.id);
    const bool progMatch =
        first.lProgram.size() == candidate.lProgram.size() &&
        std::equal(first.lProgram.begin(), first.lProgram.end(), candidate.lProgram.begin(), [](const token &a, const token &b) {
          return a.getCommandID() == b.getCommandID() && a.getVT() == b.getVT();
        });
    if (!progMatch) return std::format("Substrate name '{}' denotes two different programs", candidate.id);
  }
  return {"OK"};
}

std::string compiler::shareEquivalentSelectComputations() {
  // Współdziel tylko kosztowne programy pól. Publiczne SELECT-y pozostają
  // osobnymi strumieniami, dzięki czemu zachowują storage, reguły i deskryptory.
  auto substratType = std::string(coreInstance.exists(":DEFAULT") ? "MEMORY" : "DEFAULT");
  auto directiveIt  = std::ranges::find_if(coreInstance, [](const query &qry) { return qry.id == ":SUBSTRAT"; });
  if (directiveIt != coreInstance.end()) substratType = directiveIt->filename;
  std::ranges::transform(substratType, substratType.begin(), ::toupper);

  // Wydruk diagnostyczny gubi typ, precyzję i granice napisów. Klucz zachowuje
  // każdą instrukcję, a liczby zmiennoprzecinkowe porządkuje po bitach (także ±0 i NaN).
  struct tokenKey {
    command_id command;
    rdb::descFldVT value;

    bool operator<(const tokenKey &other) const {
      if (command != other.command) return command < other.command;
      if (value.index() != other.value.index()) return value.index() < other.value.index();
      if (const auto *v = std::get_if<float>(&value))
        return std::bit_cast<std::uint32_t>(*v) < std::bit_cast<std::uint32_t>(std::get<float>(other.value));
      if (const auto *v = std::get_if<double>(&value))
        return std::bit_cast<std::uint64_t>(*v) < std::bit_cast<std::uint64_t>(std::get<double>(other.value));
      return value < other.value;
    }
  };

  struct fromKey {
    enum class Kind : std::uint8_t { add, program, source };
    Kind kind;
    std::vector<tokenKey> program;
    std::vector<fromKey> inputs;
    // Opisują zapis w tym zapytaniu, więc nie wchodzą do porównania.
    int width    = 0;      // liczba slotów, które węzeł zajmuje w rekordzie konsumenta
    bool swapped = false;  // składniki sumy stoją w `inputs` odwrotnie niż w zapytaniu

    bool operator<(const fromKey &other) const {
      return std::tie(kind, program, inputs) < std::tie(other.kind, other.program, other.inputs);
    }
  };

  using fieldKey  = std::tuple<rdb::descFld, int, int, std::vector<tokenKey>>;
  using selectKey = std::tuple<boost::rational<int>, fromKey, std::vector<fieldKey>>;

  // Slot rekordu FROM po zamianach składników zrobionych w kluczu. Przy równych kluczach FROM równe pozycje znaczą to samo
  // pole, a sama nazwa strumienia nie: wskazuje jego pierwsze wystąpienie, które zależy od kolejności składników (#766).
  auto canonicalSlot = [](auto &&self, const fromKey &node, int slot) -> int {
    if (node.kind != fromKey::Kind::add) return node.inputs.size() == 1 ? self(self, node.inputs.front(), slot) : slot;
    const auto &left   = node.inputs[node.swapped ? 1 : 0];
    const auto &right  = node.inputs[node.swapped ? 0 : 1];
    const bool inLeft  = slot < left.width;
    const int position = inLeft ? self(self, left, slot) : self(self, right, slot - left.width);
    return inLeft != node.swapped ? position : node.inputs.front().width + position;
  };

  auto queryKey = [&](query &qry) -> std::optional<selectKey> {
    if (qry.isDeclaration() || qry.isCompilerDirective() || qry.isSubstrat || qry.lSchema.empty()) return std::nullopt;
    if (restrictSelectSharing_ && !selectSharingScope_.contains(qry.id)) return std::nullopt;
    // Indeks WINDOW_* ma znaczenie tylko w tabeli grup danego zapytania.
    if (!qry.windowGroups.empty()) return std::nullopt;

    bool hasAdd = false;
    std::set<std::string> visiting;
    // `reorderable`: nad węzłem stoją tylko operatory, które oddają sloty operandu bez zmian. Pod przeplotem, oknem
    // i reduktorem kolejność składników sumy zostaje, bo pole konsumenta może jej nie pokazać: `*` nad `(a+b)#(c+d)`
    // nazywa pola wyłącznie według lewej składowej (#766).
    auto fromTree = [&](auto &&self, const query &node, bool reorderable) -> std::optional<fromKey> {
      if (!visiting.insert(node.id).second) return std::nullopt;
      fromKey key{.kind = fromKey::Kind::program, .program = {}, .inputs = {}};
      const bool childReorderable =
          reorderable && !synthesizesOperandSchema(node) &&
          std::ranges::none_of(node.lProgram, [](const token &t) { return t.getCommandID() == STREAM_HASH; });
      for (const auto &item : node.lProgram) {
        if (item.getCommandID() != PUSH_STREAM) {
          key.program.emplace_back(item.getCommandID(), item.getVT());
          continue;
        }
        // Każdemu PUSH_STREAM odpowiada kolejne wejście. Nazwę substratu
        // zastępuje jego program, a publiczne źródło rozpoznajemy po nazwie.
        key.program.emplace_back(PUSH_STREAM, std::monostate{});
        auto &source = coreInstance.getQuery(item.getStr_());
        if (source.isSubstrat) {
          auto child = self(self, source, childReorderable);
          if (!child) return std::nullopt;
          key.inputs.push_back(std::move(*child));
        } else {
          key.inputs.push_back({fromKey::Kind::source, {{PUSH_STREAM, item.getVT()}}, {}});
        }
        key.inputs.back().width = source.descriptorStorage().flatElementCount();
      }
      visiting.erase(node.id);

      if (key.program.size() == 3 && key.inputs.size() == 2 && key.program.back().command == STREAM_ADD) {
        hasAdd   = true;
        key.kind = fromKey::Kind::add;
#if RDB_OPT_COMMUTATIVE_ADD
        // Zamieniamy tylko dzieci tego węzła. Inne grupowanie może zmienić harmonogram.
        if (reorderable && key.inputs[1] < key.inputs[0]) {
          std::swap(key.inputs[0], key.inputs[1]);
          key.swapped = true;
          rdb::probe::onRewriteR2(node.id);
        }
#endif
      }
      return key;
    };

    auto from = fromTree(fromTree, qry, true);
    if (!from || !hasAdd) return std::nullopt;

    const auto blocks = sourceBlocksInFrom(qry);
    std::vector<fieldKey> fields;
    fields.reserve(qry.lSchema.size());
    for (const auto &item : qry.lSchema) {
      std::vector<tokenKey> program;
      program.reserve(item.lProgram.size());
      for (const auto &fieldToken : item.lProgram) {
        switch (fieldToken.getCommandID()) {
          case PUSH_ID1:
          case PUSH_ID2:
          case PUSH_ID3:
          case PUSH_ID4:
          case PUSH_ID5:
          case PUSH_IDX:
          case PUSH_TSCAN:
            return std::nullopt;
          case PUSH_ID: {
            const auto &[stream, slot] = std::get<std::pair<std::string, int>>(fieldToken.getVT());
            // Nazwy własnej zapytania w blokach nie ma, a obcą spoza FROM zgłasza localizeFieldOffsets().
            const auto block = blocks.find(stream);
            if (block == blocks.end()) return std::nullopt;
            program.emplace_back(PUSH_ID, canonicalSlot(canonicalSlot, *from, block->second.offset + slot));
            break;
          }
          default:
            break;
        }
        program.emplace_back(fieldToken.getCommandID(), fieldToken.getVT());
      }
      fields.emplace_back(item.field_.rtype, item.field_.rlen, item.field_.rarray, std::move(program));
    }
    return selectKey{qry.rInterval, std::move(*from), std::move(fields)};
  };

  std::map<selectKey, std::vector<std::string>> groups;
  for (auto &qry : coreInstance) {
    if (auto key = queryKey(qry)) groups[std::move(*key)].push_back(qry.id);
  }

  bool changed = false;
  for (auto &group : groups) {
    auto &queryIds = group.second;
    if (queryIds.size() < 2) continue;
    std::ranges::sort(queryIds);

    const query representative = coreInstance.getQuery(queryIds.front());
    std::string sharedId       = "STREAM_SELECT_" + representative.id;
    for (int suffix = 2; coreInstance.exists(sharedId); ++suffix)
      sharedId = "STREAM_SELECT_" + representative.id + "_" + std::to_string(suffix);

    query shared = representative;
    shared.id    = sharedId;
    shared.filename.clear();
    shared.isDisposable = false;
    shared.isOneShot    = false;
    shared.isHold       = false;
    shared.isSubstrat   = true;
    shared.lRules.clear();
    shared.retention      = rdb::retention_t{.segments = 0, .capacity = 0};
    shared.policy         = std::make_pair(substratType, 1);
    shared.storage_policy = "DEFAULT";
    coreInstance.push_back(std::move(shared));

    for (const auto &queryId : queryIds) {
      auto &qry    = coreInstance.getQuery(queryId);
      int position = 0;
      for (auto &item : qry.lSchema) {
        item.lProgram = {token(PUSH_ID, std::make_pair(sharedId, position))};
        position += rdb::flatElementCount(item.field_);
      }
      qry.lProgram = {token(PUSH_STREAM, sharedId)};
    }
    changed = true;
  }

  if (!changed) return {"OK"};

  eraseUnreferencedSubstrats();
  coreInstance.topologicalSort();
  return {"OK"};
}

/// Pole schematu, po które sięga PUSH_ID - nazwa strumienia i PŁASKI indeks.
///
/// Indeks w PUSH_ID liczy ELEMENTY, nie pozycje w schemacie. Pole zadeklarowane jako
/// `a INTEGER[4]` zajmuje cztery kolejne indeksy pod JEDNĄ pozycją lSchema, a pola
/// konfiguracyjne deskryptora nie zajmują żadnego. Odwzorowanie wprost po pozycji w liście
/// zgadza się więc tylko dla schematów złożonych wyłącznie ze skalarów; dla
/// `DECLARE f FLOAT[4], n INTEGER` indeks 1 to `f[1]` (FLOAT), a nie `n` (INTEGER) - czyli typ
/// wychodził NIE TEN, a nie tylko „nieznany".
///
/// Reguła płaskiego indeksu musi być TA SAMA, co w Descriptor::rebuildFieldMappings(), bo to
/// ona rządzi odczytem w payload::getItemVT: STRING zajmuje jeden indeks, pozostałe rarray.
std::optional<rdb::rField> compiler::sourceFieldAt(const std::string &streamId, const int flatIndex) const {
  auto source = std::ranges::find_if(coreInstance, [&streamId](const query &q) { return q.id == streamId; });
  if (source == coreInstance.end() || flatIndex < 0) return std::nullopt;

  int remaining = flatIndex;
  for (const auto &item : source->lSchema) {
    const auto type = item.field_.rtype;
    // Pola konfiguracyjne deskryptora (TYPE, REF, RETENTION, RETMEMORY) nie są wartościami
    // wyrażeń i nie zajmują indeksów płaskich - Descriptor pomija je tak samo.
    if (type == rdb::TYPE || type == rdb::REF || type == rdb::RETENTION || type == rdb::RETMEMORY) continue;
    const int flatCount = rdb::flatElementCount(item.field_);
    if (remaining < flatCount) return item.field_;
    remaining -= flatCount;
  }
  return std::nullopt;
}

/// Scala parę [PUSH_ID pola, WINDOW_*] w jeden token z indeksem grupy okna.
///
/// Po tym przebiegu WINDOW_* jest bezargumentowym LIŚCIEM programu: nie zdejmuje niczego ze
/// stosu i kładzie gotową wartość okna. Dzięki temu późniejsze przebiegi - upraszczanie
/// wyrażeń, współdzielenie obliczeń, lokalizacja offsetów - widzą go jako zwykły operand
/// i nie muszą o oknach wiedzieć. W szczególności PUSH_ID okna MUSI zniknąć przed
/// localizeFieldOffsets(), bo tamten przebieg przepisuje offsety na bufor wejściowy
/// konsumenta, a okno adresuje sloty ŹRÓDŁA.
///
/// Grupy są tabelą ZAPYTANIA (query::windowGroups), więc `MIN(cells:10)`
/// i `MAX(cells:10)` w jednej liście SELECT dzielą jedno przejście po oknie.
///
/// Przebieg jest IDEMPOTENTNY: zapytanie z niepustą tabelą grup jest już rozwiązane
/// i zostaje nietknięte. Jest to wymóg, nie ozdoba - executorsm::getAdHoc() kompiluje żywy
/// plan po raz drugi, żeby dołączyć do niego zapytanie ad hoc, więc ten przebieg z całą
/// pewnością zobaczy zapytania rozwiązane w poprzednim przebiegu. Zapytanie rozwiązane ma
/// już własną, spójną tabelę grup i nic w nim nie wymaga poprawki.
///
/// Etapu NIE da się rozpoznać po samym tokenie: szerokość okna i indeks grupy są oba zwykłym
/// `int`. Dlatego rozstrzyga tabela grup - pusta znaczy „nierozwiązane", a przebieg albo
/// wypełnia ją w całości, albo zwraca błąd i kompilacja się kończy.
std::string compiler::resolveWindowAggregates() {
  for (auto &q : coreInstance) {
    if (!q.windowGroups.empty()) continue;

    // `q.id[k]` na liście pól znaczy „slot k MOJEGO payloadu wejściowego" - tak samo, jak po
    // localizeFieldOffsets() znaczy je każde odwołanie do pola. Dla okna to jednak za mało:
    // okno musi wskazać strumień, którego HISTORIĘ czyta, a własnej historii konsument w tym
    // miejscu nie ma - jego rekord dopiero powstaje. Bez tej podmiany `MIN(w[0] : 2)` zakładało
    // grupę nad strumieniem `w`, czyli czytało wyjście, które właśnie liczy, zamiast wejścia.
    //
    // FROM jest tu POJEDYNCZYM odwołaniem do strumienia - pilnuje tego resolveStreamIntervals(),
    // zanim ten przebieg ruszy - więc podmiana jest jednoznaczna i `MIN(a[0]:2)`, `MIN(src[0]:2)`
    // oraz `MIN(w[0]:2)` opisują jedno i to samo okno.
    const std::string fromStream =
        (q.lProgram.size() == 1 && q.lProgram.front().getCommandID() == PUSH_STREAM) ? q.lProgram.front().getStr_() : "";

    // Indeks grupy o zadanym kształcie W TYM zapytaniu; zakłada nową, gdy jeszcze nie było.
    auto groupIndexFor = [&q](const windowGroup &shape) {
      for (size_t i = 0; i < q.windowGroups.size(); ++i)
        if (q.windowGroups[i].sameAs(shape)) return static_cast<int>(i);
      q.windowGroups.push_back(shape);
      return static_cast<int>(q.windowGroups.size() - 1);
    };

    // Warunek reguły jest wyliczany osobnym wywołaniem ewaluatora, poza ścieżką pól, więc
    // okna tam nie sięgają. Gramatyka na taki zapis pozwala (`logic` schodzi do `term`),
    // dlatego odrzucamy go tutaj, a nie milczeniem.
    for (const auto &r : q.lRules) {
      for (const auto &t : r.condition)
        if (isWindowAggregate(t.getCommandID()))
          return "Stream '" + q.id + "' uses a window aggregate in a RULE condition, which is not supported";
      for (const auto &t : r.setValue)
        if (isWindowAggregate(t.getCommandID()))
          return "Stream '" + q.id + "' uses a window aggregate in DO SET of rule '" + r.name + "', which is not supported";
    }

    for (auto &f : q.lSchema) {
      bool fieldHasWindow = false;

      // Praca na wektorze, bo argument okna jest ZAKRESEM pozycji, a nie jednym tokenem:
      // parser zapisal w tokenie poczatek podprogramu argumentu, koncem jest sam token okna.
      std::vector<token> prog(f.lProgram.begin(), f.lProgram.end());

      std::vector<std::pair<size_t, std::pair<int, int>>> windows;
      for (size_t i = 0; i < prog.size(); ++i) {
        if (!isWindowAggregate(prog[i].getCommandID())) continue;
        const auto *shape = std::get_if<std::pair<int, int>>(&prog[i].getVT());
        if (shape == nullptr) return "Stream '" + q.id + "' has a malformed window aggregate token";
        windows.emplace_back(i, *shape);
      }

      // Zagniezdzenie odrzucamy PRZED jakakolwiek zmiana programu: znaczniki argumentow sa
      // pozycjami w TYM programie, a po pierwszym wycieciu wewnetrzne przestaja cokolwiek
      // znaczyc. Okno w oknie i tak jest nie do policzenia - historia zrodla trzyma jego
      // rekordy, a nie wyniki innego okna nad nimi.
      for (const auto &[pos, shape] : windows) {
        if (shape.second < 0 || std::cmp_greater_equal(shape.second, pos)) {
          return "Stream '" + q.id + "' has a window aggregate without an argument";
        }
        for (auto i = static_cast<size_t>(shape.second); i < pos; ++i)
          if (isWindowAggregate(prog[i].getCommandID()))
            return "Stream '" + q.id + "' nests one window aggregate inside another, which is not supported";
      }

      // Od KONCA: wyciecie argumentu przesuwa wylacznie pozycje za nim, wiec znaczniki okien
      // stojacych wczesniej pozostaja wazne.
      for (auto &window : windows | std::views::reverse) {
        const size_t pos    = window.first;
        const int width     = window.second.first;
        const auto argStart = static_cast<size_t>(window.second.second);

        std::list<token> argument(prog.begin() + static_cast<std::ptrdiff_t>(argStart),
                                  prog.begin() + static_cast<std::ptrdiff_t>(pos));

        windowGroup shape;
        shape.width = width;

        // Zrodlo okna wyznaczaja odwolania argumentu i musi byc JEDNO: okno siega po historie
        // strumienia, a historii zlaczenia nikt nie przechowuje.
        //
        // TYPU wartosci ten przebieg juz NIE ustala. Do 2026-09-11 bral go z NAJSZERSZEGO
        // pola, po ktore argument siega - regula trafna dla golego pola i myląca dla
        // wyrazenia (`MIN(to_double(k) : 5)` nad polem INTEGER dawalo RATIONAL, bo funkcji
        // nie widziala). Teraz typ argumentu liczy inferFieldShapes() z CALEGO programu
        // argumentu i przepuszcza go przez reductionResultField() - w punkcie stalym, bo typ
        // pola zrodlowego moze sam jeszcze czekac na ustalenie.
        bool anyReference(false);
        for (auto &t : argument) {
          if (t.getCommandID() == PUSH_VAL && std::holds_alternative<std::string>(t.getVT())) {
            return "Stream '" + q.id + "' aggregates a window over a text expression; window aggregates are arithmetic";
          }
          if (t.getCommandID() != PUSH_ID) continue;
          const auto *ref = std::get_if<std::pair<std::string, int>>(&t.getVT());
          if (ref == nullptr) return "Stream '" + q.id + "' has a malformed field reference in a window aggregate";

          const int slot = ref->second;
          // Odwolanie wlasna nazwa wskazuje payload WEJSCIOWY - normalizujemy je do strumienia
          // z FROM, zeby wszystkie trzy zapisy tego samego okna trafily w jedna grupe.
          std::string refSource = (ref->first == q.id) ? fromStream : ref->first;
          if (refSource.empty()) {
            return "Stream '" + q.id + "' aggregates a window over its own name, but its FROM clause is not a single stream";
          }
          if (refSource != ref->first) t = token(t.getCommandID(), std::make_pair(refSource, slot));

          if (anyReference && shape.source != refSource) {
            return "Stream '" + q.id + "' aggregates a window over an expression mixing streams '" + shape.source + "' and '" +
                   refSource + "'; a window reads the history of ONE stream";
          }
          if (!coreInstance.exists(refSource)) {
            return "Stream '" + q.id + "' aggregates a window over unknown stream '" + refSource + "'";
          }
          const auto field = sourceFieldAt(refSource, slot);
          if (!field.has_value()) {
            return "Stream '" + q.id + "' aggregates a window over slot " + std::to_string(slot) + " of '" + refSource +
                   "', which has no such slot";
          }
          if (field->rtype == rdb::STRING) {
            return "Stream '" + q.id + "' aggregates a window over STRING field '" + field->rname + "' of '" + refSource +
                   "'; window aggregates are arithmetic";
          }
          shape.source = refSource;
          shape.slot   = slot;
          anyReference = true;
        }
        if (!anyReference) {
          return "Stream '" + q.id +
                 "' aggregates a window over an expression that reads no field; a window needs a stream to look back on";
        }
        // Numer rekordu okna liczy sie w takcie strumienia z FROM i tylko jego historie powieksza
        // computeRequiredCapacities(). Do #757 okno nad innym strumieniem planu konczylo proces na zbyt krotkiej
        // historii albo dawalo NULL, chyba ze wydluzylo ja inne zapytanie.
        if (shape.source != fromStream) return outsideFromRefusal(q.id, shape.source);

        // Gole pole idzie szybka sciezka: bez programu, bez ewaluatora, odczyt slotu wprost.
        if (argument.size() > 1) {
          shape.slot    = 0;
          shape.program = std::move(argument);
        }

        // `valueType` zostaje na wartosci domyslnej struktury; wypelni je inferFieldShapes().
        // Dzieki temu grupy o jednym ksztalcie (zrodlo, szerokosc, program) scalaja sie tutaj
        // NIEZALEZNIE od typu - a typ i tak wyjdzie im ten sam, bo liczy sie z tego programu.
        const int groupIndex = groupIndexFor(shape);
        fieldHasWindow       = true;

        prog[pos] = token(prog[pos].getCommandID(), groupIndex);
        prog.erase(prog.begin() + static_cast<std::ptrdiff_t>(argStart), prog.begin() + static_cast<std::ptrdiff_t>(pos));
      }

      if (fieldHasWindow) f.lProgram.assign(prog.begin(), prog.end());

      // TYPU POLA ten przebieg juz nie ustala. Do 2026-09-11 stala tu para regul lokalnych:
      // „nadpisz typem okna, jesli parser zostawil domyslny INTEGER" oraz wyjatek
      // `explicitIntegerCast`, rozpoznajacy koncowe `to_integer` po OSTATNIM tokenie programu.
      // Wyjatek zamykal `to_integer(AVG(t:12))` (pozycja 15 w paper-arXiv/debs/done/requested.md) i z zalozenia nie
      // siegal dalej: `to_integer(AVG(x:10)) + 1` konczy sie tokenem ADD, wiec wracal do
      // nadpisania i wychodzil jako RATIONAL (pozycja 16, granica 3). Obie reguly zastepuje
      // inferFieldShapes(), ktore czyta CALY program, a nie jego ostatni token.
    }
  }
  return {"OK"};
}

namespace {
/// Czy schemat wezla POWSTAJE PRZEZ KOPIE schematu operandu, a nie przez synteze.
///
/// Lista POZYTYWNA, tak samo i z tego samego powodu co w consumesTwoPrecedingTokens():
/// nowy operator jest domyslnie syntetyzujacy, wiec pominiecie go w tej liscie niczego nie
/// psuje. Kopiuja: `SELECT * FROM x` (sam PUSH_STREAM), `>N`, `-r`, `#`, `&`, `%` oraz `+`.
/// Syntetyzuja i dlatego NIE moga tu byc: reduktory MIN/MAX/AVG/SUMC oraz `@` - patrz
/// synthesizesOperandSchema().
bool copiesOperandSchema(const query &q) {
  if (q.lProgram.empty()) return false;
  if (q.lProgram.size() == 1) return q.lProgram.front().getCommandID() == PUSH_STREAM;
  switch (q.lProgram.back().getCommandID()) {
    case STREAM_TIMEMOVE:
    case STREAM_SUBTRACT:
    case STREAM_HASH:
    case STREAM_DEHASH_DIV:
    case STREAM_DEHASH_MOD:
    case STREAM_ADD:
      return true;
    default:
      return false;
  }
}

/// Czy schemat wezla SYNTETYZUJE operator FROM: okno `@` i reduktory MIN/MAX/AVG/SUMC.
///
/// Rekord wejsciowy takiego wezla (query::descriptorFrom) sklada sie ze slotow typu NAJSZERSZEGO
/// z rekordu zrodla - dla reduktora przepuszczonego przez reductionResultField(). Slot k wejscia
/// nie jest wiec ani polem k wyjscia, ani polem k zrodla. Lista pozytywna: descriptorFrom() zna
/// tylko te operatory.
bool synthesizesOperandSchema(const query &q) {
  if (q.lProgram.empty()) return false;
  switch (q.lProgram.back().getCommandID()) {
    case STREAM_AGSE:
    case STREAM_AVG:
    case STREAM_MAX:
    case STREAM_MIN:
    case STREAM_SUM:
      return true;
    default:
      return false;
  }
}

/// Slot rekordu wejsciowego (query::descriptorFrom), ktory odwolanie `streamId[k]` w programie POLA
/// zapytania `q` czyta w wykonaniu - albo nullopt, gdy `streamId` nie stoi w FROM.
///
/// localizeFieldOffsets() przepisuje odwolanie na slot `offset bloku + k` wedlug mapy
/// compiler::sourceBlocksInFrom(), a payload wejsciowy streamInstance buduje z descriptorFrom().
/// Pole k strumienia `streamId` ma ten sam ksztalt tylko wtedy, gdy blok jest KOPIA jego rekordu.
/// Tak nie jest dla wlasnej nazwy (slot wejscia, nie pole wyjscia), w wezle `@` i reduktora (typ
/// najszerszy albo z reductionResultField()) ani dla zrodla za substratem okna w FROM
/// (`c2[k]` przy `FROM c2@(1,3)+kf` to slot k okna, a `c2` ma jedno pole).
///
/// Jedna regula dla inferFieldShapes() i R3, zeby typ, ktory R3 widzi, byl typem z deskryptora.
/// Nie dotyczy warunkow regul (czytaja payload WYJSCIOWY) ani programow grup okien (czytaja
/// historie zrodla).
std::optional<int> inputSlotOfReference(const query &q, const std::map<std::string, fromBlock> &fromBlocks,
                                        const std::string &streamId, const int flatIndex) {
  if (streamId == q.id) return flatIndex;
  const auto block = fromBlocks.find(streamId);
  if (block == fromBlocks.end()) return std::nullopt;
  return block->second.offset + flatIndex;
}

/// Typ zmiennej VAR planu po indeksie z tokenu PUSH_VAR (#531) - typ wartosci z deklaracji (D4).
/// Jedno zrodlo dla inferFieldShapes(), checkRuleConditionShapes() i R3.
std::optional<rdb::descFld> variableType(const qTree &plan, const int index) {
  if (index < 0 || std::cmp_greater_equal(index, plan.variables.size())) return std::nullopt;
  return static_cast<rdb::descFld>(plan.variables[static_cast<size_t>(index)].initial.index());
}

std::optional<exprShape> variableShape(const qTree &plan, const int index) {
  const auto type = variableType(plan, index);
  if (!type.has_value()) return std::nullopt;
  return numericShape(*type);
}
}  // namespace

/// Ksztalt wyniku KAZDEGO pola SELECT - jeden przebieg wnioskowania dla calego planu.
///
/// Zastepuje cztery reguly lokalne, ktore do 2026-09-11 rozstrzygaly to pytanie kazda na
/// wlasna reke i zadna do konca (pozycja 16 w `paper-arXiv/debs/done/requested.md`):
///
///  * `propagateCopiedFieldShapes()` - przenosil ksztalt przez wezly kopiujace, ale
///    WYLACZNIE dla pol czytajacych wynik okna rekordowego. `SELECT source[0]` nad polem
///    `DOUBLE` zostawalo `INTEGER`, bo z oknem nie mialo nic wspolnego;
///  * `inferStringFieldTypes()` - osobny przebieg tylko dla `STRING`;
///  * nadpisanie typem okna i wyjatek `explicitIntegerCast` w `resolveWindowAggregates()`;
///  * rozpoznawanie `to_float`/`to_double` po OSTATNIM tokenie w `RQLParser::exitExpression()`.
///
/// Teraz ksztalt liczy `inferExpressionShape()` z CALEGO programu pola, odtwarzajac arytmetyke
/// `expressionEvaluator` na stosie typow - wraz z promocja `BYTE`, jawnymi konwersjami
/// w srodku wyrazenia i wynikiem okna. Reguly i ich uzasadnienie stoja w `expressionShape.hpp`.
///
/// **Punkt staly**, bo `qTree` jest tu posortowane po INTERWALE (resolveStreamIntervals),
/// a nie topologicznie: konsument potrafi stac przed swoim producentem, a ksztalt musi sie
/// przez plan przeniesc. Liczba rund ograniczona rozmiarem planu - dluzszego lancucha
/// zaleznosci niz liczba wezlow byc nie moze.
///
/// **Zakres.** Przebieg rusza wezly kopiujace schemat operandu (`copiesOperandSchema()`) i wezly
/// syntetyzujace go (`synthesizesOperandSchema()`: `@` i reduktory). W tych drugich odwolanie
/// w programie pola czyta slot rekordu wejsciowego, a nie pole zrodla - patrz
/// inputSlotOfReference(). Do 2026-09-14 wezly syntetyzujace byly pomijane, wiec jawna
/// lista pol (`SELECT w[0] FROM c@(1,2)` nad FLOAT, `SELECT a[0] FROM x.avg`) zostawala przy
/// domyslnym INTEGER z parsera i obcinala wartosc przy zapisie, podczas gdy `SELECT *` nad tym
/// samym wezlem mialo typ slotu.
///
/// **Deklaracje sa autorytatywne** i przebieg ich nie dotyka: `DECLARE` jest umowa z plikiem
/// zrodlowym, a nie wynikiem rachunku.
///
/// **Idempotentny.** Ksztalt liczy sie wylacznie z programu, wiec powtorna kompilacja zywego
/// planu (`executorsm::getAdHoc()`) wyprowadza dokladnie te same wartosci. Program zdazy sie
/// do tego czasu uproscic, ale `simplifyExpression()` jest zachowawcze typowo - regula C
/// odmawia usuniecia elementu neutralnego o innej reprezentacji niz podwyrazenie (patrz
/// `dropNeutralOperand`), wiec deskryptor nie zalezy ani od `RDB_OPT_SIMPLIFY_EXPRESSIONS`,
/// ani od tego, ktory to raz plan przechodzi przez kompilator.
std::string compiler::inferFieldShapes() {
  // Zapytanie biezaco wnioskowane i jego rekord FROM. Rekord liczony od nowa w kazdej rundzie,
  // bo typy zrodel moga sie miedzy rundami zmienic.
  const query *current = nullptr;
  rdb::Descriptor inputRecord;
  std::map<std::string, fromBlock> fromBlocks;
  auto shapeOfSlot = [](const std::optional<rdb::rField> &sourceField) -> std::optional<exprShape> {
    if (!sourceField.has_value()) return std::nullopt;
    // NULLTYPE i pola konfiguracyjne deskryptora zajmuja pozycje, ale nie sa wartosciami.
    if (sourceField->rtype > rdb::STRING) return std::nullopt;
    // Wpis zrodla o wielu slotach plaskich wchodzi do odczytu SLOTEM, wiec zostaje typ
    // i dlugosc, a krotnosc spada do jednego - ta sama regula co we flattenArrayFields().
    // `STRING[N]` jest jednym slotem i zachowuje `rarray = N`.
    const int arity = (rdb::flatElementCount(*sourceField) == 1) ? sourceField->rarray : 1;
    return exprShape{.rtype = sourceField->rtype, .rlen = sourceField->rlen, .rarray = arity};
  };
  // Program grupy okna czyta HISTORIE zrodla, wiec zawsze pole zrodla.
  auto shapeOfSourceField = [this, &shapeOfSlot](const std::string &streamId, const int flatIndex) -> std::optional<exprShape> {
    return shapeOfSlot(sourceFieldAt(streamId, flatIndex));
  };
  auto shapeOfField = [&](const std::string &streamId, const int flatIndex) -> std::optional<exprShape> {
    const auto slot = inputSlotOfReference(*current, fromBlocks, streamId, flatIndex);
    if (!slot.has_value()) return shapeOfSourceField(streamId, flatIndex);
    const auto position = inputRecord.flatIndexToDescriptorPosition(*slot);
    if (!position.has_value()) return std::nullopt;
    return shapeOfSlot(inputRecord[static_cast<size_t>(position->first)]);
  };
  auto shapeOfVariable = [this](const int index) { return variableShape(coreInstance, index); };

  for (std::size_t round = 0; round <= coreInstance.size(); ++round) {
    bool changed = false;
    for (auto &q : coreInstance) {
      if (q.isCompilerDirective() || q.isDeclaration()) continue;
      if (!copiesOperandSchema(q) && !synthesizesOperandSchema(q)) continue;
      current = &q;
      // Ksztalt zrodel mogl sie zmienic w poprzedniej rundzie - wejscie sprawdzamy przed KAZDYM
      // descriptorFrom() (A2 M11).
      if (const std::string input = checkInputRecord(q); input != "OK") return input;
      inputRecord = q.descriptorFrom(coreInstance);
      fromBlocks  = sourceBlocksInFrom(q);

      // NAJPIERW grupy okien, bo od ich typu zalezy ksztalt pol, ktore je czytaja.
      //
      // Typ wartosci wchodzacych do redukcji liczy sie z CALEGO programu argumentu -
      // `MIN(to_double(k) : 5)` nad polem INTEGER daje DOUBLE, a nie RATIONAL - i dopiero
      // ten typ idzie przez reductionResultField(), czyli te sama regule, ktora stosuja
      // reduktory strumieniowe i streamInstance::reduceRecordWindow().
      for (auto &g : q.windowGroups) {
        std::string windowRefusal;
        const auto argument = g.program.empty() ? shapeOfSourceField(g.source, g.slot) : [&] {
          const auto inferred = inferExpressionShape(g.program, shapeOfSourceField, {});
          if (inferred.rejected()) windowRefusal = inferred.reason;
          return inferred.resolved() ? std::optional<exprShape>{inferred.shape} : std::nullopt;
        }();
        if (!windowRefusal.empty()) return "Stream '" + q.id + "': " + windowRefusal;
        if (!argument.has_value()) continue;
        const auto [resultType, resultLen] = reductionResultField(argument->rtype, argument->rlen);
        if (g.valueType == resultType) continue;
        g.valueType = resultType;
        changed     = true;
      }

      auto shapeOfWindow = [&q](const int groupIndex) -> std::optional<exprShape> {
        if (groupIndex < 0 || std::cmp_greater_equal(groupIndex, q.windowGroups.size())) return std::nullopt;
        return numericShape(q.windowGroups[static_cast<size_t>(groupIndex)].valueType);
      };

      for (auto &f : q.lSchema) {
        const auto inferred = inferExpressionShape(f.lProgram, shapeOfField, shapeOfWindow, shapeOfVariable);
        // `rejected` jest JEDYNYM statusem, ktory konczy kompilacje: program jest poprawny
        // skladniowo i typ da sie policzyc, ale silnik wydalby zla WARTOSC. Patrz
        // rejectedIrrationalOverExact() w expressionShape.cpp.
        if (inferred.rejected()) return "Stream '" + q.id + "': " + inferred.reason;
        // `unknown` i `illTyped` znacza tu to samo dla kompilatora: pole zostaje przy ksztalcie,
        // ktory juz ma. Program bez wartosci (operand tekstowy pod `*`) ma polecic bledem
        // W WYKONANIU, dokladnie tam, gdzie lecial dotad.
        if (!inferred.resolved()) continue;
        const rdb::rField &current = f.field_;
        if (current.rtype == inferred.shape.rtype && current.rlen == inferred.shape.rlen &&
            current.rarray == inferred.shape.rarray)
          continue;
        f.field_.rtype  = inferred.shape.rtype;
        f.field_.rlen   = inferred.shape.rlen;
        f.field_.rarray = inferred.shape.rarray;
        changed         = true;
      }
      // Konkatenacja napisow poszerza pole dopiero tutaj (`txt[0]+txt[0]`). Kazda zmiana ksztaltu
      // jest sprawdzana, zanim nastepny wezel zbuduje z niej swoj rekord wejsciowy (A2 M11).
      if (const std::string shape = checkRecordShape(q, nullptr); shape != "OK") return shape;
    }
    if (!changed) break;
  }
  return {"OK"};
}

/// Ta sama bramka co w inferFieldShapes(), ale dla WARUNKOW REGUL.
///
/// Osobny przebieg, bo inferFieldShapes() ma zawezony zakres - rusza wylacznie wezly, ktorych
/// schemat kopiuje lub syntetyzuje operator FROM, i oglada `q.lSchema`, a nie `q.lRules`.
/// Warunek reguly wykonuje jednak DOKLADNIE ten sam expressionEvaluator, wiec bez tego
/// przebiegu `RULE ... WHEN Sqrt(m[0]) > 1` omijalby bramke i wracal do cichej zlej wartosci.
/// Tutaj zakresu nie zawezamy: pytanie „czy to sie policzy" nie zalezy od tego, czy wezel
/// syntetyzuje wlasny schemat.
///
/// Przebieg NIE ustala ksztaltow i niczego nie zapisuje - czyta tylko status `rejected`, a dla
/// akcji SET (#531) takze typ prawej strony, ktory musi byc typem zmiennej (D4). Stoi przed R3,
/// wiec odmowa nie zalezy od RDB_OPT_SIMPLIFY_EXPRESSIONS.
std::string compiler::checkRuleConditionShapes() {
  auto shapeOfField = [this](const std::string &streamId, const int flatIndex) -> std::optional<exprShape> {
    const auto sourceField = sourceFieldAt(streamId, flatIndex);
    if (!sourceField.has_value()) return std::nullopt;
    if (sourceField->rtype > rdb::STRING) return std::nullopt;
    const int arity = (rdb::flatElementCount(*sourceField) == 1) ? sourceField->rarray : 1;
    return exprShape{.rtype = sourceField->rtype, .rlen = sourceField->rlen, .rarray = arity};
  };
  auto shapeOfVariable = [this](const int index) { return variableShape(coreInstance, index); };

  for (const auto &q : coreInstance) {
    if (q.isCompilerDirective() || q.isDeclaration()) continue;

    auto shapeOfWindow = [&q](const int groupIndex) -> std::optional<exprShape> {
      if (groupIndex < 0 || std::cmp_greater_equal(groupIndex, q.windowGroups.size())) return std::nullopt;
      return numericShape(q.windowGroups[static_cast<size_t>(groupIndex)].valueType);
    };

    for (const auto &r : q.lRules) {
      const auto inferred = inferExpressionShape(r.condition, shapeOfField, shapeOfWindow, shapeOfVariable);
      if (inferred.rejected()) return "Stream '" + q.id + "' rule condition: " + inferred.reason;
      if (r.action != rule::SET) continue;

      // D4 (#531): prawa strona SET ma typ zmiennej z deklaracji, bez niejawnej konwersji. Typu,
      // ktorego nie da sie ustalic, nie przyjmujemy - zapis rzutowalby wtedy po cichu.
      const auto &variable = coreInstance.variables.at(r.setTarget);
      const auto expected  = static_cast<rdb::descFld>(variable.initial.index());
      const auto value     = inferExpressionShape(r.setValue, shapeOfField, shapeOfWindow, shapeOfVariable);
      if (value.rejected()) return "Stream '" + q.id + "' rule '" + r.name + "' DO SET: " + value.reason;
      const std::string where = r.setPosition + ": rule '" + r.name + "' on stream '" + q.id + "': DO SET ?" + variable.name;
      if (!value.resolved())
        return std::format("{} - the type of the expression cannot be determined; variable ?{} is {}", where, variable.name,
                           rdb::GetStringdescFld(expected));
      if (value.shape.rtype != expected || value.shape.rarray != 1) {
        // H4 (#546): typ wyrazenia, ktory zmienna moze miec, podpowiada jawna adnotacje deklaracji.
        const rdb::descFld actual = value.shape.rtype;
        const bool declarable =
            value.shape.rarray == 1 && (actual == rdb::INTEGER || actual == rdb::UINT || actual == rdb::FLOAT ||
                                        actual == rdb::DOUBLE || actual == rdb::RATIONAL);
        return std::format(
            "{} - expression is {}, but variable ?{} is {} (declared by VAR); no implicit conversion, use an "
            "explicit conversion function{}",
            where, rdb::GetStringdescFld(actual), variable.name, rdb::GetStringdescFld(expected),
            declarable ? std::format(" or declare VAR {} : {} = ...", variable.name, rdb::GetStringdescFld(actual)) : "");
      }
    }
  }

  return "OK";
}

/// R3 - uproszczenia algebraiczne w programach pól i w warunkach reguł.
///
/// Reguły i ich uzasadnienie są przy simplifyExpression() (exprSimplify.hpp); tutaj jest
/// tylko dostarczenie typów pól i obejście planu.
///
/// Miejsce w łańcuchu nie jest dowolne - przebieg musi stać MIĘDZY resolveFieldReferences()
/// a localizeFieldOffsets(). Wcześniej odwołania do pól są jeszcze nierozwiązane
/// (PUSH_ID1/PUSH_ID2/PUSH_ID3) i typu nie ma z czego odczytać; później PUSH_ID wskazuje
/// offset w LOKALNYM buforze wejściowym zapytania, więc nazwa strumienia źródłowego
/// przestaje prowadzić do schematu. Typ jest tu konieczny: reasocjacja stałych jest
/// niepoprawna dla FLOAT/DOUBLE i dla podwyrażeń o nieznanym typie.
///
/// Przed shareEquivalentSelectComputations(), bo porównujemy programy token po tokenie - kanoniczna
/// postać wyrażenia zwiększa liczbę wykrytych równoważności.
std::string compiler::simplifyFieldExpressions() {
  auto typeOfField = [this](const std::string &streamId, int fieldIndex) -> std::optional<rdb::descFld> {
    const auto sourceField = sourceFieldAt(streamId, fieldIndex);
    if (!sourceField.has_value()) return std::nullopt;
    // NULLTYPE zajmuje indeks, ale jego „typ" nie mówi nic o arytmetyce.
    if (sourceField->rtype > rdb::STRING) return std::nullopt;
    return sourceField->rtype;
  };
  auto typeOfVariable = [this](const int index) { return variableType(coreInstance, index); };

  for (auto &q : coreInstance) {
    if (q.isCompilerDirective()) continue;

    // Odwolanie w programie pola bierze typ z rekordu wejsciowego wedlug tej samej reguly co
    // w inferFieldShapes() - patrz inputSlotOfReference() - zeby R3 widzialo typ, ktory stoi
    // w deskryptorze.
    //
    // Rekord FROM i offsety blokow liczone dopiero przy pierwszym odwolaniu, ktore ich potrzebuje.
    std::optional<rdb::Descriptor> inputRecord;
    std::optional<std::map<std::string, fromBlock>> fromBlocks;
    auto typeOfSelectField = [&](const std::string &streamId, int fieldIndex) -> std::optional<rdb::descFld> {
      if (q.isDeclaration()) return typeOfField(streamId, fieldIndex);
      if (!fromBlocks.has_value()) fromBlocks = sourceBlocksInFrom(q);
      const auto slot = inputSlotOfReference(q, *fromBlocks, streamId, fieldIndex);
      if (!slot.has_value()) return typeOfField(streamId, fieldIndex);
      if (!inputRecord.has_value()) inputRecord = q.descriptorFrom(coreInstance);
      const auto position = inputRecord->flatIndexToDescriptorPosition(*slot);
      if (!position.has_value()) return std::nullopt;
      const auto rtype = (*inputRecord)[static_cast<size_t>(position->first)].rtype;
      if (rtype > rdb::STRING) return std::nullopt;
      return rtype;
    };

    for (auto &f : q.lSchema)
      rdb::probe::onRewriteR3(simplifyExpression(f.lProgram, typeOfSelectField, typeOfVariable));
    for (auto &r : q.lRules) {
      rdb::probe::onRewriteR3(simplifyExpression(r.condition, typeOfField, typeOfVariable));
      rdb::probe::onRewriteR3(simplifyExpression(r.setValue, typeOfField, typeOfVariable));
    }

    // Podwyrazenia okien stoja w tabeli grup, a nie w programie pola - resolveWindowAggregates()
    // wyjmuje je stamtad wczesniej, bo okno adresuje sloty ZRODLA. Bez tej petli `MIN(x*1 : 3)`
    // zostawaloby nieuproszczone tylko z powodu kolejnosci przebiegow, a nie z powodu reguly.
    // Odwolania w programie grupy niosa numeracje zrodla, czyli dokladnie te, ktorej oczekuje
    // typeOfField() - tak samo jak programy pol przed localizeFieldOffsets().
    for (auto &g : q.windowGroups) {
      if (g.program.empty()) continue;
      rdb::probe::onRewriteR3(simplifyExpression(g.program, typeOfField));
      // Rachunek zwiniety do samego odczytu pola wraca na szybka sciezke - bez ewaluatora
      // w petli po rekordach okna. Grup zwinietych do tego samego ksztaltu ten przebieg nie
      // scala: wymagaloby to przenumerowania indeksow w programach pol, a kosztem duplikatu
      // jest jedno dodatkowe przejscie po oknie, nie roznica w wyniku.
      if (g.program.size() == 1 && g.program.front().getCommandID() == PUSH_ID) {
        g.slot = std::get<std::pair<std::string, int>>(g.program.front().getVT()).second;
        g.program.clear();
      }
    }
  }
  return {"OK"};
}

namespace {

/// Zwija wyrazenie indeksu generatora - regule `gen_index` z RQL.g4 - do liczby calkowitej.
///
/// `$` ma wartosc numeru instancji. Tekst pochodzi z ANTLR-owego getText(), wiec nie zawiera
/// bialych znakow, a jego ksztalt gwarantuje gramatyka. Kazde odstepstwo od niej jest wiec
/// bledem WEWNETRZNYM - rozjechala sie gramatyka z ewaluatorem - a nie bledem uzytkownika,
/// i stad osobny kanal: internalError() niepusty, a wolajacy zwraca internalCompilerError().
///
/// Przepelnienie int jest natomiast bledem UZYTKOWNIKA: gramatyka nie ogranicza ani dlugosci
/// literalu, ani wyniku dzialan. fold() oddaje wtedy nullopt, a komunikat sklada wolajacy.
/// Do 2026-09-27 wszystko liczylo sie w golym int (UB): `cells[$+4294967296]` zwijalo sie po
/// cichu do `cells[$]`, a `cell[4294967297]` w FROM wskazywalo `cell$1` (#306, A2 M10).
class genIndexFolder {
 public:
  genIndexFolder(const std::string &text, int ordinal) : text_(text), ordinal_(ordinal) {}

  std::optional<int> fold() {
    const auto value = sum();
    if (!value) return std::nullopt;
    if (pos_ != text_.size())
      return internal(
          fmt::format("compiler::expandStreamGenerators: trailing '{}' in generator index '{}'", text_.substr(pos_), text_));
    return value;
  }

  /// Niepusty po odstepstwie od gramatyki - wtedy fold() zwrocil nullopt z tego powodu, a nie
  /// z powodu przepelnienia.
  [[nodiscard]] const std::string &internalError() const { return internalError_; }

 private:
  std::optional<int> sum() {
    auto value = product();
    while (value && pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
      const char op  = text_[pos_++];
      const auto rhs = product();
      if (!rhs) return std::nullopt;
      value = (op == '+') ? checkedArith::add(*value, *rhs) : checkedArith::sub(*value, *rhs);
    }
    return value;
  }

  std::optional<int> product() {
    auto value = atom();
    while (value && pos_ < text_.size() && text_[pos_] == '*') {
      ++pos_;
      const auto rhs = atom();
      if (!rhs) return std::nullopt;
      value = checkedArith::mul(*value, *rhs);
    }
    return value;
  }

  std::optional<int> internal(std::string message) {
    if (internalError_.empty()) internalError_ = std::move(message);
    return std::nullopt;
  }

  std::optional<int> atom() {
    if (pos_ >= text_.size())
      return internal(fmt::format("compiler::expandStreamGenerators: truncated generator index '{}'", text_));
    if (text_[pos_] == '(') {
      ++pos_;
      const auto value = sum();
      if (!value) return std::nullopt;
      if (pos_ >= text_.size() || text_[pos_] != ')')
        return internal(fmt::format("compiler::expandStreamGenerators: unbalanced '(' in generator index '{}'", text_));
      ++pos_;
      return value;
    }
    if (text_[pos_] == '$') {
      ++pos_;
      return ordinal_;
    }
    if (text_[pos_] < '0' || text_[pos_] > '9')
      return internal(
          fmt::format("compiler::expandStreamGenerators: unexpected '{}' in generator index '{}'", text_[pos_], text_));
    std::optional<int> value = 0;
    while (value && pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
      const auto shifted = checkedArith::mul(*value, kDecimalBase);
      value              = shifted ? checkedArith::add(*shifted, text_[pos_++] - '0') : std::nullopt;
    }
    return value;
  }

  const std::string &text_;
  static constexpr int kDecimalBase{10};
  int ordinal_;
  std::size_t pos_ = 0;
  std::string internalError_;
};

/// Rozbija `cells[23-$]` na nazwe `cells` i tresc nawiasu `23-$`.
std::optional<std::pair<std::string, std::string>> splitIndexedRef(const std::string &text) {
  const auto open = text.find('[');
  if (open == std::string::npos || text.empty() || text.back() != ']') return std::nullopt;
  return std::make_pair(text.substr(0, open), text.substr(open + 1, text.size() - open - 2));
}

/// Czy odwolanie zalezy od numeru instancji.
///
/// Pytanie dotyczy WYLACZNIE tresci nawiasu. Nazwa fizyczna wygenerowanego strumienia tez
/// zawiera `$` (`cell$3`), wiec szukanie znaku w calym tekscie mylilo by gotowa instancje
/// z nierozwinietym wyrazeniem generatora.
bool dependsOnOrdinal(const std::string &text) {
  const auto parts = splitIndexedRef(text);
  return parts.has_value() && parts->second.find('$') != std::string::npos;
}

/// Czy szablon generatora w ogole uzywa numeru instancji.
bool mentionsOrdinal(const query &q) {
  for (const auto &t : q.lProgram)
    if (t.getCommandID() == PUSH_STREAM && dependsOnOrdinal(t.getStr_())) return true;
  for (const auto &f : q.lSchema)
    for (const auto &t : f.lProgram) {
      if (t.getCommandID() == PUSH_GENIDX) return true;
      if (t.getCommandID() == PUSH_ID2 && dependsOnOrdinal(t.getStr_())) return true;
    }
  return false;
}

/// Reguly jednej instancji rodziny (#760).
///
/// Regula `ON ch$1` zostaje tylko w instancji 1, bez zmian w tresci. W regule `ON ch` nazwa rodziny oznacza rekord
/// instancji, do ktorej trafia kopia: `ch[0]` staje sie `ch$1[0]`, a `ch.ch_0` - `ch$1.ch$1_0`, bo tak nazywa sie pole
/// instancji. Pola z `SELECT *` nosza nazwy zrodel, wiec tam zmienia sie tylko nazwa strumienia. Regul SET rodziny tu nie
/// ma - odrzuca je expandStreamGenerators() - wiec wystarczy warunek.
void bindInstanceRules(query &instance, const std::string &family, int ordinal) {
  std::erase_if(instance.lRules, [ordinal](const rule &r) { return r.generatorInstance.value_or(ordinal) != ordinal; });
  const bool ownFieldNames = std::ranges::none_of(instance.lSchema, [](const field &f) {
    return std::ranges::any_of(f.lProgram, [](const token &t) { return t.getCommandID() == PUSH_TSCAN; });
  });
  for (auto &r : instance.lRules) {
    if (r.generatorInstance) {
      r.generatorInstance.reset();
      continue;
    }
    for (auto &t : r.condition) {
      const std::string text = t.getStr_();
      // `$` w nawiasie zostaje odmowa resolveTokenReferences(), z tekstem, ktory napisal uzytkownik.
      if (t.getCommandID() == PUSH_ID2 && text.starts_with(family + "[") && !dependsOnOrdinal(text))
        t = token(PUSH_ID2, instance.id + text.substr(family.size()));
      if (t.getCommandID() == PUSH_ID1 && text.starts_with(family + ".")) {
        std::string name = text.substr(family.size() + 1);
        if (ownFieldNames && name.starts_with(family + "_")) name = instance.id + name.substr(family.size());
        t = token(PUSH_ID1, instance.id + "." + name);
      }
    }
  }
}
}  // namespace

/// Podstawia numer instancji w jednej kopii szablonu generatora.
///
/// Po tym kroku po `$` nie ma w kopii sladu: PUSH_GENIDX staje sie zwyklym PUSH_VAL,
/// a `cells[23-$]` zwyklym `cells[22]` - tokenem nie do odroznienia od recznie napisanego.
std::string compiler::substituteOrdinal(query &instance, int ordinal) {
  for (auto &t : instance.lProgram) {
    if (t.getCommandID() != PUSH_STREAM || !dependsOnOrdinal(t.getStr_())) continue;
    const auto parts = splitIndexedRef(t.getStr_());
    if (!parts.has_value())
      return internalCompilerError(
          fmt::format("compiler::substituteOrdinal: malformed indexed stream reference '{}'", t.getStr_()));
    genIndexFolder folder(parts->second, ordinal);
    const auto index = folder.fold();
    if (!folder.internalError().empty()) return internalCompilerError(folder.internalError());
    if (!index) return "Stream '" + instance.id + "' references '" + t.getStr_() + "' - the index does not fit in int";
    // Ujemny numer instancji nie zwinalby sie juz w expandStreamGenerators(): `-` na poczatku
    // indeksu gramatyka wyklucza, wiec do 2026-09-27 `FROM cell[$-1]` konczylo proces FatalError-em.
    if (*index < 0)
      return "Stream '" + instance.id + "' references '" + parts->first + "[" + std::to_string(*index) +
             "]' - stream generator index must not be negative";
    t = token(PUSH_STREAM, parts->first + "[" + std::to_string(*index) + "]");
  }

  for (auto &f : instance.lSchema)
    for (auto &t : f.lProgram) {
      if (t.getCommandID() == PUSH_GENIDX) {
        t = token(PUSH_VAL, ordinal);
        continue;
      }
      if (t.getCommandID() != PUSH_ID2 || !dependsOnOrdinal(t.getStr_())) continue;
      const auto parts = splitIndexedRef(t.getStr_());
      if (!parts.has_value())
        return internalCompilerError(
            fmt::format("compiler::substituteOrdinal: malformed indexed field reference '{}'", t.getStr_()));
      genIndexFolder folder(parts->second, ordinal);
      const auto index = folder.fold();
      if (!folder.internalError().empty()) return internalCompilerError(folder.internalError());
      if (!index) return "Stream '" + instance.id + "' references '" + t.getStr_() + "' - the index does not fit in int";
      if (*index < 0)
        return "Stream '" + instance.id + "' references '" + parts->first + "[" + std::to_string(*index) +
               "]' - field index must not be negative";
      t = token(PUSH_ID2, parts->first + "[" + std::to_string(*index) + "]");
    }
  return {"OK"};
}

/// Kontrola nazw i arnosci funkcji skalarnych - jedyne miejsce, w ktorym plan moze odpasc
/// z powodu wywolania funkcji.
///
/// Do 2026-08-30 takiego miejsca nie bylo: lista dozwolonych nazw stala w gramatyce, a lista
/// zaimplementowanych w ewaluatorze, i nie byly ze soba zwiazane. Trzynascie nazw z gramatyki
/// przechodzilo `-c` czysto, zeby wywrocic proces dopiero w wykonaniu na `Unsupported function
/// call`. Odwrotnie, siedem funkcji zaimplementowanych (`round`, `trunc`, `sin`, `cos`, `tan`,
/// `log`, `log2`) bylo z RQL nieosiagalnych, bo nie stalo ich w gramatyce.
///
/// Teraz gramatyka przyjmuje dowolne `ID`, a jedyna lista stoi w rqlFunctions.hpp i czyta ja
/// ten przebieg. Dzieki temu `-c` JEST bramka: program, ktory nie ma prawa sie wykonac, nie
/// przechodzi kompilacji.
///
/// Przebieg jest czysto kontrolny - niczego nie przepisuje - wiec moze stac przed rozwinieciem
/// generatorow. Rodziny powielaja gotowe programy pol, a wywolanie funkcji nie zmienia sie przy
/// podstawianiu numeru instancji: nazwa zla w szablonie jest zla w kazdej instancji, a nazwa
/// dobra pozostaje dobra. Sprawdzanie 24 kopii tego samego bledu tylko powielaloby komunikat.
std::string compiler::checkFunctionCalls() {
  // CALL2 niesie pare <nazwa, zadeklarowana szerokosc>, CALL samo nazwe. Obie postaci maja te
  // sama nazwe funkcji, wiec rozstrzyga o niej getStr_(), a o arnosci - command_id.
  const auto checkProgram = [](const std::list<token> &program, const std::string &owner) -> std::string {
    for (const auto &t : program) {
      const auto cmd = t.getCommandID();
      if (cmd != CALL && cmd != CALL2) continue;

      const std::string name = t.getStr_();
      const auto known       = rdb::findRqlFunction(name);
      if (!known) {
        SPDLOG_ERROR("Unknown scalar function '{}' in stream '{}'", name, owner);
        return std::format("Stream '{}' calls '{}', which is not a known RQL function.", owner, name);
      }

      // Jedyna funkcja o arnosci 2 to `to_string(expr : N)`, gdzie N jest zadeklarowana
      // szerokoscia pola wyjsciowego, a nie wartoscia na stosie. Postac CALL2 dla funkcji,
      // ktora tej szerokosci nie przyjmuje, jest bledem uzycia, nie bledem skladni.
      const int usedArgs = (cmd == CALL2) ? 2 : 1;
      if (usedArgs > known->maxArgs) {
        SPDLOG_ERROR("Function '{}' in stream '{}' takes {} argument(s), {} given", name, owner, known->maxArgs, usedArgs);
        return std::format("Stream '{}' calls '{}' with a declared width, but '{}' takes no width argument.", owner, name, name);
      }
    }
    return "OK";
  };

  for (const auto &q : coreInstance) {
    for (const auto &f : q.lSchema) {
      const auto result = checkProgram(f.lProgram, q.id);
      if (result != "OK") return result;
    }
    // Warunek reguly jest osobnym programem i tak samo moze wolac funkcje.
    for (const auto &r : q.lRules) {
      auto result = checkProgram(r.condition, q.id);
      if (result != "OK") return result;
      result = checkProgram(r.setValue, q.id);
      if (result != "OK") return result;
    }
  }

  return "OK";
}

/// Odrzuca odwolanie do reduktora strumieniowego stojace w programie POLA albo w warunku reguly.
///
/// `SELECT avg STREAM o FROM AVG(src)` wyglada naturalnie i do 2026-09-11 przechodzilo `-c`,
/// zeby wywrocic sie dopiero w wykonaniu: `expressionEvaluator::eval()` konczy na takim tokenie
/// komunikatem `Unsupported token in expressionEvaluator`, zapytanie nie emituje ani jednego
/// rekordu, a `INTEGER` w deskryptorze jest sentinelem planu, ktory nigdy nie ruszy.
///
/// Zrodlo jest w gramatyce: `agregator` wchodzi do wyrazenia skalarnego przez `term : agregator
/// # ExpAgg` (RQL.g4), a listener `exitStreamMin/Max/Avg/Sum` jest WSPOLNY dla tej alternatywy
/// i dla postaci strumieniowej, wiec w obu kontekstach dokleja ten sam token `STREAM_*`.
/// W klauzuli FROM jest on operatorem i tam jest na miejscu; w liscie SELECT laduje w programie
/// pola, gdzie zadna maszyna go nie wykona.
///
/// Bramka jest tu WASKA celowo: `STREAM_MIN/MAX/AVG/SUM` to jedyne tokeny strumieniowe, po
/// ktore siega `term`, wiec tylko one moga ta droga trafic do programu pola. Pola syntetyzowane
/// przez buildOutputSchema() nad reduktorem - z ktorych zyje dzialajace `SELECT * FROM AVG(src)`
/// - nie niosa tokenu `STREAM_*`, tylko `PUSH_ID`, wiec ta kontrola ich nie oglada.
///
/// Stoi razem z checkFunctionCalls() i z tego samego powodu: PRZED expandStreamGenerators(),
/// zeby jeden zly szablon nie zwielokrotnil sie w N identycznych bledow.
std::string compiler::checkStreamReducerFieldRefs() {
  const auto reducerName = [](const command_id cmd) -> const char * {
    switch (cmd) {
      case STREAM_MIN:
        return "MIN";
      case STREAM_MAX:
        return "MAX";
      case STREAM_AVG:
        return "AVG";
      case STREAM_SUM:
        return "SUMC";
      default:
        return nullptr;
    }
  };

  const auto checkProgram = [&reducerName](const std::list<token> &program, const std::string &owner) -> std::string {
    for (const auto &t : program) {
      const char *name = reducerName(t.getCommandID());
      if (name == nullptr) continue;

      SPDLOG_ERROR("Stream reducer '{}' used as a field reference in stream '{}'", name, owner);
      return std::format(
          "Stream '{}' reads the result of stream reducer '{}' directly in its SELECT list or rule condition; "
          "that is not a field. Materialize the reducer first: "
          "SELECT * STREAM <name> FROM {}(...) and then read <name>[0].",
          owner, name, name);
    }
    return "OK";
  };

  for (const auto &q : coreInstance) {
    for (const auto &f : q.lSchema) {
      const auto result = checkProgram(f.lProgram, q.id);
      if (result != "OK") return result;
    }
    for (const auto &r : q.lRules) {
      auto result = checkProgram(r.condition, q.id);
      if (result != "OK") return result;
      result = checkProgram(r.setValue, q.id);
      if (result != "OK") return result;
    }
  }

  return "OK";
}

/// Rozwija generatory strumieni: jedno `SELECT cells[$] STREAM cell[24] FROM cells`
/// w 24 zapytania `cell$0`..`cell$23`.
///
/// Stoi jako PIERWSZY przebieg kompilacji i to jest jego cala istota. Po nim qTree jest nie do
/// odroznienia od planu z recznie rozpisanych SELECT-ow, wiec zaden dalszy przebieg, zaden
/// ksztalt DAG i zaden fragment silnika nie musi o generatorach wiedziec. Dotyczy to takze
/// kontroli zakresu indeksu pola: sprawdza go resolveTokenReferences() dla kazdego `strumien[k]`,
/// bez znaczenia, czy napisal go czlowiek, czy zwinal go `$`.
///
/// Numer instancji wchodzi w trzy miejsca, wszystkie zapisywane tym samym `$`:
///   * indeks pola     `cells[$]`, `cells[23-$]`  - zwijany do literalu,
///   * wartosc         `cells[0]+$`               - PUSH_GENIDX staje sie PUSH_VAL,
///   * nazwa strumienia w klauzuli FROM `cell[$]` - staje sie nazwa fizyczna `cell$3`.
std::string compiler::expandStreamGenerators() {
  std::map<std::string, int> families;
  std::set<std::string> plainNames;
  std::set<std::string> runningNames;
  // Liczba strumieni planu po rozwinieciu - sprawdzana PRZED kopiowaniem zapytan, bo kazda instancja
  // to pelna kopia szablonu (A2 M11). Tylko przy generatorze: plan bez niego ma tyle zapytan, ile
  // linii tekstu, a jego rozmiar rozstrzyga - razem z wezlami posrednimi, ktore kompilator doklada
  // pozniej - magistrala przy starcie i przy `--reset` (it_service_reset_race przypina jej komunikat).
  // Plany wieksze od slotu magistrali kompiluje takze wyrocznia dowodow (ut_proofOracle).
  std::size_t streamCount{0};
  const query *largestFamily = nullptr;
  for (const auto &q : coreInstance) {
    if (q.generatorSize == query::notAGenerator) {
      plainNames.insert(q.id);
      if (q.isCompiled) runningNames.insert(q.id);
      if (!q.isCompilerDirective()) ++streamCount;
      continue;
    }
    if (q.generatorSize <= 0)
      return "Stream generator '" + q.id + "' must declare a positive size, got " + std::to_string(q.generatorSize);
    if (!families.emplace(q.id, q.generatorSize).second) return "Stream generator '" + q.id + "' is declared more than once";
    streamCount += static_cast<std::size_t>(q.generatorSize);
    if (largestFamily == nullptr || q.generatorSize > largestFamily->generatorSize) largestFamily = &q;
  }
  if (largestFamily != nullptr && streamCount > rdb::limits::kMaxPlanStreams)
    return std::format("Plan has {} streams after expanding stream generators; the limit is {} (stream generator '{}' adds {})",
                       streamCount, rdb::limits::kMaxPlanStreams, largestFamily->id, largestFamily->generatorSize);

  std::vector<query> plan;
  plan.reserve(coreInstance.size());
  std::set<std::string> generatedNames;

  for (auto &q : coreInstance) {
    if (q.generatorSize == query::notAGenerator) {
      plan.push_back(q);
      continue;
    }

    if (!q.filename.empty())
      return "Stream generator '" + q.id + "' must not carry a FILE directive - one file name cannot serve " +
             std::to_string(q.generatorSize) + " streams";

    // Bez `$` kazda z N instancji liczylaby to samo z tego samego zrodla. Rozniloby je
    // wylacznie imie, wiec generator jest wtedy pomylka zapisu, a nie skrotem.
    if (!mentionsOrdinal(q))
      return "Stream generator '" + q.id + "' uses no '$' - it would produce " + std::to_string(q.generatorSize) +
             " identical streams under different names";

    // Regula DO SET na rodzinie (#531, etap B): kazda instancja dostalaby kopie reguly z tym samym
    // numerem w tekscie, a wszystkie pisalyby jedna zmienna planu w tym samym slocie - D3 nie ma
    // miedzy nimi czego rozstrzygac. Stan per instancja (tablice zmiennych) jest poza etapem B.
    for (const auto &r : q.lRules)
      if (r.action == rule::SET && !r.generatorInstance)
        return "Rule '" + r.name + "' on stream generator '" + q.id + "' uses DO SET: its " + std::to_string(q.generatorSize) +
               " instances would write one variable in the same slot. Attach the rule to a single stream";

    for (int ordinal = 0; ordinal < q.generatorSize; ++ordinal) {
      query instance         = q;
      instance.generatorSize = query::notAGenerator;
      instance.id            = query::instanceName(q.id, ordinal);

      if (plainNames.contains(instance.id) || !generatedNames.insert(instance.id).second)
        return "Generated stream '" + instance.id + "' collides with a stream that already exists";

      // Prefiks nazwy pola bierze sie z nazwy INSTANCJI, nie szablonu - dlatego parser go
      // dla generatora nie doklada. Inaczej pole nazywaloby sie `cell_0` zamiast `cell$0_0`
      // i plan przestalby byc rownowazny recznemu zapisowi.
      for (auto &f : instance.lSchema)
        if (f.field_.rname.starts_with("_")) f.field_.rname = instance.id + f.field_.rname;

      if (const std::string status = substituteOrdinal(instance, ordinal); status != "OK") return status;
      bindInstanceRules(instance, q.id, ordinal);
      plan.push_back(std::move(instance));
    }
  }

  // Rodzina dzialajacego planu nie ma juz szablonu, tylko instancje, wiec zapytanie ad hoc poznaje jej rozmiar po
  // kolejnych nazwach od `cell$0` (#761). W planie z pliku zaden strumien nie jest jeszcze skompilowany, wiec tam
  // rodzina musi stac w tekscie.
  const auto familySize = [&families, &runningNames](const std::string &name) {
    if (const auto family = families.find(name); family != families.end()) return family->second;
    int size = 0;
    while (runningNames.contains(query::instanceName(name, size)))
      ++size;
    return size;
  };

  // Odwolania do instancji rodziny: `cell[3]` w klauzuli FROM staje sie nazwa fizyczna.
  for (auto &q : plan)
    for (auto &t : q.lProgram) {
      if (t.getCommandID() != PUSH_STREAM) continue;
      const auto parts = splitIndexedRef(t.getStr_());
      if (!parts) continue;
      if (parts->second.find('$') != std::string::npos)
        return "Stream '" + q.id + "' uses '$' in '" + t.getStr_() + "' outside a stream generator";
      const int size = familySize(parts->first);
      if (size == 0)
        return "Stream '" + q.id + "' references '" + t.getStr_() + "' but '" + parts->first + "' is not a stream generator";
      genIndexFolder folder(parts->second, 0);
      const auto index = folder.fold();
      if (!folder.internalError().empty()) return internalCompilerError(folder.internalError());
      if (!index || *index < 0 || *index >= size)
        return "Stream '" + q.id + "' references '" + t.getStr_() + "' outside the range 0.." + std::to_string(size - 1);
      t = token(PUSH_STREAM, query::instanceName(parts->first, *index));
    }

  // Slad po `$` poza generatorem. Gramatyka na taki zapis pozwala, bo `$` jest zwyklym
  // skladnikiem wyrazenia; sensu nabiera dopiero w szablonie i tylko tam jest dozwolony.
  for (const auto &q : plan)
    for (const auto &f : q.lSchema)
      for (const auto &t : f.lProgram) {
        if (t.getCommandID() == PUSH_GENIDX) return "Stream '" + q.id + "' uses '$' outside a stream generator";
        if (t.getCommandID() == PUSH_ID2 && dependsOnOrdinal(t.getStr_()))
          return "Stream '" + q.id + "' uses '$' in '" + t.getStr_() + "' outside a stream generator";
      }

  coreInstance.replaceAll(std::move(plan));
  return {"OK"};
}

std::string compiler::checkStreamReferences() {
  // Do 2026-10 nie bylo tego przebiegu: `SELECT * STREAM out FROM nosuch` dochodzilo do
  // qTree::getQuery() glebiej w kompilatorze i konczylo kompilacje std::logic_error, ktorego nie
  // lapal compile() - a krok `@(0,4)` przechodzil az do query::descriptorFrom(). Oba sa bledami
  // PLANU i wracaja tu statusem, zanim ktorykolwiek przebieg zbuduje z nich wezel.
  for (const auto &q : coreInstance) {
    if (q.isCompilerDirective()) continue;
    // SELECT z delta 0 czeka na resolveStreamIntervals(); deklaracja musi byc juz dodatnia.
    // Sprawdzamy tez plany zbudowane bez parsera, zanim ktorykolwiek przebieg uzyje delty.
    if (q.rInterval < 0 || (q.isDeclaration() && q.rInterval == 0))
      return fmt::format("Stream '{}' has a non-positive interval; stream intervals must be > 0", q.id);
    for (const auto &t : q.lProgram) {
      if (t.getCommandID() == PUSH_STREAM && !coreInstance.exists(t.getStr_())) {
        // Wpis w logu, jak dawny "Missing - <nazwa>" z qTree::getQuery: host osadzajacy (most logow
        // Pythona, test_engine_logs_reach_the_logging_module) widzi przyczyne takze poza statusem.
        auto message = fmt::format("Stream '{}' reads from '{}', which is not defined in the plan", q.id, t.getStr_());
        SPDLOG_ERROR("compiler: {}", message);
        return message;
      }
      if (t.getCommandID() == STREAM_AGSE) {
        const auto *window = std::get_if<std::pair<int, int>>(&t.getVT());
        if (window == nullptr)
          return internalCompilerError(fmt::format("compiler: AGSE token without (step,window) in '{}'", q.id));
        if (window->first <= 0)
          return fmt::format("Stream '{}' has an AGSE step of {}; the step in @(step,window) must be > 0", q.id, window->first);
      }
    }
  }
  return {"OK"};
}

void compiler::reset() {
  restrictSelectSharing_ = false;
  selectSharingScope_.clear();
  namedSourceRefs_.clear();
  fieldNameWarnings_.clear();
  runningPrograms_.clear();
}

/// Nie rzuca. Blad planu wraca STATUSEM - to jest cala umowa tej funkcji. Wolajacych jest
/// czterech i dwoch z nich biegnie w watku komunikacyjnym (executorsmAdHoc,
/// executorsmPlanReload), gdzie wyjatek oznaczalby smierc serwera na bledne zapytanie klienta.
///
/// Zlamany niezmiennik kompilatora wraca TA SAMA droga, ale z przedrostkiem
/// kInternalCompilerError: to blad w tym kodzie, a nie w planie uzytkownika, wiec wolajacy
/// odroznia go (isInternalCompilerError) i nie pokazuje klientowi jako bledu zapytania.
std::string compiler::compile() {
  std::string result;

  // Sonda E3 (rdb/probe.hpp): rozmiar planu na czterech etapach, czas kompilacji i
  // liczba zastosowanych przepisań. Migawki są nieaktywne, dopóki nie ustawiono
  // RDB_BENCH_PLAN; bez wkompilowanej sondy znika cały obiekt razem z migawkami.
  // Kolejność etapów jest istotna dla wyniku: wejście to plan surowy po parsowaniu,
  // a właściwą redukcję strukturalną widać dopiero w parze przed/po deduplikacji.
  rdb::probe::planProbe planBench;
  planBench.capture(rdb::probe::planStage::entry, coreInstance);

  // Kontrola czysto nazewnicza, więc stoi przed rozwinięciem rodzin: zła nazwa funkcji
  // w szablonie generatora jest zła w każdej z 24 instancji, a sprawdzanie kopii tylko
  // powielałoby komunikat. Uzasadnienie w komentarzu przy definicji przebiegu.
  result = checkFunctionCalls();
  if (result != "OK") return result;

  result = checkStreamReducerFieldRefs();
  if (result != "OK") return result;

  // PIERWSZY przebieg PRZEPISUJĄCY, przed wszystkim innym łącznie z migawką odwołań: po nim
  // plan jest nie do odróżnienia od ręcznie rozpisanego, więc dalsza część kompilatora
  // o generatorach nie wie i wiedzieć nie musi.
  result = expandStreamGenerators();
  if (result != "OK") return result;

  // Granica walidacji odwolan: od tego miejsca nazwa strumienia w programie FROM zawsze istnieje.
  result = checkStreamReferences();
  if (result != "OK") return result;

  // Musi być PRZED pierwszym przebiegiem - patrz uzasadnienie przy definicji.
  snapshotNamedSourceRefs();

  result = extractIntermediateStreams();
  if (result != "OK") return result;

  // Przed sortowaniem po nazwach: rowne nazwy roznych programow sa bledem planu,
  // a identyczne duplikaty pozostaja legalne, takze przy wylaczonej deduplikacji (#474).
  result = validateSubstratNameUniqueness();
  if (result != "OK") return result;

  result = expandSchemaWildcards();
  if (result != "OK") return result;

  result = resolveStreamIntervals();
  if (result != "OK") return result;

  result = checkFieldNameReferences();
  if (result != "OK") return result;

  // MUSI stac PRZED przebiegami za RDB_OPT_*, bo obydwa zmieniaja znaczenie samej nazwy pola. Faktoryzacja usuwa
  // z FROM skladowe przeplotu (#749). Deduplikacja zastepuje substrat strumieniem uzytkownika, ktory ma wlasne nazwy
  // pol, wiec `v` z `FROM (src>1)+aux` przestawaloby istniec albo znaczyloby inne pole zaleznie od reszty planu (#745).
  result = resolveFieldReferences();
  if (result != "OK") return result;

  result = checkInterleaveReferences();
  if (result != "OK") return result;

  // Niezmiennik D3 sprawdzany wokół KAŻDEGO przebiegu przepisującego z osobna. Jednego snapshotu
  // "przed optymalizacjami" zrobić się nie da, bo przebiegi przepisujące są przeplecione
  // z przebiegami dopełniającymi schemat (inferFieldShapes) - te legalnie zmieniają
  // listę pól. Rozwinięcie [_] jest już za nami: dzieje się w expandSchemaWildcards().
  std::map<std::string, std::vector<std::string>> namesBeforeRewrite;

#if RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES
  namesBeforeRewrite = snapshotUserFieldNames();
  result             = factorMatchedHashTimeMoves();
  if (result != "OK") return result;
  result = verifyUserFieldNamesPreserved(namesBeforeRewrite);
  if (result != "OK") return result;
#endif

  planBench.capture(rdb::probe::planStage::preDedup, coreInstance);
#if RDB_OPT_DEDUP_SUBSTRATES
  namesBeforeRewrite = snapshotUserFieldNames();
  result             = deduplicateSubstrats();
  if (result != "OK") return result;
  result = verifyUserFieldNamesPreserved(namesBeforeRewrite);
  if (result != "OK") return result;
#endif
  planBench.capture(rdb::probe::planStage::postDedup, coreInstance);

  // POZA `#if` - kontrola poprawnosci, nie optymalizacja. Musi widziec plan po deduplikacji,
  // bo przed nia duplikaty nazw sa stanem normalnym.
  result = validateSubstratNameUniqueness();
  if (result != "OK") return result;

  // MUSI stac po rozwiazaniu odwolan do pol (potrzebuje pary strumien+pole) i PRZED
  // localizeFieldOffsets(), ktore przepisuje offsety PUSH_ID na bufor wejsciowy konsumenta -
  // okno adresuje sloty ZRODLA, wiec jego PUSH_ID musi wczesniej zniknac z programu.
  result = resolveWindowAggregates();
  if (result != "OK") return result;

  // JEDYNY przebieg rozstrzygajacy publiczny ksztalt pola: typ, dlugosc i krotnosc.
  //
  // MUSI stac ZA resolveWindowAggregates(), bo dopiero tam token WINDOW_* staje sie lisciem
  // o znanym indeksie grupy, i ZA resolveFieldReferences(), bo bez pary (strumien, slot)
  // ksztaltu pola zrodlowego nie ma z czego odczytac.
  //
  // MUSI stac PRZED upraszczaniem wyrazen, i nie jest to kwestia porzadku. Po zwinieciu stalych
  // `to_string(42:16)` jest literalem "42", wiec szerokosc pola wyszlaby 2 zamiast 16 - deskryptor
  // zaczalby zalezec od RDB_OPT_SIMPLIFY_EXPRESSIONS, czyli od przelacznika wydajnosciowego.
  result = inferFieldShapes();
  if (result != "OK") return result;

  result = checkRuleConditionShapes();
  if (result != "OK") return result;

#if RDB_OPT_SIMPLIFY_EXPRESSIONS
  namesBeforeRewrite = snapshotUserFieldNames();
  result             = simplifyFieldExpressions();
  if (result != "OK") return result;
  result = verifyUserFieldNamesPreserved(namesBeforeRewrite);
  if (result != "OK") return result;
#endif

  // Podpis pól musi używać źródłowych PUSH_ID, zanim ich offsety zostaną
  // przepisane na lokalny bufor wejściowy publicznego zapytania.
#if RDB_OPT_SHARE_EQUIVALENT_SELECTS
  namesBeforeRewrite = snapshotUserFieldNames();
  result             = shareEquivalentSelectComputations();
  if (result != "OK") return result;
  result = verifyUserFieldNamesPreserved(namesBeforeRewrite);
  if (result != "OK") return result;
#endif

  result = localizeFieldOffsets();
  if (result != "OK") return result;

  returnRunningPrograms();

  // Po wszystkich przepisaniach planu - ogon liczymy dla planu, który faktycznie pójdzie do wykonania.
  // Pojemność historii zależy od tej wartości: opóźniony konsument może nadal
  // potrzebować wczesnych rekordów szybszego producenta.
  //
  // Origin przed ogonem: ogon węzła `@` origin nie potrzebuje (minimum reszty n*step mod F
  // jest osiągane niezależnie od tego, od którego n zaczyna się strumień), ale model pojemności
  // potrzebuje obu, a przebiegi mają być czytelnie uporządkowane od definicji do konsekwencji.
  result = computeLogicalOrigin();
  if (result != "OK") return result;

  result = computeStartupLatency();
  if (result != "OK") return result;

  auto capacities = computeRequiredCapacities();
  if (!capacities) return capacities.error();
  coreInstance.maxCapacity = std::move(*capacities);

  result = validateConstraints();
  if (result != "OK") return result;

  result = applyCapacitiesToStreams(coreInstance.maxCapacity);
  if (result != "OK") return result;

  // Po ustaleniu pojemnosci, przed jakimkolwiek SourceBuffer::setCapacity() - te wola dopiero
  // streamInstance przy budowie modelu.
  result = checkHistoryMemory();
  if (result != "OK") return result;

  // Po computeRequiredCapacities - kontrola retencji potrzebuje glebokosci historii konsumentow.
  result = applyDiskRetention();
  if (result != "OK") return result;

  // Kolejność elementów qTree jest kolejnością przetwarzania w takcie
  // (dataModel::processRows). Musi być topologiczna: producent przed
  // konsumentem. resolveStreamIntervals() sortuje qTree po rInterval
  // (qTree::sort, operator< na query), co ten porządek niszczy - a przywracał
  // go dotąd wyłącznie factorMatchedHashTimeMoves(), i tylko gdy reguła
  // faktycznie coś przepisała. Skutkiem była zależność semantyki planu od tego,
  // czy odpaliła niezwiązana optymalizacja. Najdotkliwiej dla przeplotu:
  // delta wyniku # jest mniejsza od delt argumentów, więc sortowanie po
  // interwale stawia konsumenta PRZED jego producentami.
  coreInstance.topologicalSort();

  for (auto &q : coreInstance)
    q.isCompiled = true;

  // Migawka końcowa + raport E3 na stderr (tylko gdy RDB_BENCH_PLAN).
  planBench.report(coreInstance, coreInstance.maxCapacity, RDB_OPT_DEDUP_SUBSTRATES);

  return {"OK"};
}

std::vector<std::string> compiler::importFrom(qTree &source) {
  std::vector<std::string> retVal;
  // Ponowna kompilacja aktywnego planu nie może przepisać już utworzonych
  // streamInstance. W trybie ad-hoc analizujemy wyłącznie właśnie importowane ID.
  restrictSelectSharing_ = true;
  selectSharingScope_.clear();
  for (auto &q : source) {
    if (q.isCompilerDirective()) continue;
    if (coreInstance.exists(q.id)) continue;
    coreInstance.push_back(q);
    retVal.push_back(q.id);
    selectSharingScope_.insert(q.id);
  }
  return retVal;
}
